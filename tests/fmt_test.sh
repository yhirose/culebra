#!/usr/bin/env bash
# Regression test for `culebra fmt` (include/cli/formatter.h). Three checks:
#   1. Golden fixture: a messy comment-bearing input formats to an exact
#      expected output (operator spacing, blocks, leading/trailing comments).
#   2. Corpus safety: every real `.cul` under tests/ and examples/ formats
#      without the safety net refusing (exit 2) — i.e. the re-parse AST check
#      and the comment-preservation check both pass.
#   3. Idempotency: formatting the output again is a byte-for-byte fixed point.
# Usage: fmt_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: fmt_test.sh <culebra-binary>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="${TMPDIR:-/tmp}/culebra_fmt_test.$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT
fail=0

# --- 1. Golden fixture (comments preserved) -------------------------------
cat > "$TMP/in.cul" <<'EOF'
# header comment
let   x=1+2*3   # trailing
fn add(a,b){
  # leading inside block
  return a+b
}
let t=( ... p,3 )
let u=(...f( 1 ), )
let v=[... p,...a+b]
let w=[...(c ? [ 1 ]:[]),...d?p:v]
let o={...(c?p:v)}
f(*c?p:v,**(c?p:v))



if x>0{inspect("hi")}else{inspect("lo")}
EOF
cat > "$TMP/want.cul" <<'EOF'
# header comment
let x = 1 + 2 * 3  # trailing
fn add(a, b) {
  # leading inside block
  return a + b
}
let t = (...p, 3)
let u = (...f(1),)
let v = [...p, ...a + b]
let w = [...(c ? [1] : []), ...(d ? p : v)]
let o = {...(c ? p : v)}
f(*(c ? p : v), **(c ? p : v))

if x > 0 {
  inspect("hi")
} else {
  inspect("lo")
}
EOF
"$CULEBRA" fmt "$TMP/in.cul" > "$TMP/got.cul" 2>"$TMP/err"
if ! diff -u "$TMP/want.cul" "$TMP/got.cul" > "$TMP/diff" 2>&1; then
  echo "FAIL golden: formatted output differs from expected"
  cat "$TMP/diff"
  fail=1
fi

# --- 1b. Golden fixture: bare lexical-scope blocks (LEXICAL_SCOPE) ---------
# A `{ ... }` statement block nested inside a fn/loop body must keep its braces
# and reformat its interior (comments included). The optimizer folds the
# enclosing body's `{` onto the scope, which once made fmt strip the inner
# braces (safety net refused) — see include/cli/formatter.h print_lexical_scope.
# A block whose only statement is a `yield` was refused too while YIELD was
# `no_ast_opt`: the block collapsed onto it kept the range of `yield 1`, so the
# scan for its `{` started past it.
cat > "$TMP/blk_in.cul" <<'EOF'
fn g() {
  // before block
  {
    let r=1 // trailing
    // standalone
    let s=2
  }
}
for i in 0..3 {
  {
    let a = i
  }
}
fn h() {
  {
    yield 1 // in a block
  }
}
EOF
cat > "$TMP/blk_want.cul" <<'EOF'
fn g() {
  // before block
  {
    let r = 1  // trailing
    // standalone
    let s = 2
  }
}
for i in 0..3 {
  {
    let a = i
  }
}
fn h() {
  {
    yield 1  // in a block
  }
}
EOF
"$CULEBRA" fmt "$TMP/blk_in.cul" > "$TMP/blk_got.cul" 2>"$TMP/blk_err"
if ! diff -u "$TMP/blk_want.cul" "$TMP/blk_got.cul" > "$TMP/blk_diff" 2>&1; then
  echo "FAIL golden (bare block): formatted output differs from expected"
  cat "$TMP/blk_diff"
  fail=1
fi

# --- 1b2. Golden fixture: loop labels -------------------------------------
# The label is a child of the loop node and of the break, not source the
# printer slices, so a printer that ignored it would silently drop it (the
# re-parse safety net then refuses the file). The spacing the grammar allows
# around both — `outer:for`, `break    outer` — normalizes here.
cat > "$TMP/lbl_in.cul" <<'EOF'
outer:for x in [1,2] {
  inner:while true {
     break    outer if x==2
     continue inner
  } nobreak { inspect('no') }
} nobreak {
  inspect('all')
}
lbl: while mut i = 0; i<3 { i=i+1; break lbl if i==2 }
EOF
cat > "$TMP/lbl_want.cul" <<'EOF'
outer: for x in [1, 2] {
  inner: while true {
    break outer if x == 2
    continue inner
  } nobreak {
    inspect('no')
  }
} nobreak {
  inspect('all')
}
lbl: while mut i = 0; i < 3 {
  i = i + 1
  break lbl if i == 2
}
EOF
"$CULEBRA" fmt "$TMP/lbl_in.cul" > "$TMP/lbl_got.cul" 2>"$TMP/lbl_err"
if ! diff -u "$TMP/lbl_want.cul" "$TMP/lbl_got.cul" > "$TMP/lbl_diff" 2>&1; then
  echo "FAIL golden (loop labels): formatted output differs from expected"
  cat "$TMP/lbl_diff"
  fail=1
fi

# --- 1c. Golden fixture: same-precedence parentheses -----------------------
# The grammar folds a run of same-precedence operators into ONE flat node, so
# `(a * b) / c` and `a * b / c` mean the same thing but are different trees.
# Associativity once made fmt drop those parentheses, which reshaped the AST
# and made the re-parse safety net refuse the whole file — see
# include/cli/formatter.h print_operand.
cat > "$TMP/par_in.cul" <<'EOF'
let a=1
let b=2
let c=3
let p = (a*b)/c
let q = a+(b*c)*a
let r = (a-b)-c
let s = a**(b**c)
let t = a*(b*c)/a
let u = a*b/c
EOF
cat > "$TMP/par_want.cul" <<'EOF'
let a = 1
let b = 2
let c = 3
let p = (a * b) / c
let q = a + (b * c) * a
let r = (a - b) - c
let s = a ** (b ** c)
let t = a * (b * c) / a
let u = a * b / c
EOF
"$CULEBRA" fmt "$TMP/par_in.cul" > "$TMP/par_got.cul" 2>"$TMP/par_err"
if ! diff -u "$TMP/par_want.cul" "$TMP/par_got.cul" > "$TMP/par_diff" 2>&1; then
  echo "FAIL golden (same-precedence parens): formatted output differs from expected"
  cat "$TMP/par_diff"
  fail=1
fi

# --- 1c2. Golden fixture: parentheses that carry meaning ------------------
# `(v?[0])[5]` stops the nil collapse where `v?[0][5]` doesn't, and every form
# that ends in an open EXPRESSION (the assignments, a try, a throw) runs as
# far right as it can.
cat > "$TMP/mpar_in.cul" <<'EOF'
let u = (v?[0])[5]
let w = (x.to_string()).size()
if (let q = x + 1) > 1 { q }
if (let (p, q) = t) == nil { p }
let s = ((a, b) = (3, 4)).size()
let r = (try { 1 } catch e { 2 }) + 1
let t = (throw e) ?? 1
EOF
cat > "$TMP/mpar_want.cul" <<'EOF'
let u = (v?[0])[5]
let w = (x.to_string()).size()
if (let q = x + 1) > 1 {
  q
}
if (let (p, q) = t) == nil {
  p
}
let s = ((a, b) = (3, 4)).size()
let r = (try {
  1
} catch e {
  2
}) + 1
let t = (throw e) ?? 1
EOF
"$CULEBRA" fmt "$TMP/mpar_in.cul" > "$TMP/mpar_got.cul" 2>"$TMP/mpar_err"
if ! diff -u "$TMP/mpar_want.cul" "$TMP/mpar_got.cul" > "$TMP/mpar_diff" 2>&1; then
  echo "FAIL golden (meaningful parens): formatted output differs from expected"
  cat "$TMP/mpar_diff" "$TMP/mpar_err"
  fail=1
fi

# --- 1d. Golden fixture: comments inside brace literals --------------------
# An object literal opens a brace pair of its own, so a comment written
# inside one belongs to that pair — not to the statement around it, which has
# no slot for it and once made the safety net refuse the WHOLE file. Such a
# literal lays out broken, one element per line, with its comments attached the
# way a block's statements get theirs; a literal without comments keeps the
# compact form. A comment anywhere inside forces the break, nested literals
# included, since a Doc that hard-breaks may not sit inside a group.
# See include/cli/formatter.h print_brace_literal.
cat > "$TMP/brc_in.cul" <<'EOF'
let  o = {a: 1,
  # inside an object literal
  b: 2}
let  plain={a:1,b:2}
let  lead={ # before the first key
  k: 1}
let  tail={k: 1
  # after the last value
}
let  nest={x: {y: 1,
  # only the inner one has it
  z: 2}, w: 3}
inspect(o)
inspect(plain)
inspect(lead)
inspect(tail)
inspect(nest)
EOF
cat > "$TMP/brc_want.cul" <<'EOF'
let o = {
  a: 1,
  # inside an object literal
  b: 2,
}
let plain = {a: 1, b: 2}
let lead = {
  # before the first key
  k: 1,
}
let tail = {
  k: 1,
  # after the last value
}
let nest = {
  x: {
    y: 1,
    # only the inner one has it
    z: 2,
  },
  w: 3,
}
inspect(o)
inspect(plain)
inspect(lead)
inspect(tail)
inspect(nest)
EOF
"$CULEBRA" fmt "$TMP/brc_in.cul" > "$TMP/brc_got.cul" 2>"$TMP/brc_err"
if ! diff -u "$TMP/brc_want.cul" "$TMP/brc_got.cul" > "$TMP/brc_diff" 2>&1; then
  echo "FAIL golden (brace-literal comments): formatted output differs from expected"
  cat "$TMP/brc_diff"
  fail=1
fi

# --- 1e. Golden fixture: comment above a lone bare-literal statement -------
# A block whose single statement is a bare literal collapses onto that leaf, so
# the leaf's span carries the block's `{ }` AND any comment inside it.
# tight_span sheds the brackets but used to leave the comment in the literal —
# while the enclosing statement list emitted it too, so it appeared twice and
# the preservation net refused the file. Only bare-atom bodies hit this: a
# `return`/`let`/call/binary statement is a node the block can't collapse onto.
# See include/cli/formatter.h tight_span.
cat > "$TMP/atom_in.cul" <<'EOF'
fn f() {
  # why the literal
  1
}
let g = fn () {
  # lambda body
  "hi"
}
if true {
  # branch
  2
}
fn t() {
  3   # trailing
}
inspect(f())
inspect(g())
inspect(t())
EOF
cat > "$TMP/atom_want.cul" <<'EOF'
fn f() {
  # why the literal
  1
}
let g = fn () {
  # lambda body
  "hi"
}
if true {
  # branch
  2
}
fn t() {
  3  # trailing
}
inspect(f())
inspect(g())
inspect(t())
EOF
"$CULEBRA" fmt "$TMP/atom_in.cul" > "$TMP/atom_got.cul" 2>"$TMP/atom_err"
if ! diff -u "$TMP/atom_want.cul" "$TMP/atom_got.cul" > "$TMP/atom_diff" 2>&1; then
  echo "FAIL golden (bare-literal body comment): formatted output differs from expected"
  cat "$TMP/atom_diff"
  fail=1
fi

# --- 1f. Golden fixture: postfix `if`/`unless` statement modifiers --------
# `stmt if cond` / `stmt unless cond` is its own one-line canonical shape
# (parse_for_format keeps the modifier node intact — see
# include/frontend/parser.h view_postfix_modifier — unlike a full `if cond { ... }`
# block, which always expands to multiple lines regardless of source form).
cat > "$TMP/mod_in.cul" <<'EOF'
fn f(v) {
  return    "small"    if v<10
  return "big" unless   v<100
  "medium"
}
break   if x>3
continue unless x==2
EOF
cat > "$TMP/mod_want.cul" <<'EOF'
fn f(v) {
  return "small" if v < 10
  return "big" unless v < 100
  "medium"
}
break if x > 3
continue unless x == 2
EOF
"$CULEBRA" fmt "$TMP/mod_in.cul" > "$TMP/mod_got.cul" 2>"$TMP/mod_err"
if ! diff -u "$TMP/mod_want.cul" "$TMP/mod_got.cul" > "$TMP/mod_diff" 2>&1; then
  echo "FAIL golden (postfix if/unless): formatted output differs from expected"
  cat "$TMP/mod_diff"
  fail=1
fi

# --- 1f1. Golden fixture: `@name` ------------------------------------------
# `@name` parses to the nodes `self.name` has, with the head's token `@`;
# parse_for_format keeps it, and the printer has to write the sigil back
# rather than `@.name`. The head is a read, a write target, a PLACE and the
# start of a chain that wraps at its dots after the `@name` atom.
cat > "$TMP/at_in.cul" <<'EOF'
class A {
  f() {
    @n   +=   1
    @items[0]=@a+1
    (@x,@y)=(@y,@x)
    @measurements_of_things.map(|measurement| measurement * @scale_factor_value).filter(|measurement| measurement > @threshold_value).sum()
    "{@a} and {@items.size()}"
  }
}
EOF
cat > "$TMP/at_want.cul" <<'EOF'
class A {
  f() {
    @n += 1
    @items[0] = @a + 1
    (@x, @y) = (@y, @x)
    @measurements_of_things
      .map(|measurement| measurement * @scale_factor_value)
      .filter(|measurement| measurement > @threshold_value)
      .sum()
    "{@a} and {@items.size()}"
  }
}
EOF
"$CULEBRA" fmt "$TMP/at_in.cul" > "$TMP/at_got.cul" 2>"$TMP/at_err"
if ! diff -u "$TMP/at_want.cul" "$TMP/at_got.cul" > "$TMP/at_diff" 2>&1; then
  echo "FAIL golden (@name): formatted output differs from expected"
  cat "$TMP/at_diff"
  fail=1
fi

# --- 1f1b. Golden fixture: `x is T` -----------------------------------------
# parse_for_format keeps IS_TEST, so the printer writes it back: the operator
# and the types normalized, the subject parenthesized only where a lower level
# needs it, and the test itself parenthesized as an operand of a comparison
# (it does not chain: `(a is T) == b`).
cat > "$TMP/is_in.cul" <<'EOF'
let r1 = a   is   Long|Float
let r2 = a!is Nil
let r3 = (a == b) is Bool
let r4 = (a is Long) == true
let r5 = 1+2 is Long && b is String
let r6 = !(a is Long)
fn d1(ok = a && (x is Long)) { ok }
fn d2(ok = (x is Long)) { ok }
fn d3(v = a && (b | c)) { v }
EOF
cat > "$TMP/is_want.cul" <<'EOF'
let r1 = a is Long | Float
let r2 = a !is Nil
let r3 = (a == b) is Bool
let r4 = (a is Long) == true
let r5 = 1 + 2 is Long && b is String
let r6 = !(a is Long)
fn d1(ok = (a && x is Long)) {
  ok
}
fn d2(ok = (x is Long)) {
  ok
}
fn d3(v = (a && b | c)) {
  v
}
EOF
"$CULEBRA" fmt "$TMP/is_in.cul" > "$TMP/is_got.cul" 2>"$TMP/is_err"
if ! diff -u "$TMP/is_want.cul" "$TMP/is_got.cul" > "$TMP/is_diff" 2>&1; then
  echo "FAIL golden (is): formatted output differs from expected"
  cat "$TMP/is_diff"
  cat "$TMP/is_err"
  fail=1
fi

# --- 1f1c. Golden fixture: `f(x:)` ------------------------------------------
# parse_for_format keeps KWARG_SHORT, so the shorthand comes back as written
# (not `x: x`), beside long keywords and a splat. The space after a keyword's
# `:` is normalized, and so is the one before it and the splat's.
cat > "$TMP/kw_in.cul" <<'EOF'
f(a,x:,y: 2,z:,**rest)
f(a,y:2,w :   3,**  rest)
g(h :)
EOF
cat > "$TMP/kw_want.cul" <<'EOF'
f(a, x:, y: 2, z:, **rest)
f(a, y: 2, w: 3, **rest)
g(h:)
EOF
"$CULEBRA" fmt "$TMP/kw_in.cul" > "$TMP/kw_got.cul" 2>"$TMP/kw_err"
if ! diff -u "$TMP/kw_want.cul" "$TMP/kw_got.cul" > "$TMP/kw_diff" 2>&1; then
  echo "FAIL golden (f(x:)): formatted output differs from expected"
  cat "$TMP/kw_diff"
  cat "$TMP/kw_err"
  fail=1
fi

# --- 1f2. Golden fixture: range and negative literal patterns --------------
# A range pattern prints like a range expression, with no spaces around the
# operator; `5..` keeps its space before `=>` (`5..=>` would read as `..=`).
cat > "$TMP/rpat_in.cul" <<'EOF'
let x = 0.5
let a = match x { 0 .. 1 => 1, -1 => 2, ..= -0.5 => 3, 5.. => 4, _ => 5 }
EOF
cat > "$TMP/rpat_want.cul" <<'EOF'
let x = 0.5
let a = match x {
  0..1 => 1,
  -1 => 2,
  ..=-0.5 => 3,
  5.. => 4,
  _ => 5,
}
EOF
"$CULEBRA" fmt "$TMP/rpat_in.cul" > "$TMP/rpat_got.cul" 2>"$TMP/rpat_err"
if ! diff -u "$TMP/rpat_want.cul" "$TMP/rpat_got.cul" > "$TMP/rpat_diff" 2>&1; then
  echo "FAIL golden (range patterns): formatted output differs from expected"
  cat "$TMP/rpat_diff"
  fail=1
fi

# --- 1g. A brace Set is the syntax error it is everywhere else ------------
# `{1, 2}` was the Set literal; a Set is `Set(1, 2)` now and braces are an
# Object's. fmt names the line and column and leaves the file alone.
cat > "$TMP/set1_in.cul" <<'EOF'
let one = 1
let two = {1,2}
EOF
if "$CULEBRA" fmt "$TMP/set1_in.cul" > "$TMP/set1_got.cul" 2>"$TMP/set1_err"; then
  echo "FAIL brace set: fmt accepted it"
  fail=1
elif ! grep -q "set1_in.cul:2:11: SyntaxError: braces build an Object; a Set is written \`Set(a, b)\`" "$TMP/set1_err"; then
  echo "FAIL brace set: unexpected error"
  cat "$TMP/set1_err"
  fail=1
fi

# --- 1h. Golden fixture: a comment inside a keyword statement's own block --
# A statement falls back to a verbatim slice only when it owns a comment its
# printer has no slot for. A comment among the statements of the block the
# statement itself opens is NOT that: the block's printer places it. `try` and
# `catch` are keywords the AST keeps no token for, so the statement's first
# token sits inside its own braces — which once made a depth-counting test read
# such a comment as belonging to the statement, freeze the whole `try` verbatim,
# and preserve a one-line `catch` body that the canonical style always expands.
# See include/cli/formatter.h owner_.
cat > "$TMP/own_in.cul" <<'EOF'
try {
  work()  // why
  more()
} catch e { handle(e) }
try {
  work()
} catch e { handle(e) }
while ready() {
  // note
  step()
}
EOF
cat > "$TMP/own_want.cul" <<'EOF'
try {
  work()  // why
  more()
} catch e {
  handle(e)
}
try {
  work()
} catch e {
  handle(e)
}
while ready() {
  // note
  step()
}
EOF
"$CULEBRA" fmt "$TMP/own_in.cul" > "$TMP/own_got.cul" 2>"$TMP/own_err"
if ! diff -u "$TMP/own_want.cul" "$TMP/own_got.cul" > "$TMP/own_diff" 2>&1; then
  echo "FAIL golden (comment in a keyword statement's block): output differs"
  cat "$TMP/own_diff"
  fail=1
fi

# --- 1h'. Golden fixture: catch clauses -------------------------------------
# A clause is a pattern, an optional guard and a block, and a try takes any
# number of them: each prints on the brace line of the block before it. (A
# typed name and `|` alternatives print as written, in a `match` arm too.)
cat > "$TMP/clause_in.cul" <<'EOF'
let r = try{work()}catch t: Timeout if t.after>3{slow(t)}catch Timeout | Nil{quick()}
catch {kind:'IOError',message}{report(message)}catch [first,...rest]{first}catch _{nil}
EOF
cat > "$TMP/clause_want.cul" <<'EOF'
let r = try {
  work()
} catch t: Timeout if t.after > 3 {
  slow(t)
} catch Timeout | Nil {
  quick()
} catch {kind: 'IOError', message} {
  report(message)
} catch [first, ...rest] {
  first
} catch _ {
  nil
}
EOF
"$CULEBRA" fmt "$TMP/clause_in.cul" > "$TMP/clause_got.cul" 2>"$TMP/clause_err"
if ! diff -u "$TMP/clause_want.cul" "$TMP/clause_got.cul" > "$TMP/clause_diff" 2>&1; then
  echo "FAIL golden (catch clauses): output differs"
  cat "$TMP/clause_diff" "$TMP/clause_err"
  fail=1
fi

# --- 1i. Golden fixture: a bracket written inside a comment or a string ----
# Shedding the parentheses the optimizer folded onto a collapsed node needs to
# know the pair encloses the whole span, which means matching brackets — and a
# `)` inside a comment or a string is not one. Counting it left the pair
# looking unbalanced, so the parentheses stayed on and dragged the comment into
# the leaf's text while the enclosing block emitted it too, refusing the file.
# See include/cli/formatter.h encloses_whole.
cat > "$TMP/brk_in.cul" <<'EOF'
fn f() { ( # )
  1 ) }
fn g() { ( ")" ) }
fn h() { ( "]" ) }
inspect(f())
inspect(g())
inspect(h())
EOF
cat > "$TMP/brk_want.cul" <<'EOF'
fn f() {
  # )
  1
}
fn g() {
  ")"
}
fn h() {
  "]"
}
inspect(f())
inspect(g())
inspect(h())
EOF
"$CULEBRA" fmt "$TMP/brk_in.cul" > "$TMP/brk_got.cul" 2>"$TMP/brk_err"
if ! diff -u "$TMP/brk_want.cul" "$TMP/brk_got.cul" > "$TMP/brk_diff" 2>&1; then
  echo "FAIL golden (bracket inside a comment/string): output differs"
  cat "$TMP/brk_diff"
  fail=1
fi

# --- 1j. Golden fixture: a list whose block isn't the last element ---------
# A `fn` body (or any block expression) hard-breaks, and a Group may not wrap a
# hardline: doc_fits reports "fits" the moment it reaches one, so everything
# after it renders as if flat and lands glued to the block's closing brace, one
# indent level too deep. A list keeps the block hugged only while at most one
# element follows it; anything else lays out one element per line.
# See include/cli/formatter.h print_delimited.
cat > "$TMP/blk2_in.cul" <<'EOF'
run(1, 2, fn () {
  true
}, frames: 3)
spawn(fn () {
  1
}, 1, 2)
let m = {a: fn () {
  1
}, b: fn () {
  2
}, c: 3}
EOF
cat > "$TMP/blk2_want.cul" <<'EOF'
run(1, 2, fn () {
  true
}, frames: 3)
spawn(
  fn () {
    1
  },
  1,
  2,
)
let m = {
  a: fn () {
    1
  },
  b: fn () {
    2
  },
  c: 3,
}
EOF
"$CULEBRA" fmt "$TMP/blk2_in.cul" > "$TMP/blk2_got.cul" 2>"$TMP/blk2_err"
if ! diff -u "$TMP/blk2_want.cul" "$TMP/blk2_got.cul" > "$TMP/blk2_diff" 2>&1; then
  echo "FAIL golden (non-final block element): formatted output differs"
  cat "$TMP/blk2_diff"
  fail=1
fi

# --- 1j'. Golden fixture: only an argument list hugs its block --------------
# An object, an array or a tuple with one block among its elements goes one
# element per line: hugged, its other elements would be held to the block's
# first line, each breaking inside itself when that line runs long.
cat > "$TMP/blk3_in.cul" <<'EOF'
let m = {one: 1, two: fn (k) {
  k
}}
let a = [1, fn (k) {
  k
}]
let t = (1, fn (k) {
  k
})
run(1, fn (k) {
  k
})
EOF
cat > "$TMP/blk3_want.cul" <<'EOF'
let m = {
  one: 1,
  two: fn (k) {
    k
  },
}
let a = [
  1,
  fn (k) {
    k
  },
]
let t = (
  1,
  fn (k) {
    k
  },
)
run(1, fn (k) {
  k
})
EOF
"$CULEBRA" fmt "$TMP/blk3_in.cul" > "$TMP/blk3_got.cul" 2>"$TMP/blk3_err"
if ! diff -u "$TMP/blk3_want.cul" "$TMP/blk3_got.cul" > "$TMP/blk3_diff" 2>&1; then
  echo "FAIL golden (block hugged only by an argument list): formatted output differs"
  cat "$TMP/blk3_diff"
  fail=1
fi

# --- 1k. Golden fixture: a block inside a wrappable enclosing construct -----
# Method chains, binary chains and ternaries each group their parts so they can
# wrap when too wide, and each indents the continuation. A block argument makes
# that Group illegal for the same reason as above — and here the visible symptom
# is the indent: the wrap never happens, but the continuation's indent still
# reaches the block's own lines, so it lands a level deeper than the same call
# written without the chain. Each construct stays flat instead.
# See include/cli/formatter.h print_call / print_binary / print_ternary.
cat > "$TMP/chn_in.cul" <<'EOF'
a = xs.map(fn (x) {
  x
})
b = xs.iter().map(fn (x) {
  x
})
c = xs.iter().map(fn (x) {
  x
}, fn (y) {
  y
})
d = 1 + xs.map(fn (y) {
  y
}).len()
e = flag ? xs.map(fn (y) {
  y
}) : []
EOF
cat > "$TMP/chn_want.cul" <<'EOF'
a = xs.map(fn (x) {
  x
})
b = xs.iter().map(fn (x) {
  x
})
c = xs.iter().map(
  fn (x) {
    x
  },
  fn (y) {
    y
  },
)
d = 1 + xs.map(fn (y) {
  y
}).len()
e = flag ? xs.map(fn (y) {
  y
}) : []
EOF
"$CULEBRA" fmt "$TMP/chn_in.cul" > "$TMP/chn_got.cul" 2>"$TMP/chn_err"
if ! diff -u "$TMP/chn_want.cul" "$TMP/chn_got.cul" > "$TMP/chn_diff" 2>&1; then
  echo "FAIL golden (block inside a wrappable construct): output differs"
  cat "$TMP/chn_diff"
  fail=1
fi

# --- 1l. Golden fixture: a comment past a sliced item's last token ---------
# A comment between two elements has no slot in the printed list, so the whole
# statement is copied verbatim to keep it. That slice runs to the closing
# bracket — so a second comment sitting after the LAST element is already in
# it, and trailing it onto the item as well printed it twice, which the
# comment-preservation net refused. A list with only the late comment has no
# slice and still collapses. See include/cli/formatter.h print_items.
cat > "$TMP/slc_in.cul" <<'EOF'
let pats = [
  re'a',        # first
  re'b',        # second
]
let one = [
  re'c',
  re'd',        # only after the last element
]
println(pats.size()+one.size())
EOF
cat > "$TMP/slc_want.cul" <<'EOF'
let pats = [
  re'a',  # first
  re'b',  # second
]
let one = [re'c', re'd']  # only after the last element
println(pats.size() + one.size())
EOF
"$CULEBRA" fmt "$TMP/slc_in.cul" > "$TMP/slc_got.cul" 2>"$TMP/slc_err"
if ! diff -u "$TMP/slc_want.cul" "$TMP/slc_got.cul" > "$TMP/slc_diff" 2>&1; then
  echo "FAIL golden (comment past a sliced item): output differs"
  cat "$TMP/slc_diff"
  fail=1
fi

# --- 1m. Golden fixture: a comment above a lone `try` / `defer` ------------
# Nothing stands between those keywords and their `{`, so the body's brace was
# located by scanning from the statement's own position — and a `try`/`defer`
# that is the sole statement of a block inherits that block's span (the
# optimizer's single-child widening). The scan then found the ENCLOSING brace
# and gave the body that block's interior, so the comment above the keyword
# was printed a second time inside the body. See include/cli/formatter.h
# print_try / print_defer. A body whose only statement is a `yield` was refused
# while YIELD was `no_ast_opt`, as in 1b.
cat > "$TMP/lone_in.cul" <<'EOF'
fn f(a) {
  if a==1 {
    println(1)
  } else {
    # leading a lone try
    try {
      println(a)
    } catch e {
      println('error')
    }
  }
}
fn g(a) {
  if a==1 {
    println(1)
  } else {
    # leading a lone defer
    defer {
      println(a)
    }
  }
}
fn h() {
  try {
    yield 1 # in try
  } catch e {
    println(e)
  }
  defer {
    yield 2 # in defer
  }
}
EOF
cat > "$TMP/lone_want.cul" <<'EOF'
fn f(a) {
  if a == 1 {
    println(1)
  } else {
    # leading a lone try
    try {
      println(a)
    } catch e {
      println('error')
    }
  }
}
fn g(a) {
  if a == 1 {
    println(1)
  } else {
    # leading a lone defer
    defer {
      println(a)
    }
  }
}
fn h() {
  try {
    yield 1  # in try
  } catch e {
    println(e)
  }
  defer {
    yield 2  # in defer
  }
}
EOF
"$CULEBRA" fmt "$TMP/lone_in.cul" > "$TMP/lone_got.cul" 2>"$TMP/lone_err"
if ! diff -u "$TMP/lone_want.cul" "$TMP/lone_got.cul" > "$TMP/lone_diff" 2>&1; then
  echo "FAIL golden (comment above a lone try/defer): output differs"
  cat "$TMP/lone_diff"
  fail=1
fi

# --- 1n. Golden fixture: a comment around a lone `cond` --------------------
# `cond` is the third keyword whose `{` follows it directly, so it inherits an
# enclosing block's span the same way a lone `try` / `defer` does — and it has
# no body node to scan from, since its arms start inside the brace. Both a
# comment above the keyword and one inside the arms once came out twice.
# See include/cli/formatter.h print_cond.
cat > "$TMP/cnd_in.cul" <<'EOF'
fn grade(n) {
  # above a sole cond
  cond {
    n>90 => 'A',
    _ => 'C',
  }
}
fn arms(n) {
  cond {
    # about the first arm
    n>90 => 'A',
    _ => 'C',
  }
}
EOF
cat > "$TMP/cnd_want.cul" <<'EOF'
fn grade(n) {
  # above a sole cond
  cond {
    n > 90 => 'A',
    _ => 'C',
  }
}
fn arms(n) {
  cond {
    # about the first arm
    n > 90 => 'A',
    _ => 'C',
  }
}
EOF
"$CULEBRA" fmt "$TMP/cnd_in.cul" > "$TMP/cnd_got.cul" 2>"$TMP/cnd_err"
if ! diff -u "$TMP/cnd_want.cul" "$TMP/cnd_got.cul" > "$TMP/cnd_diff" 2>&1; then
  echo "FAIL golden (comment around a lone cond): output differs"
  cat "$TMP/cnd_diff"
  fail=1
fi

# --- 1o. Golden fixture: a comment in a literal that is a block's only value
# The fourth shape of the same fold: an object literal alone in a block
# wears that block's braces, so scanning from its position found the BLOCK's
# interior and the literal's elements printed the comments the block was
# already printing. A literal bound to a name never folds, so it stayed fine
# either way — both belong here. See include/cli/formatter.h print_brace_literal.
cat > "$TMP/lit_in.cul" <<'EOF'
fn tool() {
  {
    # about the name
    name: 'exec',
    doc: 'run it',
  }
}
fn nested() {
  let t = {
    # about the name
    name: 'exec',
  }
  t
}
EOF
cat > "$TMP/lit_want.cul" <<'EOF'
fn tool() {
  {
    # about the name
    name: 'exec',
    doc: 'run it',
  }
}
fn nested() {
  let t = {
    # about the name
    name: 'exec',
  }
  t
}
EOF
"$CULEBRA" fmt "$TMP/lit_in.cul" > "$TMP/lit_got.cul" 2>"$TMP/lit_err"
if ! diff -u "$TMP/lit_want.cul" "$TMP/lit_got.cul" > "$TMP/lit_diff" 2>&1; then
  echo "FAIL golden (comment in a block's only literal): output differs"
  cat "$TMP/lit_diff"
  fail=1
fi

# --- 1p. Golden fixture: a lambda is never a primary -----------------------
# A lambda's body runs as far right as it can, so parentheses around one are
# load-bearing wherever it is an operand: `(|q| f(q))(x)` reprinted without
# them is a lambda whose body is `f(q)(x)`. prec() used to fall through to its
# default (16, binds tightest) for LAMBDA, and the safety net refused the file
# rather than emit that — see include/cli/formatter.h prec().
cat > "$TMP/lam_in.cul" <<'EOF'
let xs=[1,2,3]
inspect((|q| q.size())(xs))
inspect((|x| x*2)(5)+1)
inspect(1+(|x| x*2)(5))
let table=[|x| x+1,|x| x*2]
inspect(table[1](10))
inspect(xs.map(|x| x*2))
let add=|a| |b| a+b
inspect(add(2)(3))
EOF
cat > "$TMP/lam_want.cul" <<'EOF'
let xs = [1, 2, 3]
inspect((|q| q.size())(xs))
inspect((|x| x * 2)(5) + 1)
inspect(1 + (|x| x * 2)(5))
let table = [|x| x + 1, |x| x * 2]
inspect(table[1](10))
inspect(xs.map(|x| x * 2))
let add = |a| |b| a + b
inspect(add(2)(3))
EOF
"$CULEBRA" fmt "$TMP/lam_in.cul" > "$TMP/lam_got.cul" 2>"$TMP/lam_err"
if ! diff -u "$TMP/lam_want.cul" "$TMP/lam_got.cul" > "$TMP/lam_diff" 2>&1; then
  echo "FAIL golden (lambda): formatted output differs from expected"
  cat "$TMP/lam_diff"
  cat "$TMP/lam_err"
  fail=1
fi

# --- 1p1. Golden fixture: a lambda's one-statement block --------------------
# A block of one statement folds onto it, and the lambda prints it bare when it
# reads as an expression. A statement that does not keeps its braces: bare,
# `|| x = 1 if d` hands the `if` to the `let` around the lambda, and `defer`,
# `yield`, a declaration or a nested block is no lambda body at all, and a
# comment between the braces would have nowhere to go. Each one was refused by
# the safety net — see include/cli/formatter.h print_lambda_body.
cat > "$TMP/lamblk_in.cul" <<'EOF'
let px=[0,0]
let d=-1.0
let a=|j| {
  px[j]=1 if d<=0.0
}
let b=|j| {
  px[j]=2 unless d<=0.0
}
let c=|| {
  return 1 if d<0.0
}
let e=|| {
  defer { println("e") }
}
let f=|| {
  class K {}
}
let g=|| {
  fn h() { 1 }
}
let i=|| {
  yield 1
}
let k=|| {
  { px[1]=3 }
}
let m=|| {
  px[0]+1
}
let n=|x| {
  # why
  x>1
}
let o=|x| {
  x>1  # trailing
}
a(0)
inspect(px)
EOF
cat > "$TMP/lamblk_want.cul" <<'EOF'
let px = [0, 0]
let d = -1.0
let a = |j| {
  px[j] = 1 if d <= 0.0
}
let b = |j| {
  px[j] = 2 unless d <= 0.0
}
let c = || {
  return 1 if d < 0.0
}
let e = || {
  defer {
    println("e")
  }
}
let f = || {
  class K {}
}
let g = || {
  fn h() {
    1
  }
}
let i = || {
  yield 1
}
let k = || {
  {
    px[1] = 3
  }
}
let m = || px[0] + 1
let n = |x| {
  # why
  x > 1
}
let o = |x| {
  x > 1  # trailing
}
a(0)
inspect(px)
EOF
"$CULEBRA" fmt "$TMP/lamblk_in.cul" > "$TMP/lamblk_got.cul" 2>"$TMP/lamblk_err"
if ! diff -u "$TMP/lamblk_want.cul" "$TMP/lamblk_got.cul" > "$TMP/lamblk_diff" 2>&1; then
  echo "FAIL golden (lambda one-statement block): formatted output differs"
  cat "$TMP/lamblk_diff"
  cat "$TMP/lamblk_err"
  fail=1
fi

# --- 1p1b. Golden fixture: a constructor pattern broken over lines ---------
# An arm too long for its line breaks its pattern one part per line, with a
# trailing comma after the last, as a Tuple's breaks. The grammar once refused
# that comma in a constructor pattern alone, so the safety net refused the file.
cat > "$TMP/ctor_in.cul" <<'EOF'
fn f(e) {
  match e {
    Column(table, name) => look_up_the_column(in_the_table(table), with_the_name(name), or_fail),
  }
}
EOF
"$CULEBRA" fmt "$TMP/ctor_in.cul" > "$TMP/ctor_got.cul" 2>"$TMP/ctor_err"
if [[ $? -ne 0 ]] || ! grep -q 'name,$' "$TMP/ctor_got.cul"; then
  echo "FAIL golden (broken constructor pattern): not formatted"
  cat "$TMP/ctor_got.cul" "$TMP/ctor_err"
  fail=1
elif ! "$CULEBRA" fmt --check "$TMP/ctor_got.cul" > /dev/null 2>&1; then
  echo "FAIL golden (broken constructor pattern): output is not a fixed point"
  fail=1
fi

# --- 1p2. Golden fixture: a brace literal that opens a statement -----------
# A statement tries a bare block first, so `({}).keys()` reprinted as
# `{}.keys()` is an empty block and a stray `.`. Only a literal that also reads
# as a block (`{}`, `{a}`, a labelled loop, a typed assignment) keeps its
# parentheses, and only at a statement's head — an arm or a lambda body tries
# an expression first.
cat > "$TMP/head_in.cul" <<'EOF'
let x=1
({}).keys() if true
({}).x=1
({})
({x}).keys()
({a: Int=3}).keys()
({a:1}).keys()
({})==x
fn f() {
  ({}).keys()
}
let g=|q| ({}).keys()
match x {
  1 => ({}).keys(),
  _ => {
    ({}).x=2
  },
}
println(({}).keys())
EOF
cat > "$TMP/head_want.cul" <<'EOF'
let x = 1
({}).keys() if true
({}).x = 1
({})
({x}).keys()
({a: Int = 3}).keys()
{a: 1}.keys()
({}) == x
fn f() {
  ({}).keys()
}
let g = |q| {}.keys()
match x {
  1 => {}.keys(),
  _ => {
    ({}).x = 2
  },
}
println({}.keys())
EOF
"$CULEBRA" fmt "$TMP/head_in.cul" > "$TMP/head_got.cul" 2>"$TMP/head_err"
if ! diff -u "$TMP/head_want.cul" "$TMP/head_got.cul" > "$TMP/head_diff" 2>&1; then
  echo "FAIL golden (statement-head brace literal): formatted output differs from expected"
  cat "$TMP/head_diff"
  cat "$TMP/head_err"
  fail=1
fi

# --- 1q. Golden fixture: how a condition wraps -----------------------------
# An `if` / `while` / `match` head has no brackets around it, so a break inside
# it lands between two operands and reads as a mistake. It wraps only at the
# `||` / `&&` / `??` joints of its own chain, never between the two sides of a
# comparison, and one level deeper than the body so a continuation line cannot
# be read as the first statement. Conditions used to render flat at any width,
# which ran a long test off the page — see include/cli/formatter.h print_condition.
cat > "$TMP/cond_in.cul" <<'EOF'
fn f(pressed, pad, y_button, start_button, tries, alpha, beta) {
  if pressed.contains("f") || pad.pressed(y_button) || pad.pressed(start_button) {
    println("a")
  }
  if pressed.first_reading(alpha) == pad.second_reading(beta) + alpha * beta - 1 {
    println("b")
  }
  while (pressed.first_reading(alpha) < beta || pad.second_reading(beta) < alpha) && tries < 300 {
    println("c")
  }
}
EOF
cat > "$TMP/cond_want.cul" <<'EOF'
fn f(pressed, pad, y_button, start_button, tries, alpha, beta) {
  if pressed.contains("f") ||
      pad.pressed(y_button) ||
      pad.pressed(start_button) {
    println("a")
  }
  if pressed.first_reading(alpha) == pad.second_reading(beta) + alpha * beta - 1 {
    println("b")
  }
  while (pressed.first_reading(alpha) < beta ||
      pad.second_reading(beta) < alpha) &&
      tries < 300 {
    println("c")
  }
}
EOF
"$CULEBRA" fmt "$TMP/cond_in.cul" > "$TMP/cond_got.cul" 2>"$TMP/cond_err"
if ! diff -u "$TMP/cond_want.cul" "$TMP/cond_got.cul" > "$TMP/cond_diff" 2>&1; then
  echo "FAIL golden (condition wrapping): formatted output differs from expected"
  cat "$TMP/cond_diff"
  fail=1
fi

# --- 1r. Golden fixture: a sized array as a block's only statement ---------
# `[v](n)` prints as written, and the optimizer folds a lone statement's block
# onto it, so its span starts at the block's `{`. Copying that span nested the
# block inside itself and the safety net refused the file.
# See include/cli/formatter.h own_source.
cat > "$TMP/sized_in.cul" <<'EOF'
let f = fn () { [0](5) }
let g = fn () {
  [](3, 7)
}
inspect([f(), g()])
EOF
cat > "$TMP/sized_want.cul" <<'EOF'
let f = fn () {
  [0](5)
}
let g = fn () {
  [](3, 7)
}
inspect([f(), g()])
EOF
"$CULEBRA" fmt "$TMP/sized_in.cul" > "$TMP/sized_got.cul" 2>"$TMP/sized_err"
if ! diff -u "$TMP/sized_want.cul" "$TMP/sized_got.cul" > "$TMP/sized_diff" 2>&1; then
  echo "FAIL golden (sized array as a block's only statement): output differs"
  cat "$TMP/sized_diff" "$TMP/sized_err"
  fail=1
fi

# --- 1s. Golden fixture: a list of numbers is a table ----------------------
# An array holding nothing but numeric literals fills rows when it does not
# fit its line, cells right-aligned to the widest. The row is the one the
# source's first line wrote, where that fits; a source with no row to read
# (one number per line, a first line too long) gets a lone row if that holds
# everything, else a power-of-two count. A lone row has nothing to align
# with; a table that fits its line is one line however it was written; a list
# holding anything else, or a comment, keeps the layout it had before.
# See include/cli/formatter.h grid_per_row.
cat > "$TMP/grid_in.cul" <<'EOF'
fn f() {
  let LENGTH_TABLE = [10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14, 12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30]
}
let short = [1,2,3]
let signed = [
  -1.5,
  2.25,
  300.0,
  -4.0,
  5.5,
  6.125,
  7.0,
  8.0,
  9.0,
  10.0,
  11.0,
  12.0,
  13.0,
  14.0,
  15.0,
  16.0,
  17.0,
]
let bytes = [0x00, 0xff, 0x1f, 0x80, 0x00, 0xff, 0x1f, 0x80, 0x00, 0xff, 0x1f, 0x80, 0x00, 0xff, 0x1f, 0x80, 0x00, 0xff, 0x1f, 0x80]
let lone_row_whose_name_alone_pushes_the_list_past_the_width = [1, 200, 30, 4000, 5, 600]
let no_row_to_read_and_a_name_that_pushes_the_list_past_the_width = [
  1,
  2,
  3,
  4,
  5,
  6,
  7,
  8,
  9,
  100000,
]
let rgb = [255, 0, 0,
  0, 255, 0, 0, 0, 255, 255, 255, 0, 0, 255, 255, 255, 0, 255, 128, 128, 128, 64, 64, 64, 32, 32, 32]
let fits_its_line = [
  1, 2, 3,
  4, 5, 6,
]
let mixed = [1000000, 2000000, 3000000, 4000000, 5000000, 6000000, 7000000, limit, 9000000]
let noted = [
  1, 2, 3,  # low
  4, 5, 6,
]
EOF
cat > "$TMP/grid_want.cul" <<'EOF'
fn f() {
  let LENGTH_TABLE = [
     10, 254,  20,   2,  40,   4,  80,   6,
    160,   8,  60,  10,  14,  12,  26,  14,
     12,  16,  24,  18,  48,  20,  96,  22,
    192,  24,  72,  26,  16,  28,  32,  30,
  ]
}
let short = [1, 2, 3]
let signed = [
   -1.5,  2.25, 300.0,  -4.0,   5.5, 6.125,   7.0,   8.0,
    9.0,  10.0,  11.0,  12.0,  13.0,  14.0,  15.0,  16.0,
   17.0,
]
let bytes = [
  0x00, 0xff, 0x1f, 0x80, 0x00, 0xff, 0x1f, 0x80,
  0x00, 0xff, 0x1f, 0x80, 0x00, 0xff, 0x1f, 0x80,
  0x00, 0xff, 0x1f, 0x80,
]
let lone_row_whose_name_alone_pushes_the_list_past_the_width = [
  1, 200, 30, 4000, 5, 600,
]
let no_row_to_read_and_a_name_that_pushes_the_list_past_the_width = [
  1, 2, 3, 4, 5, 6, 7, 8, 9, 100000,
]
let rgb = [
  255,   0,   0,
    0, 255,   0,
    0,   0, 255,
  255, 255,   0,
    0, 255, 255,
  255,   0, 255,
  128, 128, 128,
   64,  64,  64,
   32,  32,  32,
]
let fits_its_line = [1, 2, 3, 4, 5, 6]
let mixed = [
  1000000,
  2000000,
  3000000,
  4000000,
  5000000,
  6000000,
  7000000,
  limit,
  9000000,
]
let noted = [
  1, 2, 3,  # low
  4, 5, 6,
]
EOF
"$CULEBRA" fmt "$TMP/grid_in.cul" > "$TMP/grid_got.cul" 2>"$TMP/grid_err"
if ! diff -u "$TMP/grid_want.cul" "$TMP/grid_got.cul" > "$TMP/grid_diff" 2>&1; then
  echo "FAIL golden (a list of numbers is a table): output differs"
  cat "$TMP/grid_diff" "$TMP/grid_err"
  fail=1
fi
# The padding is not part of any cell, so the table is a fixed point.
"$CULEBRA" fmt "$TMP/grid_want.cul" > "$TMP/grid_again.cul" 2>"$TMP/grid_err"
if ! diff -u "$TMP/grid_want.cul" "$TMP/grid_again.cul" > "$TMP/grid_diff" 2>&1; then
  echo "FAIL golden (a list of numbers is a table): not a fixed point"
  cat "$TMP/grid_diff" "$TMP/grid_err"
  fail=1
fi

# --- 2 + 3. Corpus safety + idempotency (parallel) ------------------------
# Format every corpus file twice — once to check the re-parse/comment safety
# net doesn't refuse (exit 2), once more to assert idempotency. The files are
# independent, so this fans out near-linearly. A worker takes 40 files and
# asks both questions of all of them in two processes, where a process per
# file per question spent more on starting up than on formatting: `fmt -i` on
# copies exits 2 if the safety net refused any, and `fmt -l` on what it wrote
# exits 1 if a second pass would change any. A batch that fails either is run
# again one file at a time, so a failure names its file in the same words.
# Per-file scratch keeps workers from clobbering a shared temp;
# refused/not-idempotent verdicts land as marker files collected below.
CORPUS="$TMP/corpus"; mkdir -p "$CORPUS"
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)"
export CULEBRA CORPUS
# Enumerate the corpus once (NUL-delimited) so the worker fan-out and the file
# count `n` can't drift apart if the roots/pattern are ever edited.
find "$ROOT/tests" "$ROOT/examples" "$ROOT/tools/bench/vm_cases" -name '*.cul' \
  -print0 > "$CORPUS/files.z"
n=$(tr -dc '\0' < "$CORPUS/files.z" | wc -c | tr -d ' ')
xargs -0 -n40 -P "$JOBS" bash -c '
      one() {
        f="$1"
        slug=$(printf "%s" "$f" | tr -c "[:alnum:]" "_")
        o1="$CORPUS/$slug.o1"; o2="$CORPUS/$slug.o2"
        "$CULEBRA" fmt "$f" > "$o1" 2>"$CORPUS/$slug.err"
        if [[ $? -eq 2 ]]; then printf "%s" "$f" > "$CORPUS/$slug.refused"; return; fi
        "$CULEBRA" fmt "$o1" > "$o2" 2>/dev/null
        cmp -s "$o1" "$o2" || printf "%s" "$f" > "$CORPUS/$slug.notidem"
      }
      b="$CORPUS/batch.$$"; mkdir "$b"
      rel=(); copies=()
      for f in "$@"; do rel+=("${f#/}"); copies+=("$b$f"); done
      tar -cf - -C / "${rel[@]}" | tar -xf - -C "$b"
      "$CULEBRA" fmt -i "${copies[@]}" > /dev/null 2>&1 &&
        "$CULEBRA" fmt -l "${copies[@]}" > /dev/null 2>&1 && exit 0
      for f in "$@"; do one "$f"; done
    ' _ < "$CORPUS/files.z"
refused=0; notidem=0
for m in "$CORPUS"/*.refused; do
  [[ -e "$m" ]] || continue
  refused=$((refused + 1))
  echo "FAIL refused: $(cat "$m") -- $(cat "${m%.refused}.err")"
done
for m in "$CORPUS"/*.notidem; do
  [[ -e "$m" ]] || continue
  notidem=$((notidem + 1))
  echo "FAIL not-idempotent: $(cat "$m")"
done
echo "corpus: $n files, refused=$refused notidem=$notidem"
[[ $refused -ne 0 || $notidem -ne 0 ]] && fail=1

# --- 4. Directory recursion ------------------------------------------------
mkdir -p "$TMP/dir/sub"
printf 'let  x=1\n' > "$TMP/dir/a.cul"
printf 'let  y=2\n' > "$TMP/dir/sub/b.cul"
printf 'plain text\n' > "$TMP/dir/note.txt"
# --check on a dirty tree exits 1
"$CULEBRA" fmt --check "$TMP/dir" >/dev/null 2>&1
[[ $? -eq 1 ]] || { echo "FAIL dir --check: expected exit 1 on dirty tree"; fail=1; }
# -i formats every .cul (and leaves the .txt alone), then the tree is clean
"$CULEBRA" fmt -i "$TMP/dir" >/dev/null 2>&1
"$CULEBRA" fmt --check "$TMP/dir" >/dev/null 2>&1
[[ $? -eq 0 ]] || { echo "FAIL dir -i: tree not clean after write"; fail=1; }
grep -q 'plain text' "$TMP/dir/note.txt" || { echo "FAIL dir: .txt was touched"; fail=1; }

# --- 5. Input selection ----------------------------------------------------
# stdin mode is chosen from the arguments alone, never as a fallback: paths
# that expand to no .cul file used to land here and block on the terminal.
# Every case reads /dev/null so a regression shows up as a wrong exit code
# rather than a hung gate.
mkdir -p "$TMP/emptydir"
"$CULEBRA" fmt "$TMP/emptydir" >/dev/null 2>&1 < /dev/null
[[ $? -eq 2 ]] || { echo "FAIL empty dir: expected exit 2, not stdin mode"; fail=1; }
"$CULEBRA" fmt "$TMP/dir/a.cul" - >/dev/null 2>&1 < /dev/null
[[ $? -eq 2 ]] || { echo "FAIL '-' with a path: expected exit 2"; fail=1; }
printf 'let  z=3\n' | "$CULEBRA" fmt - > "$TMP/stdin_dash" 2>/dev/null
printf 'let  z=3\n' | "$CULEBRA" fmt > "$TMP/stdin_bare" 2>/dev/null
grep -qx 'let z = 3' "$TMP/stdin_dash" || { echo "FAIL fmt -: stdin not formatted"; fail=1; }
cmp -s "$TMP/stdin_dash" "$TMP/stdin_bare" || { echo "FAIL fmt: '-' and no-args disagree"; fail=1; }

# --- 6. Argument handling -------------------------------------------------
# A misspelled flag must stop the run instead of being taken for a file name:
# formatting the *other* arguments while the requested flag silently did
# nothing is how a typo goes unnoticed.
printf 'let  x=1\n' > "$TMP/arg.cul"
for bad in --wirte -x --in_place; do
  out=$("$CULEBRA" fmt "$bad" "$TMP/arg.cul" 2>"$TMP/arg.err"); rc=$?
  err=$(cat "$TMP/arg.err")
  if [[ $rc -ne 2 || -n "$out" || "$err" != *"unknown option '$bad'"* ]]; then
    echo "FAIL unknown-flag [$bad]: rc=$rc out=$out err=$err"; fail=1
  fi
done
# The guard runs before any file is touched, so a typo can't half-apply.
out=$("$CULEBRA" fmt -i --wirte "$TMP/arg.cul" 2>/dev/null); rc=$?
if [[ $rc -ne 2 || "$(cat "$TMP/arg.cul")" != 'let  x=1' ]]; then
  echo "FAIL unknown-flag with -i: rc=$rc file=$(cat "$TMP/arg.cul")"; fail=1
fi

# `-` is stdin; combining it with real paths would mean two inputs and one
# stdout, so it is refused rather than letting either side win silently.
out=$(printf 'let   Z=9\n' | "$CULEBRA" fmt - "$TMP/arg.cul" 2>"$TMP/arg.err"); rc=$?
if [[ $rc -ne 2 || -n "$out" || "$(cat "$TMP/arg.err")" != *"can't mix"* ]]; then
  echo "FAIL stdin-plus-path: rc=$rc out=$out err=$(cat "$TMP/arg.err")"; fail=1
fi
# Likewise `-i` with stdin: there is no file to rewrite. Both the explicit `-`
# and the implicit no-paths form must say so instead of ignoring `-i`.
for args in "-i -" "-i"; do
  out=$(printf 'let   Z=9\n' | "$CULEBRA" fmt $args 2>"$TMP/arg.err"); rc=$?
  if [[ $rc -ne 2 || -n "$out" || "$(cat "$TMP/arg.err")" != *"nothing to rewrite"* ]]; then
    echo "FAIL stdin-in-place [$args]: rc=$rc out=$out err=$(cat "$TMP/arg.err")"; fail=1
  fi
done
# The editor hook itself (`culebra fmt -`, used by misc/vim and misc/vscode):
# stdin formats to stdout and exits 0. Every other stdin case here asserts a
# refusal, so without this one the success path has no coverage at all.
out=$(printf 'let   Z=9\n' | "$CULEBRA" fmt - 2>"$TMP/arg.err"); rc=$?
if [[ $rc -ne 0 || "$out" != 'let Z = 9' ]]; then
  echo "FAIL stdin-to-stdout: rc=$rc out=$out err=$(cat "$TMP/arg.err")"; fail=1
fi

# `-i` composes with the reporting flags (as `gofmt -l -w` does): the file is
# rewritten AND named. Before this, list/check won and nothing was written.
printf 'let  x=1\n' > "$TMP/arg.cul"
out=$("$CULEBRA" fmt -i -l "$TMP/arg.cul" 2>&1); rc=$?
if [[ $rc -ne 1 || "$out" != "$TMP/arg.cul" ]]; then
  echo "FAIL -i -l: rc=$rc out=$out"; fail=1
fi
[[ "$(cat "$TMP/arg.cul")" == "let x = 1" ]] || {
  echo "FAIL -i -l: file not rewritten: $(cat "$TMP/arg.cul")"; fail=1; }
# Already formatted: nothing to list, exit 0.
out=$("$CULEBRA" fmt -i -l "$TMP/arg.cul" 2>&1); rc=$?
if [[ $rc -ne 0 || -n "$out" ]]; then
  echo "FAIL -i -l (clean): rc=$rc out=$out"; fail=1
fi

printf 'let  y=2\n' > "$TMP/arg2.cul"
out=$("$CULEBRA" fmt -i --check "$TMP/arg2.cul" 2>&1); rc=$?
if [[ $rc -ne 1 || -n "$out" ]]; then
  echo "FAIL -i --check: rc=$rc out=$out"; fail=1
fi
[[ "$(cat "$TMP/arg2.cul")" == "let y = 2" ]] || {
  echo "FAIL -i --check: file not rewritten: $(cat "$TMP/arg2.cul")"; fail=1; }
out=$("$CULEBRA" fmt -i --check "$TMP/arg2.cul" 2>&1); rc=$?
if [[ $rc -ne 0 || -n "$out" ]]; then
  echo "FAIL -i --check (clean): rc=$rc out=$out"; fail=1
fi

# Without `-i`, the reporting flags still only report (no stdout dump).
printf 'let  z=3\n' > "$TMP/arg3.cul"
out=$("$CULEBRA" fmt -l "$TMP/arg3.cul" 2>&1); rc=$?
if [[ $rc -ne 1 || "$out" != "$TMP/arg3.cul" ]]; then
  echo "FAIL -l alone: rc=$rc out=$out"; fail=1
fi
[[ "$(cat "$TMP/arg3.cul")" == "let  z=3" ]] || {
  echo "FAIL -l alone: file was rewritten"; fail=1; }

if [[ $fail -eq 0 ]]; then echo "fmt_test OK"; exit 0; fi
echo "fmt_test FAILED"; exit 1
