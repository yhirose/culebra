#!/usr/bin/env bash
# What the compiler RESOLVED, read off the emitted bytecode.
#
# These are the facts no behavioural test can see: a resolution that stops
# happening produces the same output through the dynamic arm it falls back
# to, so the whole suite stays green while the optimization is gone. The
# regression that prompted this file did exactly that — a revocation trigger
# widened to cover the constructor grant, which made a class declaration
# revoke the grant it had just made, and every `C.new(...)` in the language
# quietly went back to a dynamic call with nothing to show for it.
#
# Usage: resolve_shape_test.sh <culebra-binary>
set -uo pipefail

BIN="${1:-}"
if [[ -z "$BIN" ]]; then
  echo "usage: resolve_shape_test.sh <culebra-binary>" >&2
  exit 2
fi

fail=0
tmp="${TMPDIR:-/tmp}/resolve_shape_$$.cul"
trap 'rm -f "$tmp"' EXIT

# check <name> <source> <grep-ERE> <expected-count>
check() {
  local name="$1" src="$2" pat="$3" want="$4" got
  printf '%s\n' "$src" >"$tmp"
  got=$("$BIN" --vm-dump "$tmp" 2>&1 | grep -cE -e "$pat")
  if [[ "$got" != "$want" ]]; then
    echo "FAIL [$name]: '$pat' matched $got, expected $want" >&2
    fail=1
  fi
}

# A class declaration's own store must not revoke the constructor grant it
# just made: `C.new(...)` after the declaration resolves to one chunk.
check "ctor resolves after its declaration" \
'class Ok {
  x: Float
  new(x: Float) { self.x = x }
}
Ok.new(1.0).x' \
'CallM.*-> chunk' 1

# A member constructing its own class resolves too, behind the guard its
# receiver-read name owes.
check "own-class construction is guarded" \
'class Ok {
  x: Float
  new(x: Float) { self.x = x }
  twin() { Ok.new(self.x) }
}
Ok.new(1.0).twin().x' \
'-> chunk .*\(guarded\)' 1

# An overload set makes the constructor a dispatcher rather than a chunk, so
# nothing resolves — the negative half, which is what keeps the positive
# checks from passing for the wrong reason.
check "overloaded ctor resolves nothing" \
'class Over {
  new() { self.a = 0 }
  new(a) { self.a = a }
}
Over.new().a' \
'CallM.*-> chunk' 0

# A flat `@value` chain compiles to slots: no instance is built at all, and
# the run shows up as named field slots.
check "flat @value chain unboxes" \
'@value
class V2 {
  x: Float
  y: Float
  new(x: Float, y: Float) { self.x = x; self.y = y }
  len() { Math.sqrt(self.x * self.x + self.y * self.y) }
}
V2.new(3.0, 4.0).len()' \
'\(V2\.x\)' 1

# ...and so does `V2(...)`, which calls the same constructor.
check "a call-form construction unboxes" \
'@value
class V2 {
  x: Float
  y: Float
  new(x: Float, y: Float) { self.x = x; self.y = y }
  len() { Math.sqrt(self.x * self.x + self.y * self.y) }
}
V2(3.0, 4.0).len()' \
'\(V2\.x\)' 1

# A method whose body only reads its parameter as a run takes its argument
# as one, and a chain on a local ending in a run is an operand like the
# local itself: the loop builds no instance and calls nothing.
spin='@value
class V2 {
  x: Float
  y: Float
  new(x: Float, y: Float) { self.x = x; self.y = y }
  __add__(o) { V2.new(self.x + o.x, self.y + o.y) }
  __mul__(k) { V2.new(self.x * k, self.y * k) }
  rot(o) { V2.new(self.x * o.x - self.y * o.y, self.x * o.y + self.y * o.x) }
}
fn spin(n) {
  mut p = V2.new(1.0, 0.0)
  let b = V2.new(0.6, 0.8)
  for _ in 0..n { p += p.rot(b) * 0.5 }
  p.x
}'
check "a method argument stays a run" "$spin" \
  ' (ValueBox|CallM|Call) .*; 1[0-4]:' 0

# The negative half: a parameter the body reads bare gets an instance.
check "a parameter read bare reboxes its argument" \
'@value
class V2 {
  x: Float
  new(x: Float) { self.x = x }
  keep(o) { take(o).x + self.x }
}
fn take(v) { v }
fn f() {
  let p = V2.new(1.0)
  let b = V2.new(2.0)
  p.keep(b)
}
println(f())' \
' ValueBox ' 1

# A `let` built from another local of the same list, and an operand that is
# itself an operator over another run, stay runs; `/`, `%` and `@` splice.
# The step on lines 11-14 builds no instance and dispatches no operator.
steps='@value
class V2 {
  x: Float
  y: Float
  new(@x, @y) {}
  __add__(o) { V2(self.x + o.x, self.y + o.y) }
  __div__(k) { V2(self.x / k, self.y / k) }
  __mod__(k) { V2(self.x % k, self.y % k) }
  __matmul__(o) { V2(self.x * o.x, self.y * o.y) }
}
fn ok() {
  let w = V2(1.0, 2.0)
  let w2 = w + V2(w.y, 0.5)
  (w2 / 4.0 @ w % 3.0 + w2).x
}'
check "a step built from runs of one list stays unboxed" "$steps" \
  ' (ValueBox|Call|CallM|Add|Div|Mod|MatMul) .*; 1[1-4]:' 0

# A write whose RHS starts at another local of the same list.
check "a write headed by another local stays unboxed" \
'@value
class V2 {
  x: Float
  new(@x) {}
  __add__(o) { V2(self.x + o.x) }
  __mul__(k) { V2(self.x * k) }
}
fn f(n) {
  let w = V2(0.5)
  mut v = V2(0.0)
  for _ in 0..n { v = w + v * 0.5 }
  v.x
}' \
' (ValueBox|Call|CallM|Add|Mul) .*; 1[0-3]:' 0

# A `let` and a write taking a run from a method of another local: lines
# 8-12 build no instance and call nothing.
check "a method of another local hands its run over" \
'@value
class W {
  x: Float
  new(@x) {}
  over(o) { W(self.x / o.x) }
}
fn f(n) {
  let a = W(3.0)
  let r = a.over(W(2.0))
  mut acc = W(1.0)
  for _ in 0..n { acc = a.over(acc) }
  acc.x + r.x
}' \
' (ValueBox|Call|CallM|Div) .*; ([89]|1[0-2]):' 0

# An operator, a method and a bare name over a run, reaching a function's
# result or an argument, build the run and make one instance there: lines
# 9-15 dispatch nothing, call only `show`, and box four times, once per
# boundary.
reboxed='@value
class W {
  x: Float
  new(@x) {}
  __add__(o) { W(self.x + o.x) }
  over(o) { W(self.x / o.x) }
}
fn show(v) { v }
fn f(first) {
  let a = W(3.0)
  show(a + a)
  if first { return a.over(W(2.0)) }
  show(a)
  a + W(1.0)
}'
check "a run expression is reboxed at a boundary" "$reboxed" \
' (CallM|Add|Div) .*; (9|1[0-5]):' 0
check "a run expression calls nothing but the callee" "$reboxed" \
' Call .*; (9|1[0-5]):' 2
check "a run expression is boxed once per boundary" "$reboxed" \
' ValueBox .*; (9|1[0-5]):' 4

# An operator whose left operand is itself an operator splices too.
check "an operator headed by an operator stays unboxed" \
'@value
class V2 {
  x: Float
  new(@x) {}
  __add__(o) { V2(self.x + o.x) }
  __mul__(k) { V2(self.x * k) }
}
fn f(n) {
  mut p = V2(1.0)
  let v = V2(0.5)
  for _ in 0..n { p = p * 0.5 + v * 0.1 }
  p.x
}' \
' (ValueBox|Call|CallM|Add|Mul) .*; 1[0-3]:' 0

# A number on the left (`k * v`) splices `v`'s reflected dunder: a
# literal, a `let` of one, arithmetic of those, a parameter annotated as one.
reflected='@value
class V2 {
  x: Float
  new(@x) {}
  __add__(o) { V2(self.x + o.x) }
  __mul__(k) { V2(self.x * k) }
  __rmul__(k) { V2(self.x * k) }
}
fn f(n, h: Float) {
  let dt = 0.5
  let half = dt * 0.5
  mut p = V2(1.0)
  let v = V2(0.5)
  for _ in 0..n { p = p + dt * v + 2 * v + half * v + h * v }
  p.x
}'
check "a number times a run splices the reflected dunder" "$reflected" \
  ' (ValueBox|Call|CallM|Add|Mul) .*; 1[3-6]:' 0
# ...and a number the compiler cannot count on (a `mut`) keeps the
# operator, dispatched at run time.
check "a mut number times a run stays boxed" \
'@value
class V2 {
  x: Float
  new(@x) {}
  __add__(o) { V2(self.x + o.x) }
  __rmul__(k) { V2(self.x * k) }
}
fn f(n) {
  mut k = 0.5
  mut p = V2(1.0)
  let v = V2(0.5)
  for _ in 0..n { p = p + k * v }
  p.x
}' \
' Mul .*; 12:' 1

# A `let` in a loop body that consumes a run of the enclosing list is
# decided with it, so neither is boxed.
check "a nested let consuming an outer run stays unboxed" \
'@value
class V2 {
  x: Float
  new(@x) {}
  __add__(o) { V2(self.x + o.x) }
  __mul__(k) { V2(self.x * k) }
}
fn f(n) {
  mut p = V2(1.0)
  let v = V2(0.5)
  for _ in 0..n {
    let d = v * 0.5
    p = p + d
  }
  p.x
}' \
' (ValueBox|Call|CallM|Add|Mul) .*; 1[1-4]:' 0

# A nested `let` of a name the round also binds outside that body does not
# join the round, and costs the outer binding nothing.
check "a nested let of a shared name leaves the outer run unboxed" \
'@value
class V2 {
  x: Float
  new(@x) {}
  __add__(o) { V2(self.x + o.x) }
  __mul__(k) { V2(self.x * k) }
}
fn f(n) {
  mut p = V2(1.0)
  let v = V2(0.5)
  for _ in 0..n {
    let d = v * 0.5
    IO.inspect(d)
  }
  let d = V2(3.0)
  for _ in 0..n { p = p + d }
  p.x
}' \
' (ValueBox|Call|CallM) .*; 1[5-6]:' 0

# A typed field whose annotation names a class with typed fields reads
# those fields typed down the chain, as through a `let`.
check "a typed field's class follows a chain" \
'class P {
  x: Float
  new(@x) {}
}
class S {
  pos: P
  new(@pos) {}
}
fn f(s: S) { s.pos.x }' \
'PropVal .* 7 +; 9:.*\.x' 1

# ...and a class the layout rules refuse keeps the boxed form. Without this
# the check above would pass just as well if everything unboxed.
check "nested-@value field stays boxed" \
'@value
class In {
  a: Long
  new(a: Long) { self.a = a }
}
@value
class Out {
  inner: In
  k: Long
  new(inner: In, k: Long) { self.inner = inner; self.k = k }
}
Out.new(In.new(1), 2).k' \
'\(Out\.inner\)' 0

# A write that ends an arm of an `if` written as a statement is read by
# nobody: the run stays a run, and the loop around it builds no instance.
check "an unread arm's write is not reboxed" \
'@value
class V2 {
  new(@x: Float, @y: Float) {}
  __add__(o) { V2.new(self.x + o.x, self.y + o.y) }
}
fn f(n) {
  mut a = V2.new(0.0, 0.0)
  for i in 0..n {
    if i > 0 {
      a = a + V2.new(1.0, 2.0)
    } else {
      a += V2.new(0.5, 0.5)
    }
  }
  a.x
}
println(f(3))' \
' ValueBox ' 0

# ...and the same write ending the body itself is the body's value, which
# its caller reads as an instance.
check "a body's last write is reboxed" \
'@value
class V2 {
  new(@x: Float, @y: Float) {}
  __add__(o) { V2.new(self.x + o.x, self.y + o.y) }
}
fn f(k) {
  mut a = V2.new(0.0, 0.0)
  if k {
    a = a + V2.new(1.0, 2.0)
  }
}
println(f(true))' \
' ValueBox ' 1

# A stdlib module's class has no binding to read its class object from, and
# its run is reboxed at a boundary all the same.
check "a stdlib class's run is reboxed at a boundary" \
'fn take(o) { o }
fn f() {
  mut v = Vector2.new(1.0, 2.0)
  v = v + Vector2.new(0.5, 0.5)
  take(v)
}
println(f())' \
' ValueBox ' 1

# A field holding a flat @value instance, written with its own arithmetic:
# the statement compiles a guarded version over the field's fields, which
# stores them in one step, and the statement as written.
fields='@value
class V3 {
  new(@x: Float, @y: Float, @z: Float) {}
  __add__(o) { V3(@x + o.x, @y + o.y, @z + o.z) }
  __mul__(s) { V3(@x * s, @y * s, @z * s) }
  len() { Math.sqrt(@x * @x + @y * @y + @z * @z) }
}
class Body {
  vel: V3 = V3(0.0, 0.0, 0.0)
}
fn step(b: Body, k: Float) {
  let g = V3(1.0, 2.0, 3.0)
  b.vel = b.vel + g * k
  b.vel = b.vel * (1.0 / b.vel.len())
}
step(Body(), 0.5)'
check "a field written with its own arithmetic is guarded" "$fields" \
' DeclMatch ' 2
check "the guarded version stores the run" "$fields" \
' ValueStore ' 2
# Each guarded version, from its last unbox to the jump past the version as
# written, calls nothing (len() is called only by the latter).
printf '%s\n' "$fields" >"$tmp"
got=$("$BIN" --vm-dump "$tmp" 2>&1 | awk '
  / ValueUnbox / { on = 1; calls = 0; next }
  on && / (Call|CallM|CallKw|BMeth) / { calls++ }
  on && / Jump / { if (calls == 0) clean++; on = 0 }
  END { print clean + 0 }')
if [[ "$got" != 2 ]]; then
  echo "FAIL [the guarded version calls nothing]: $got of 2 call-free" >&2
  fail=1
fi

# A guarded statement gives back the slots its runs took: a function's frame
# does not grow with the number of them.
slots_of_step() {
  local body="" i
  for ((i = 0; i < $1; i++)); do body+=$'  b.vel = b.vel + g * k\n'; done
  printf '%s\n' '@value
class V3 {
  new(@x: Float, @y: Float, @z: Float) {}
  __add__(o) { V3(@x + o.x, @y + o.y, @z + o.z) }
  __mul__(s) { V3(@x * s, @y * s, @z * s) }
}
class Body {
  vel: V3 = V3(0.0, 0.0, 0.0)
}
fn step(b: Body, k: Float) {
  let g = V3(1.0, 2.0, 3.0)' "$body" '}
step(Body(), 0.5)' >"$tmp"
  "$BIN" --vm-dump "$tmp" 2>&1 |
    awk '/== fn .*\(arity 2\)/ && !seen { getline; print $3; seen = 1 }'
}
one=$(slots_of_step 1)
twelve=$(slots_of_step 12)
if [[ -z "$one" || "$one" != "$twelve" ]]; then
  echo "FAIL [a guarded statement leaves no slot behind]: $one slots for" \
    "one statement, $twelve for twelve" >&2
  fail=1
fi

# The refcount elision reads through the ops around a field: a typed field
# read and a Float parameter hold scalars, and a type check, a field store and
# a guard write no register. What is left of the function's refcount moves is
# the release of its one object parameter.
rc_moves_in_fn() {
  printf '%s\n' "$1" >"$tmp"
  "$BIN" --vm-dump "$tmp" 2>&1 | awk -v want="$2" '
    /^; == fn / { on = index($0, "(arity " want ")") > 0 }
    on && / (Release|ReleaseMany|MoveRetain) / { n++ }
    END { print n + 0 }'
}
got=$(rc_moves_in_fn 'class P {
  x: Float = 0.0
}
fn f(p: P, k: Float) {
  let a = p.x * k
  let b: Float = a + k
  p.x = b
  b
}
f(P(), 2.0)' 2)
if [[ "$got" != 1 ]]; then
  echo "FAIL [scalars around a field move no refcount]: $got moves, expected 1" >&2
  fail=1
fi

# The guarded version of a statement over field runs moves no refcount at
# all, from its last unbox to the jump past the version as written, when
# what it computes is the runs' own arithmetic and a Float parameter.
printf '%s\n' '@value
class V3 {
  new(@x: Float, @y: Float, @z: Float) {}
  __add__(o) { V3(@x + o.x, @y + o.y, @z + o.z) }
  __mul__(s) { V3(@x * s, @y * s, @z * s) }
}
class Body {
  pos: V3 = V3(0.0, 0.0, 0.0)
  vel: V3 = V3(0.0, 0.0, 0.0)
}
fn step(b: Body, k: Float) {
  let g = V3(1.0, 2.0, 3.0)
  b.vel = b.vel + g * k
  b.pos = b.pos + b.vel * k
}
step(Body(), 0.5)' >"$tmp"
got=$("$BIN" --vm-dump "$tmp" 2>&1 | awk '
  / ValueUnbox / { on = 1; moves = 0; next }
  on && / (Release|ReleaseMany|MoveRetain) / { moves++ }
  on && / Jump / { total += moves; on = 0 }
  END { print total + 0 }')
if [[ "$got" != 0 ]]; then
  echo "FAIL [the guarded version moves no refcount]: $got moves" >&2
  fail=1
fi
# ... and its arithmetic is typed: every operand is a Float of a run or the
# parameter, so no operator is left to ask the tags.
got=$("$BIN" --vm-dump "$tmp" 2>&1 | awk '
  / ValueUnbox / { on = 1; next }
  on && / (Add|Sub|Mul|Div|Mod|Neg) / { generic++ }
  on && / (Add|Sub|Mul|Div|Mod|Neg)F / { typed++ }
  on && / Jump / { on = 0 }
  END { print generic + 0, typed + 0 }')
if [[ "$got" != "0 "* || "$got" == *" 0" ]]; then
  echo "FAIL [the guarded version types its arithmetic]: generic, typed = $got" >&2
  fail=1
fi
# ... and a throw through the scope the statement opens releases none of its
# runs' slots: they hold Floats wherever the scope's code runs, though they
# are in its range (`; unwind k: pc S..E rLO..rHI -> what it releases`).
got=$("$BIN" --vm-dump "$tmp" 2>&1 | awk '
  /^; == fn / { on = index($0, "(arity 2)") > 0; n = 0; next }
  !on { next }
  / ValueUnbox / { at[n] = $1 + 0; base[n] = $3; len[n] = $5; n++ }
  /^; unwind / {
    split($5, pcs, /\.\./); split(substr($6, 2), rng, /\.\.r/)
    delete kept
    for (i = 8; i <= NF; i++) kept[substr($i, 2) + 0] = 1
    for (u = 0; u < n; u++) {
      if (at[u] < pcs[1] + 0 || at[u] >= pcs[2] + 0) continue
      for (k = 0; k < len[u]; k++) {
        s = base[u] + k
        if (s < rng[1] + 0 || s >= rng[2] + 0) continue
        covered++
        if (s in kept) released++
      }
    }
  }
  END { print covered + 0, released + 0 }')
if [[ "$got" == "0 "* || "$got" != *" 0" ]]; then
  echo "FAIL [a throw releases no run of a guarded statement]: in range," \
    "released = $got" >&2
  fail=1
fi
# The table costs no release run its fusion: at a call's end the statement's
# temps are swept and the frame's releases follow, with a temp point between
# them that names fewer temps than the one before (shape_elide_chunk).
printf '%s\n' 'fn g(a, b) {
  [a, b]
}
fn f(x) {
  g(x, "s")
}
f(1)' >"$tmp"
got=$("$BIN" --vm-dump "$tmp" 2>&1 | awk '
  /^; == fn / { on = index($0, "(arity 1)") > 0; prev = ""; next }
  !on || !/^ *[0-9]+: / { next }
  $2 == "Release" && prev == "Release" { split_runs++ }
  $2 == "ReleaseMany" { fused++ }
  { prev = $2 }
  END { print fused + 0, split_runs + 0 }')
if [[ "$got" != "1 0" ]]; then
  echo "FAIL [the call's end fuses its releases]: fused, split = $got" >&2
  fail=1
fi
# An index read, a numeric for (its endpoint checks included), a
# destructuring and an array literal each write their own registers only, so
# a Float bound before them is still one where a throw after them finds it.
printf '%s\n' 'fn g(v) { v }
fn by_index(xs, i) {
  let x = 1.5
  let y = xs[i]
  g(y)
  x + 1.0
}
fn by_for(n) {
  let x = 1.5
  mut s = 0
  for k in 0..n { s = s + k }
  g(s)
  x + 1.0
}
fn by_destructure(p) {
  let x = 1.5
  let [a, b] = p
  g(a)
  x + 1.0
}
fn by_literal(v) {
  let x = 1.5
  let xs = [v, v]
  g(xs)
  x + 1.0
}
println([by_index([1, 2], 0), by_for(3), by_destructure([1, 2]), by_literal(2)])' >"$tmp"
got=$("$BIN" --vm-dump "$tmp" 2>&1 | awk '
  /^; == / { x = ""; next }
  /^;   r[0-9]+ = x$/ { x = $2; at = substr(x, 2) + 0; hit = 0; defined++; next }
  x != "" && /^; unwind / {
    split(substr($6, 2), rng, /\.\.r/)
    if (at < rng[1] + 0 || at >= rng[2] + 0) next
    if (!hit++) covered++
    n = split(substr($0, index($0, "->") + 2), kept, " ")
    for (i = 1; i <= n; i++) if (kept[i] == x) released++
  }
  END { print defined + 0, covered + 0, released + 0 }')
if [[ "$got" != "4 4 0" ]]; then
  echo "FAIL [a Float survives an index, a for, a destructuring and a" \
    "literal]: defined, covered, released = $got" >&2
  fail=1
fi

# The class of a field the function never names is found all the same.
check "a field's class needs no name in the function" \
'@value
class Q {
  new(@w: Float, @x: Float) {}
  __mul__(s) { Q(@w * s, @x * s) }
}
class Body {
  q: Q = Q(1.0, 0.0)
}
fn step(b: Body) {
  b.q = b.q * 0.5
}
step(Body())' \
' ValueStore ' 1

# An operand whose read can run the program'"'"'s code leaves the statement as
# written: the guard would have read the field before that code ran.
check "a statement that can run code is not guarded" \
'@value
class V3 {
  new(@x: Float) {}
  __add__(o) { V3(@x + o.x) }
}
class Body {
  vel: V3 = V3(0.0)
}
fn step(b: Body, other) {
  b.vel = b.vel + other
}
step(Body(), V3(1.0))' \
' PropPeek ' 0

# A destructuring statement with a literal on both sides builds no Tuple: the
# elements go to the targets directly, the last statement of an `if` arm
# included.
check "literal destructure builds no Tuple" \
'mut a = 1
mut b = 2
(a, b) = (b, a)
let (c, d) = (a, b)
[a, b] = [d, c]
if a < b {
  (a, b) = (b, a)
}
println(a + b + c + d)' \
' (TupleNew|ArrayNew|SeqChk) ' 0

# ...and the forms that still need it: a `_` target, whose element the Tuple
# releases in its own order, and a statement whose value is read (a
# function's last one is its result).
check "a sink or a read value keeps the Tuple" \
'let (x, _) = (1, 2)
fn f() {
  mut p = 1
  mut q = 2
  (p, q) = (q, p)
}
println([x, f()])' \
' TupleNew ' 2

# A Math function's result holds the type its signature declares, so the
# arithmetic over it is typed: `sqrt` a Float, `floor` a Long. `abs` declares
# none, and its product stays the generic operator.
math_src='fn f(x: Float) {
  let s = Math.sqrt(x) * 2.0
  let n = Math.floor(x) * 3
  let a = Math.abs(x) * 2.0
  [s, n, a]
}
println(f(4.0))'
check "a Math Float result types the arithmetic" "$math_src" ' MulF ' 1
check "a Math Long result types the arithmetic" "$math_src" ' MulL ' 1
check "an undeclared Math result stays generic" "$math_src" ' Mul ' 1

# A block's end clears a local the collector could free the value of, a String
# as much as an Array, though nothing counts a reference to a String. A Long
# holds nothing, so its release goes, and so does a String's on the way out of
# the frame.
local_src() {
  printf 'fn f(v: %s, n: Long) {\n  if n > 0 {\n    let t: %s = v\n  }\n  println(n)\n}' "$1" "$1"
}
check "a String local is cleared at the end of its block" \
  "$(local_src String)" ' Release .*; 3:5$' 1
check "a Long local is not" "$(local_src Long)" ' Release .*; 3:5$' 0
check "nor a String the frame leaves with" "$(local_src String)" \
  ' Release .*; 5:3$' 0

# Nor one the next instruction replaces, so the sum is computed in place.
check "a String reassignment is one Add" \
'fn f(a: String) {
  mut s: String = a
  s = a + s
  println(s)
}' ' Release .*; 3:' 0

if [[ $fail -eq 0 ]]; then echo "resolve_shape_test OK"; exit 0; fi
exit 1
