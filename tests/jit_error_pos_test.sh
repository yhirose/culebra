#!/usr/bin/env bash
# Regression test for error position symmetry between the interp and the
# JIT — mostly compile-time throws, plus runtime checks the JIT emits from
# compile-time position state (e.g. the for-in counted-range fast path).
# The interp stamps the deepest eval()'s AST location onto any CulebraError
# thrown with line==0; the JIT's compile() wrapper mirrors this for
# compile-time throws, so a compile_* site that omits ast.line/column still
# yields the same position as the interp. This guards against the
# recurring "JIT forgot the position" divergence. Usage: <path-to-culebra>
set -u
CULEBRA="${1:?usage: jit_error_pos_test.sh <culebra-binary>}"
CULEBRA="$(cd "$(dirname "$CULEBRA")" && pwd)/$(basename "$CULEBRA")"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
# From the programs' own directory, so an uncaught error's trace names
# them by the same short path on every run (`  at t.cul:L:C`).
cd "$TMP" || exit 1
fail=0

# Each case must print byte-identical diagnostics (kind + message +
# position) on both backends.
check_same() {
  local name="$1" prog="$2"
  printf '%s\n' "$prog" > "$TMP/t.cul"
  local out_i out_j
  out_i=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  out_j=$("$CULEBRA" --jit "$TMP/t.cul" 2>&1)
  if [[ "$out_i" != "$out_j" ]]; then
    echo "FAIL [$name]: vm/jit diverge"
    echo "  vm:  $out_i"
    echo "  jit:    $out_j"
    fail=1
  elif [[ "$out_i" != *$'\n  at '*:* ]]; then
    echo "FAIL [$name]: no position in diagnostic: $out_i"
    fail=1
  fi
}

# Like check_same but without the position requirement — for diagnostics that
# carry no position (e.g. an uncaught top-level `throw`).
# An optional third argument is the exact diagnostic both must print, but for
# the line of code under its first call.
check_eq() {
  local name="$1" prog="$2" want="${3-}"
  printf '%s\n' "$prog" > "$TMP/t.cul"
  local out_i out_j
  out_i=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  out_j=$("$CULEBRA" --jit "$TMP/t.cul" 2>&1)
  if [[ "$out_i" != "$out_j" ]]; then
    echo "FAIL [$name]: vm/jit diverge"
    echo "  vm:  $out_i"
    echo "  jit:    $out_j"
    fail=1
  elif [[ -n "$want" && "$(sed -E '/^ +[0-9]* \| /d' <<< "$out_i")" != "$want" ]]; then
    echo "FAIL [$name]: want $want"
    echo "  got: $out_i"
    fail=1
  fi
}

# compound-declare and `??=` throw in the JIT without an explicit position;
# the compile() wrapper must backfill the ASSIGNMENT node's line/col.
check_same "compound declare"   'let x += 1'
check_same "??= non-simple"     'o.a ??= 1'
# These pass an explicit (often more specific) position; symmetry must hold.
check_same "non-default param"  'fn f(a = 1, b) { a }'
check_same "*args not last"     'fn f(*xs, y) { y }'
# break/continue outside loop is hoisted to the shared lint pass, but the
# interp/jit must still agree on the SyntaxError + position.
check_same "break outside loop" 'break'
check_same "continue in fn"     'fn f() { continue }'

# A yield outside the body of a function or a method (the top level, a `|...|`
# lambda, `new`, `drop`) belongs to no generator; it used to run silently with
# backend-dependent results (interp '' vs JIT last yield value). Now a shared
# parse-time SyntaxError.
check_same "yield top level"      'yield 1'
check_same "yield in lambda"      'let f = |x| if x { yield 1 }
f(true)'
check_same "yield in new"         'class B { new() { yield 1 } }
B.new()'
check_same "yield in drop"        'class B { __drop__() { yield 1 } }
B.new()'

# `self` in a generator's body is what it is in a plain fn: the receiver of
# the method it is declared in (test_generator_self.cul), or, where there is
# none, a NameError at run time, the same on both engines.
check_same "self in generator"        'fn g() { yield self }
g().collect()'
check_same "self.prop in generator"   'fn g() { yield self.name }
g().collect()'
check_same "self write in generator"  'fn g() { self.x = 1
yield 1 }
g().collect()'
check_same "self in nested fn"        'fn g() { yield (fn () { self })() }
g().collect()'
# An effect fn body is a different shape: its lowering to a state class leaves
# no receiver, so `self` is refused where it is written. A handle body is NOT:
# there the enclosing method's receiver survives (test_effects.cul asserts it).
check_same "self in effect fn"        'effect fn ask()
effect fn e() { let s = self
let x = perform ask()
s }
handle { e() } with ask(resume) { resume(1) }'
# The names the effect lowering writes for itself are reserved: in an effect
# body a program's own would be taken for the intrinsic.
check_eq "reserved fn name"   'fn __bound(a, b) { a }
println(1)' "SyntaxError: '__bound' is a reserved name and cannot be declared
  at t.cul:1:4"
check_eq "reserved local name" 'effect fn ask()
effect fn e() { let __unbound = 1
perform ask()
__unbound }
handle { e() } with ask(resume) { resume(1) }' "SyntaxError: '__unbound' is a reserved name and cannot be declared
  at t.cul:2:21"
# Control may leave an effect body's loops, not a `try`, a `match` or an
# expression around the jump: the refusal stands at the jump, also where the
# statement holding it is the body's last and where nothing in it performs.
EXIT_REFUSED="out of a \`try\`, a \`match\` or an expression is not supported in an \`effect fn\` / \`handle\` body — only an \`if\` or a loop may stand between it and what it leaves."
check_eq "effect fn return in try" 'effect fn ask()
effect fn e() { perform ask()
try { return 9 } catch x { 3 } }
handle { e() } with ask(resume) { resume(1) }' "SyntaxError: a \`return\` $EXIT_REFUSED
  at t.cul:3:7"
check_eq "effect fn return in match" 'effect fn ask()
effect fn e() { let n = match 1 { _ => { return 9 } }
perform ask() }
handle { e() } with ask(resume) { resume(1) }' "SyntaxError: a \`return\` $EXIT_REFUSED
  at t.cul:2:42"
check_eq "effect fn return in an argument" 'effect fn ask()
effect fn g(a) { perform ask() }
effect fn e() { g(match 1 { _ => { return 4 } }) }
handle { e() } with ask(resume) { resume(1) }' "SyntaxError: a \`return\` $EXIT_REFUSED
  at t.cul:3:36"
check_eq "effect body break in try" 'effect fn ask()
handle { for i in 0..2 { try { break } catch x { 3 }
perform ask() } } with ask(resume) { resume(1) }' "SyntaxError: a \`break\` $EXIT_REFUSED
  at t.cul:2:32"
# What a failed link or a value already there skips is not run ahead of it.
PAST_LINK_REFUSED="SyntaxError: a \`perform\` past the second operand of a chained comparison (\`a < b < c\`) is not supported yet — bind it first (\`let x = perform …\`)."
check_eq "perform past a chain's second operand" 'effect fn ask()
effect fn e() { let b = 2 < 1 < perform ask()
b }
handle { e() } with ask(resume) { resume(3) }' "$PAST_LINK_REFUSED
  at t.cul:2:25"
check_eq "effect fn past a chain's second operand" 'effect fn ask()
effect fn g() { perform ask() }
effect fn e() { [0 < 1 < 2 < -g()] }
handle { e() } with ask(resume) { resume(3) }' "$PAST_LINK_REFUSED
  at t.cul:3:18"
check_eq "perform under ??=" 'effect fn ask()
handle { mut o = {n: 1}
o.n ??= 1 + perform ask() } with ask(resume) { resume(3) }' "SyntaxError: a \`perform\` in a short-circuit (\`&&\` / \`||\` / \`??\` / \`??=\`) or ternary (\`? :\`) operand is not supported yet — bind it first (\`let x = perform …\`).
  at t.cul:3:1"
# A call in an effect fn's body that no overload takes names the effect fn,
# through `fn` as by its name, not the lowering's maker of its computation.
check_eq "effect fn arity by fn" 'effect fn ask()
effect fn e(k) {
  perform ask()
  fn(1, 2)
}
handle { e(0) } with ask(resume) { resume(nil) }' "DispatchError: no matching method for \`e\`
  at t.cul:4:3 in e
  at t.cul:6:1"
# A handler clause takes what its operation's declaration passes; one that
# cannot see a declaration takes positional arguments only.
check_eq "handler clause arity" 'effect fn ask(a)
handle { perform ask(1) } with ask(a, b, k) { k(a) }' "SyntaxError: handler clause for 'ask' takes 2 arguments before \`resume\`, but \`perform ask\` passes 1.
  at t.cul:2:32"
check_eq "undeclared perform keyword" 'handle { perform nodecl(1, y: 2) } with nodecl(a, k) { k(a) }' "SyntaxError: keyword and \`**\` arguments to \`perform nodecl\` need its \`effect fn\` declaration in scope.
  at t.cul:1:28"
check_eq "effect fn arity by name" 'effect fn ask()
effect fn e(k) {
  perform ask()
  e(1, 2)
}
handle { e(0) } with ask(resume) { resume(nil) }' "DispatchError: no matching method for \`e\`
  at t.cul:4:3 in e
  at t.cul:6:1"
# A field initializer has no `fn`.
check_eq "fn in field initializer" 'class P {
  x: Any = fn
}' "SyntaxError: \`fn\` cannot appear in a field initializer.
  at t.cul:2:12"
check_eq "fn in field initializer handle" 'effect fn ask()
class P {
  x: Any = handle {
    perform ask()
    fn
  } with ask(resume) { resume(nil) }
}' "SyntaxError: \`fn\` cannot appear in a field initializer.
  at t.cul:5:5"
# ...but a function written in one has its own, as `new`'s defaults do.
check_eq "fn in field initializer lambda" 'class P {
  x: Any = fn (k) { if k == 0 { 0 } else { fn(k - 1) + 1 } }
}
println(P().x(3))' "3"
# Control leaves a handle's body only through its value.
check_eq "return in handle body" 'effect fn ask()
fn find() {
  handle {
    perform ask()
    return 1
  } with ask(resume) { resume(nil) }
}
find()' "SyntaxError: \`return\` cannot appear in a \`handle\` body: it would end only the handle, not the function around it; give the value as the body's last expression.
  at t.cul:5:5"
check_eq "break out of handle body" 'effect fn ask()
while true {
  handle {
    perform ask()
    break
  } with ask(resume) { resume(nil) }
}' "SyntaxError: \`break\` cannot leave a \`handle\` body: it would end only the handle, not the loop around it.
  at t.cul:5:5"
# The lowering marks the classes it declares for its own storage; a program's
# class may not take the mark.
check_eq "reserved storage mark" '@__lowered_storage
class Fake {
}' "SyntaxError: '__lowered_storage' is a reserved name and cannot be used as a decorator
  at t.cul:1:1"
# `fn` is every function's, so nothing declares it: not a pattern, a loop's
# or a catch's variable, a match arm, nor a parameter, a pattern one included.
check_eq "fn for var"      'for fn in [1] { 1 }' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:5"
check_eq "fn for pair"     'for k, fn in {a: 1} { 1 }' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:8"
check_eq "fn array pat"    'let [fn] = [2]' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:6"
check_eq "fn object pat"   'let {fn} = {fn: 3}' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:6"
check_eq "fn rest pat"     'let [a, ...fn] = [1, 2]' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:12"
check_eq "fn bare pat"     'mut a = 0
[a, fn] = [1, 2]' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:2:5"
check_eq "fn match arm"    'match 4 { fn => 1 }' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:11"
check_eq "fn catch var"    'try { throw 5 } catch fn { 1 }' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:23"
check_eq "fn pattern param" 'fn t([fn]) { 1 }' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:7"
check_eq "fn param"        'fn t(fn) { 1 }' "SyntaxError: 'fn' is a reserved name and cannot be declared
  at t.cul:1:6"

# UFCS calls to the unary global builtins (to_string/hash/type_of/to_long/
# to_float). The JIT used to fall through to a property-get TypeError on a
# wrong-arity call (and lacked hash/to_float entirely); now it raises the
# same ArityError as the interp. `to_string` is special — a String/StringView
# value-method (0-arg) vs the arity-1 global elsewhere — so cover both.
check_same "to_string extra (Long)"   '(1).to_string(9)'
check_same "to_string extra (String)" '"x".to_string(9)'
check_same "to_string extra (Array)"  '[1].to_string(9)'
check_same "hash extra (Long)"        '(1).hash(9)'
check_same "hash extra (String)"      '"x".hash(9)'
check_same "type_of extra"            '(5).type_of(9)'
check_same "to_long extra"            '"5".to_long(9)'
check_same "to_float extra"           '(5).to_float(9)'

# A bad UFCS conversion attributes its type/parse error to the call's arg
# list (matching interp's eval_ufcs_call, which invokes with args_ast's
# position) — not the receiver. Both kind+message and position must agree.
check_same "to_long bad type"         'true.to_long()'
check_same "to_long bad type (Array)" '[1].to_long()'
check_same "to_float bad type"        'true.to_float()'
check_same "to_long bad string"       '"abc".to_long()'

# A `**` type error carries the operator's position — compile_power once
# called num_pow without line/col args, so the JIT printed garbage there.
check_same "pow type error"           'let x = 1 ** "a"'
check_same "pow zero neg exponent"    'let x = 0 ** -1'

# Compound assignment on a builtin global reads the (immutable) root-env
# binding: the step's TypeError surfaces (the JIT once said NameError),
# and `??=` keeps the never-nil builtin without error.
check_same "compound on builtin"      'to_string += 1'
check_eq   "coalesce on builtin"      '(println ??= 1)("kept")'

# An uncaught top-level `throw` prints `uncaught: <value>` and the
# position of the `throw` itself, which the carrier now holds (it used to
# print no position at all, the one error class that didn't). A thrown string
# prints raw (it's the message), matching str_display — the JIT once quoted it
# (`uncaught: 'boom'`). Non-strings already agreed.
check_same "uncaught throw string"      'throw "boom"'
check_same "uncaught throw int"         'throw 42'
check_same "uncaught throw object"      'throw {code: 1, msg: "x"}'
check_same "uncaught throw array"       'throw [1, "a"]'

# get_or_put's unhashable-key TypeError is raised from inside the runtime
# store, positionless — the JIT once left it at whatever an unrelated call
# (a lazy `init` thunk's own body) last published, or at 0:0 with no thunk
# at all. Both forms (eager and lazy init) must anchor at the receiver.
check_same "get_or_put unhashable (eager init)" 'mut d = {}
d.get_or_put([1, 2], 42)'
check_same "get_or_put unhashable (lazy init)"  'mut d = {}
d.get_or_put([1, 2], fn () { 99 })'

# A non-Function passed to an iterator/array higher-order method reports
# "parameter '<name>' expects Function" at the ARGUMENT's position, with the
# method's actual param name (map/for_each/... → 'f', filter/find/any/all/
# take_while → 'p'). The JIT once hardcoded 'f' and pointed at 1:1.
check_same "non-fn to eager map"      '[1, 2, 3].map(99)'
check_same "non-fn to eager filter"   '[1, 2, 3].filter(42)'
check_same "non-fn to lazy map"       '[1, 2, 3].iter().map({a: 1}).collect()'
check_same "non-fn to lazy filter"    '[1, 2, 3].iter().filter(42).collect()'
check_same "non-fn to lazy find"      '[1, 2, 3].iter().find(42).collect()'
check_same "non-fn to lazy take_while" '[1, 2, 3].iter().take_while(42).collect()'
check_same "non-fn to sort_by"        '[1, 2, 3].sort_by(42)'
check_same "non-fn to reduce"         '[1, 2, 3].reduce(0, 42)'

# RUNTIME errors from value-neutral lib helpers (tensor.h) are thrown without
# a position. The interp backfills it at its eval boundary; the JIT now mirrors
# this by publishing the op position (emit_set_op_pos) before the fallible call
# and backfilling at the runtime exception boundaries. Without it these printed
# location-less on the JIT/AOT while the interp carried one.
check_same "tensor reshape mismatch" 'Tensor.zeros([6]).reshape([4])'
check_same "tensor reshape neg dim"  'Tensor.zeros([6]).reshape([-2])'
check_same "tensor sum bad axis"     'Tensor.zeros([2, 3]).sum(9)'
check_same "tensor slice oob"        'Tensor.zeros([3]).slice(5, 9)'
check_same "tensor reshape nested"   'let x = 1 + Tensor.zeros([6]).reshape([4]).sum()'

# What a generator refuses, word for word and where: the rules date from the
# state-machine lowering and outlived it, so nothing else holds their text.
GEN_IN_DEFER="SyntaxError: yield cannot appear inside a defer block: a defer runs as its scope is left, including when the generator is closed there, so it cannot suspend. Yield before the scope ends."
GEN_ORPHAN="SyntaxError: yield can only appear inside the body of a function or a method (not \`new\` or \`__drop__\`): the top level of a file, a \`|...|\` lambda, a constructor and \`__drop__\` cannot be generators. Move the yield into a named fn and call it instead."
check_eq "yield in defer"         'fn g() {
  defer { yield 1 }
  yield 2
}
g().collect()' "$GEN_IN_DEFER
  at t.cul:2:11"
check_eq "yield from in defer"    'fn g() {
  defer { yield from [1] }
  yield 2
}
g().collect()' "$GEN_IN_DEFER
  at t.cul:2:11"
check_eq "yield in lambda, the text" 'let f = |x| if x { yield 1 }
f(true)' "$GEN_ORPHAN
  at t.cul:1:20"
check_eq "yield in new, the text" 'class B {
  new() {
    yield 1
  }
}' "$GEN_ORPHAN
  at t.cul:3:5"
check_eq "yield from in drop"     'class B {
  __drop__() {
    yield from [1]
  }
}' "$GEN_ORPHAN
  at t.cul:3:5"
check_eq "yield top level, the text" 'yield 1' "$GEN_ORPHAN
  at t.cul:1:1"
# A handler clause is a function of its own, and a yield in it would make it a
# generator handing the handle an iterator: refused, in a `with op(k)` clause and
# in a `with return(v)` one, wherever the handle sits.
GEN_IN_CLAUSE="SyntaxError: \`yield\` cannot appear directly in a \`handle\` clause — wrap it in a generator fn defined in (or outside) the clause."
check_eq "yield in a handler clause" 'effect fn ask()
fn g() {
  yield handle {
    perform ask()
  } with ask(k) {
    yield 1
    k(2)
  }
}
g().collect()' "$GEN_IN_CLAUSE
  at t.cul:6:5"
check_eq "yield in a return clause" 'effect fn ask()
fn g() {
  yield handle {
    1
  } with return(v) {
    yield v
    v
  }
}
g().collect()' "$GEN_IN_CLAUSE
  at t.cul:6:5"

# A generator declared in a function value inside another generator's body is
# held to the same rules (the walk goes on into a generator's body).
check_eq "generator in a fn value in a generator" 'fn g() {
  let f = fn () {
    fn inner() { defer { yield 1 } }
    inner().collect()
  }
  yield f()
}
g().collect()' "$GEN_IN_DEFER
  at t.cul:3:26"

# Reading an unknown member of a builtin namespace raises AttributeError at the
# access site (naming the member), instead of silently yielding nil and failing
# later at the call. Interp (eval_property) and JIT (object_get_ic) must agree
# on kind + message + position — the position is the receiver expression, not
# the member token. `keys`/`has` (dict builtins) still dispatch; only genuinely
# absent members raise. Also covers a builtin method name that is NOT a dict
# builtin (`push`) and the bare-value read form.
check_same "ns missing member call"   'IO.read_all()'
check_same "ns missing member bare"   'let x = IO.read_all'
check_same "ns missing (FS)"          'FS.typo("x")'
check_same "ns array-method name"     'IO.push(1)'
check_same "ns via bound value"       'let x = IO
x.read_all()'

# Same for the culebra-source namespaces (src/preambles/*.cul). These are built
# by a different path on each backend — the interp's lazy binder vs the JIT's
# builder thunk — so the position agreement is worth pinning separately. One
# module (the cheapest) covers it: naming another only re-splices a second
# preamble into the JIT entry module.
check_same "lazy ns missing call"     'Time.time()'
check_same "lazy ns missing bare"     'let x = Time.typo'
check_same "lazy ns via bound value"  'let x = Time
x.typo'

# The well-known property contract (a Function bound to drop/iter/has_next/
# next takes no arguments) throws from four places. Three carried a position already; the
# method-template check inside build_class_meta printed location-less under
# the JIT because nothing published the op position before the call, while
# the interp stamped the CLASS_DECL node.
check_same "wk contract proto method"  'class P { new() { self.x = 1 }
  next(n) { n } }'
check_same "wk contract overload set"  'class P { __drop__() { nil }
  __drop__(a) { a } }'
check_same "wk contract ctor slot"     'class P { new() { self.__drop__ = fn (a) { a } } }
P.new()'
check_same "wk contract trait default" 'trait P { tag() -> Long
  next(x) { x } }'

# for-in's counted-range fast path type-checks the endpoints and step inline
# (value_to_long) instead of building a Range object. These are runtime
# errors; the JIT used to report them at the `for` keyword because compile()'s
# PosGuard had already restored the position, while the interp (and the JIT's
# own expression-context compile_range) report at the range expression.
check_same "for range float step"     'for x in 0..5 by 2.5 { }'
check_same "for range float lo"       'for x in 0.0..5 { }'
check_same "for range float hi"       'for x in 0..5.0 { }'
check_same "for range var float step" 'let s = 2.5
for x in 0..5 by s { }'
check_same "for range nested"         'fn f() { for x in 0..5 by 2.5 { } }
f()'

# The `.iter()` method on a range routes through the same runtime builder;
# the JIT used to hand it position 0:0, printing a location-less ValueError.
check_same "range iter zero step"     'for i in (0..5 by 0).iter() { }'
check_same "range iter unbounded"     'let x = (0..).iter()'

# A range value may hold Float endpoints; what needs integers (iteration,
# grid, slicing) reports at its own site, and a non-numeric endpoint at the
# range expression.
check_same "range endpoint string"    "let r = 'a'..1"
check_same "range var float iter"     'let r = 0.5..3
for x in r { }'
check_same "range float iter method"  'let x = (0.5..3).iter()'
check_same "range float slice"        'let x = [1, 2, 3][0.5..2]'
check_same "range float grid"         'let g = grid(0.5..2, 0..2)'
check_same "range contains stepped"   'let c = (0..10 by 2).contains(3)'

# A native handle method is entered with no line/col (the thunk ABI carries
# none), so its entry point backfills the published call site — one case per
# wrapped entry point. Every case fails offline (refused / unbound / bad path).
# Skipped when the binary was built without Http.
printf 'Http\n' > "$TMP/probe.cul"
if "$CULEBRA" --vm "$TMP/probe.cul" >/dev/null 2>&1; then
  check_same "client transport"      'let c = Http.client("http://127.0.0.1:1")
c.get("/")'
  # `into` is checked by a helper shared with the Http.* adapters, which throw
  # positionless on purpose — only the entry-point backfill positions this one.
  check_same "client into type"      'let c = Http.client("http://127.0.0.1:1")
c.get("/", into: 5)'
  check_same "client with body"      'let c = Http.client("http://127.0.0.1:1")
c.post("/", "x")'
  check_same "client request"        'let c = Http.client("http://127.0.0.1:1")
c.request("GET", "/")'
  check_same "server serve unbound"  'let s = Http.server()
s.serve()'
  check_same "server bind refused"   'let s = Http.server()
s.bind(-1)'
  check_same "server listen refused" 'let s = Http.server()
s.listen(-1)'
  check_same "server static bad dir" 'let s = Http.server()
s.static("/x", "/no/such/dir/here")'
fi

# A UFCS call reports at its ARGUMENTS node, as the interp always has. The JIT
# was using the chain root its enclosing walk installed, which names the
# receiver instead — on the positional branch and on the kwargs one.
check_same "ufcs dispatch no args"    'fn g(a, b) { a }
let x = 1
x.g()'
check_same "ufcs dispatch extra args" 'fn g(a, b) { a }
let x = 1
x.g(1, 2)'
check_same "ufcs dispatch typed"      'fn g(a: String) { a }
let x = 1
x.g()'
# The kwargs UFCS branch reports through a different call than the positional
# one, and was still naming the receiver after the latter was fixed.
check_same "ufcs kwarg bad type"      'fn g(a, k: Long = 1) { a }
let x = 1
x.g(k: "bad")'
check_same "ufcs kwarg unknown"       'fn g(a, k: Long = 1) { a }
let x = 1
x.g(zz: 1)'

# A wrapped C++ class (wrap.h) reaches its methods through that same ABI, so
# the exception its body raises — a RuntimeError with no location — is
# positioned by the thunk. One case per thunk shape.
check_same "wrap method body"      'let c = __Foreign.Counter.new(10)
c.divide(0)'
check_same "wrap borrowed body"    'let b = __Foreign.Box.new(5)
b.slot(1)'

# A handle-typed parameter (wrap.h Gap A/B) resolves through the same
# thunk ABI: its TypeError/ClosedError/ArityError must land at the same
# position on both backends too.
check_same "wrap arg type"    'let c = __Foreign.Counter.new(1)
let b = __Foreign.Box.new(1)
c.merge(b)'
check_same "wrap arg closed"  'let c = __Foreign.Counter.new(1)
let o = __Foreign.Counter.new(2)
o.drop()
c.merge(o)'
check_same "wrap arg missing" 'let c = __Foreign.Counter.new(1)
c.scale()'

# A File handle method is entered through a thunk ABI with no line/col, so it
# hands the published call site to the same helper the interp calls with its
# own — one case per method that can fail. lines()/chunks() report where the
# ITERATOR was built (the position the interp's closure captured), not at the
# loop pulling it, so those two cases put the two on different lines.
printf 'a\nb\n' > "$TMP/in.txt"
check_same "file read closed"   "let f = File.open('$TMP/in.txt')
f.close()
f.read()"
check_same "file write rdonly"  "let f = File.open('$TMP/in.txt')
f.write('x')"
check_same "file flush closed"  "let f = File.open('$TMP/in.txt')
f.close()
f.flush()"
check_same "file seek whence"   "let f = File.open('$TMP/in.txt')
f.seek(0, 'bogus')"
check_same "file tell closed"   "let f = File.open('$TMP/in.txt')
f.close()
f.tell()"
check_same "file lines closed"  "let f = File.open('$TMP/in.txt')
let it = f.lines()
f.close()
for l in it { l }"
check_same "file chunks closed" "let f = File.open('$TMP/in.txt')
let it = f.chunks(2)
f.close()
for c in it { c }"

# A spread inside a sized array literal is a parse-time SyntaxError anchored
# at the spread element on both backends.
check_same "sized array spread" 'let a = [9, ...[8]](3)'
# Braces are an Object's: a list of values in them, the Set literal they once
# were, is a SyntaxError at its `{` that names `Set(...)`.
check_eq "brace set" 'let s = [{1, 2}]' \
  'SyntaxError: braces build an Object; a Set is written `Set(a, b)`
  at t.cul:1:10'
# A SharedBuffer view's method throws positionless in the runtime; every lane
# reports it at the call.
check_eq "view method error" '@packable
class S {
  a: BoundedArray<Int32, 1>
}
let buf = SharedBuffer.new(1, S)
let a = buf[0].a
a.push(1)
a.push(2)' 'IndexError: BoundedArray is full (capacity 1)
  at t.cul:8:1'
# Set(...)'s unhashable throw is positionless in the runtime; every lane
# reports it at the call.
check_same "Set(...) unhashable" 'let s = Set([1], 2)'
# Same gap on the non-IDENTIFIER-key path of an object literal: the sidecar
# hash on insert throws positionless, and the JIT must publish the object
# literal's position to match.
check_same "object literal unhashable key" 'let o = {([1], 2): "x"}'

# A binding inside an or-pattern is a parse-time SyntaxError anchored at the
# binding name, in every pattern position (match arm, destructure, for
# binding, parameter) and at any nesting depth.
check_same "or-bind match arm"  'match 1 { a | _ => a, _ => 0 }'
check_same "or-bind ctor arm"   'enum R { Ok(T), Err(E) }
match R.Ok(1) { Ok(x) | Err(x) => x, _ => 0 }'
check_same "or-bind destructure" 'let [5 | a] = [7]'
check_same "or-bind nested"     'let {k: [_, b | 2]} = {k: [1, 2]}'
check_same "or-bind typed"      'match 1 { x: Long | _ => 0, _ => 1 }'
check_same "or-bind for"        'for [a | _] in [[1]] { a }'
check_same "or-bind param"      'fn f([a | _]) { a }'
# TYPE_ANNOTATION closes at the first non-Type alternative, so this parses as
# `((n: Long | Float) | 42)` — an or-pattern binding, not a wider Union.
check_same "or-bind type-then-literal" "match 1 { n: Long | Float | 42 => n, _ => 0 }"

# `static new` is a parse-time SyntaxError anchored at the name: the two
# backends used to sort it into the statics and then disagree about which
# binding of the class object's `new` survived.
check_same "static new" 'class Z {
  static new() { 1 }
}'
check_same "static new with ctor" 'class Z {
  new() { self.a = 1 }
  static new(x) { x }
}'
# `new(...) -> T` likewise: the constructor returns the instance, not its body.
check_same "new with return type" 'class Z {
  new() -> Z {}
}'

# A destructure's two throws both report the statement, not the leaf that
# failed: the shape mismatch and a `let`-less leaf's ImmutableError.
check_same "destructure mismatch"  'let [a, b] = [1]'
check_same "destructure immutable" 'let c = 0
[c] = [5]'

# A property write's receiver is Object only: Array/Tensor share to_object's
# wider read gate, but their inherited property sidecar is not a write
# surface. Every DOT write form rejects with the read path's wording.
check_same "prop write array recv"    'let a = [1, 2]
a.k = 9'
check_same "prop write tensor recv"   'let t = Tensor.from([1.0])
t.k = 5'
check_same "prop compound array recv" 'let a = [1]
a.k += 1'
check_same "prop ??= array recv"      'let a = [1]
a.k ??= 7'
check_same "prop write scalar recv"   '(5).a = 1'

# A Shared.new view rejects every write form as ImmutableError anchored at
# the statement (interp throws positionless); the compound pre-check must
# not shadow it with "missing property", and the `??=` receiver-kind
# rejects must not anchor at the property/subscript token.
check_same "compound shared view prop" 'let s = Shared.new({a: 1})
s.a += 1'
check_same "??= shared view prop"      'let s = Shared.new({a: 1})
s.a ??= 2'
check_same "??= shared view index"     "let s = Shared.new({a: 1})
s['a'] ??= 2"
check_same "??= packed field"          '@packable
class P {
  x: Float32 = 0.0
}
let buf = SharedBuffer.new(1, P)
buf[0].x ??= 2.0'
# The interp rejects a namespace unknown member at the DOT node in every
# write form, `??=` included (its plain read reports the chain head).
check_same "??= ns unknown member"     'Math.zzz ??= 1'

# A positionless error escaping a UFCS call backfills at the postfix
# chain's head (interp's eval() boundary), NOT the call site — the
# boundary channel set_call_boundary publishes. Explicit errors (arity,
# to_long's conversion read of the call-site channel) stay at the
# argument list.
check_same "ufcs native boundary"      'let h = hash
[1].h()'
check_same "ufcs stdlib boundary"      '[1].hash()'
check_same "ufcs stdlib arity"         '(3).println(4)'
check_same "ufcs to_long call site"    "'ab'.to_long()"
# The display walker's too-deep ValueError is positionless; both the
# direct println and its UFCS spelling publish the chain position.
check_same "println too-deep direct"   'mut v = [0]
mut i = 0
while i < 6000 { v = [v]; i += 1 }
println(v)'
check_same "println too-deep ufcs"     'mut v = [0]
mut i = 0
while i < 6000 { v = [v]; i += 1 }
v.println()'

# `==` and the ordering operators reach a user `eq` / `cmp` from inside the
# comparison helper, so the invocation has no codegen call site of its own.
# An explicit error from that method's binder must report the operator's
# position, not wherever the last real call happened to be.
check_same "== overload dispatch"      'class P {
  new(x) { self.x = x }
  eq() { true }
  eq(a, b) { true }
}
let a = P.new(1)
let b = P.new(2)
println(a == b)'
check_same "< overload dispatch"       'class P {
  new(x) { self.x = x }
  cmp() { 0 }
  cmp(a, b) { 0 }
}
let a = P.new(1)
let b = P.new(2)
println(a < b)'
check_same "== typed eq param"         'class P {
  new(x) { self.x = x }
  eq(o: Long) { true }
}
let a = P.new(1)
println(a == P.new(1))'
# Derived eq/cmp declare `other`; calling one bare is a missing-required
# ArityError at the call, and an unorderable field pair is the same
# `cannot compare` TypeError the `<` operator raises.
check_same "derived eq bare"           '@derive(Eq)
class P {
  new(x) { self.x = x }
}
P.new(1).eq()'
check_same "derived cmp unorderable"   '@derive(Comparable)
class P {
  new(x) { self.x = x }
}
println(P.new([1]) < P.new([2]))'
# An unknown @derive trait is reported by the static pass, so it fires before
# anything runs — the same instant on every backend, and independent of
# whether the declaration is ever reached.
check_same "derive unknown trait"      'println("before")
@derive(Eq, Nope)
class P {
  new(x) { self.x = x }
}'
# An enum's variants are Eq and Hashable by construction; `@derive` on one is
# rejected by the same static pass, at the decorator.
check_same "derive on enum"            'println("before")
@derive(Eq, Hash)
enum Flag {
  On,
  Off,
}'
check_same "derive unknown in fn"      'println("before")
fn mk() {
  @derive(Nope)
  class P {
    new(x) { self.x = x }
  }
  P
}
println("declared")'
# A getter with parameters is the same shape: the static pass reports it, so
# an unreached declaration fails too.
check_same "getter with params"        'println("before")
class C {
  new() { }
  get g(a) {
    a
  }
}'
check_same "getter with params in fn"  'println("before")
fn mk() {
  class C {
    new() { }
    get g(a) {
      a
    }
  }
  C
}
println("declared")'

# A declared return type is checked against the value the call produced, so
# the violation reports at the CALL, not at the declaration — including the
# implicit-return form, where the JIT has no `return` node to stamp.
check_same "return type tail"          'fn f() -> String {
  5
}
f()'
check_same "return type explicit"      'fn f() -> String {
  return 5
}
f()'
check_same "return type lambda"        'let g = fn () -> String { 7 }
g()'
# A trait default is a function like any other: same check, same anchor.
# (A class method cannot declare a return type — the grammar has no slot
# for one — so a trait default is where a method-shaped body gets checked.)
check_same "return type trait default" 'trait T {
  base() -> Long
  as_str() -> String {
    self.base()
  }
}
class C {
  new() { }
  base() {
    2
  }
}
C.new().as_str()'
# Two same-name methods in one trait: the static pass rejects the
# declaration (a trait has no overload set to merge them into).
check_same "trait duplicate method"    'println("before")
trait T {
  m() -> Long
  d() -> Long { 1 }
  d(a) -> Long { a }
}'
# A packed field write reports at the member — the field name is what the
# message is about — while the rest of a property write reports at the
# statement.
check_same "packed field write miss"   '@packable
class Pt {
  x: Long
  new(v) { self.x = v }
}
let buf = SharedBuffer.new(2, Pt)
buf[0].zz = 4'
check_same "packed view write miss"    '@packable
class Pt {
  x: Long
  new(v) { self.x = v }
}
let buf = SharedBuffer.new(2, Pt)
let v = buf[0]
v.zz = 4'

# An uncaught top-level throw is program exit: the top level's own bindings
# leak un-dropped (§17), while the scopes the throw passes through still
# release deterministically, defers first. The interpreter used to finalize
# its top-level bindings here (its scope-exit pass ran unsuppressed), which
# showed up as an extra `drop` line the compiled backends never printed.
DROP_CLASS='class R {
  n = 0
  new(k) { self.n = k }
  __drop__() { println("drop " + to_string(self.n)) }
}'
check_eq "top-level binding leaks"     "$DROP_CLASS
let a = R.new(1)
throw 'x'"
check_eq "top-level block drops"       "$DROP_CLASS
let a = R.new(1)
{
  let b = R.new(2)
  throw 'x'
}"
check_eq "top-level defer then drop"   "$DROP_CLASS
{
  defer { println('defer') }
  let b = R.new(2)
  throw 'x'
}"
check_eq "in-flight temp dies first"   "$DROP_CLASS
fn boom() { throw 'x' }
{
  defer { println('defer') }
  let xs = [R.new(1), R.new(2), boom()]
}"

# A for-in step raises positionless when `has_next()` answers with something
# that has no truthiness. The interpreter reports it at the statement it was
# running, so the protocol advance publishes the `for` node for the backfill.
GATE_CLASS='class S {
  n = 0
  iter() { self }
  has_next() { "yes" }
  next() { let v = self.n; self.n = v + 1; v }
}'
check_same "for-in has_next type"      "$GATE_CLASS
let s = S.new()
for x in s {
  println(x)
}"
check_same "for-in has_next in fn"     "$GATE_CLASS
fn go(s) {
  for x in
      s {
    println(x)
  }
}
go(S.new())"
check_same "chained has_next type"     "$GATE_CLASS
println(S.new().iter().count())"

# Tensor methods whose runtime helper throws without a position: the anchor
# is the head of the chain on both backends. A parenthesized receiver is the
# case that separates "head of the chain" from "wherever the call site
# happens to point", so each of these appears in both spellings.
TENSOR_T='let t = Tensor.from([1.0, 2.0])'
check_same "tensor pow bad exponent"   "$TENSOR_T
t.pow('x')"
check_same "tensor pow parenthesized"  "$TENSOR_T
(t).pow('x')"
check_same "tensor reshape bad dim"    "$TENSOR_T
t.reshape([1, 'x'])"
check_same "tensor reshape paren"      "$TENSOR_T
(t).reshape([1, 'x'])"
# `t.dot(t)` used to be the failing case here, back when the binding refused
# any rank but 2. It does not fail any more: 0194ae1b took that check out
# because tensorlib validates the shapes itself, and a rank-1 inner product is
# a legitimate thing to ask for -- that commit's own message calls the change
# out. A dot that genuinely fails needs mismatched shapes.
check_same "tensor dot shape"          "$TENSOR_T
t.dot(Tensor.from([1.0, 2.0, 3.0]))"
check_same "tensor dot paren"          "$TENSOR_T
(t).dot(Tensor.from([1.0, 2.0, 3.0]))"
check_same "tensor dot after step"     "$TENSOR_T
let u = t.reshape([2, 1])
t.dot(Tensor.from([1.0, 2.0, 3.0]))"
check_same "tensor to_array rank"      "$TENSOR_T
let s = t.sum(0)
s.to_array()"
check_same "tensor axis type"          "$TENSOR_T
t.sum('x')"
check_same "tensor argmax axis type"   "$TENSOR_T
t.argmax('x')"

# A built-in method call whose keyword IS bindable (the sort family's
# keyword-only `reverse:`) still owes the argument list's structural errors,
# which the interpreter raises from its argument scan. The receiver must
# resolve the name first — a member error outranks them — and an unbindable
# keyword outranks them too.
check_same "kw then positional"        "[3, 1].sorted_by(reverse: true, fn (x) { x })"
check_same "kw then surplus"           "[3, 1].sorted(reverse: true, 5)"
check_same "duplicate kw builtin"      "[3, 1].sorted(reverse: true, reverse: false)"
check_same "member error outranks"     "(5).sorted(reverse: true, 5)"
check_same "kw error outranks"         "'abcdef'.truncate(max: 3, 5)"
# The sort family binds a typed positional parameter and a keyword-only one,
# so the callback's declared type answers before the keyword's — the sorter
# checks the callback from the body, which is one step too late.
check_same "callback type before kw"   "[3, 1].sorted_by(5, reverse: 5)"
# A namespace answers the member before the argument list is scanned, so a
# name it does not carry outranks the list's structural errors; a member it
# does carry lets them through.
check_same "ns member before list"     "Math.zzz(a: 1, 2)"
check_same "ns member before dup kw"   "Math.zzz(a: 1, a: 2)"
check_same "ns member keeps list err"  "Math.abs(x: 1, 2)"
# `_` is a sink for a plain assignment only: a compound one reads its target
# first, and nothing ever binds that name.
check_same "compound sink"             "_ += 1"
check_same "coalesce sink"             "_ ??= 1"
check_same "sort_by type before kw"    "mut a = [3, 1]
a.sort_by(5, reverse: 5)"
# A stdlib global is an ordinary immutable root-env binding: a bare write to
# one is a reassignment, not a declaration, wherever it appears — and the RHS
# has already run when it throws.
check_same "assign builtin fn"         "println = 5"
check_same "assign builtin ns"         "Math = 5"
check_same "assign lazy module"        "assert_eq = 5"
check_same "assign builtin in fn"      "fn f() { range = 5 }
f()"
check_same "assign builtin in block"   "{
  iota = 5
}"
check_same "assign builtin in arm"     "if true {
  Time = 5
}"
check_same "assign builtin destructure" "[println] = [5]"
check_same "assign builtin before let" "println = 5
let println = 1"

# The `@value` contract's declaration half. Each is a compile-time SyntaxError
# reported at the offending member (lint reports the same text pre-eval), so
# both lanes must name the same position as well as the same message.
check_same "value untyped field"       "@value class A {
  x = 1
}"
check_same "value non-scalar field"    "@value class A {
  s: String
}"
check_same "value self-referential"    "@value class A {
  inner: A
}"
# A field's annotation is a name, and a name the program also gives to a class
# that is not a value is not a value's: whichever of the two is in scope, and
# wherever the other stands.
check_eq "value field, plain class of the name" "class Tag { new(@s) {} }
fn local() {
  @value class Tag { new(@n: Long) {} }
  Tag.new(1).n
}
@value class Holder {
  t: Tag
}" 'SyntaxError: @value class `Holder`: field `t` has non-value type `Tag` (expected Long, Float, Bool, or another @value class)
  at t.cul:7:3'
check_eq "value field, plain class declared later" "@value class Tag { new(@n: Long) {} }
@value class Holder {
  t: Tag
}
fn local() {
  class Tag { new(@s) {} }
  Tag.new('a').s
}" 'SyntaxError: @value class `Holder`: field `t` has non-value type `Tag` (expected Long, Float, Bool, or another @value class)
  at t.cul:3:3'
check_eq "value field, every class of the name a value" "@value class Tag { new(@n: Long) {} }
fn local() {
  @value class Tag { new(@f: Float) {} }
  Tag.new(1.5).f
}
@value class Holder {
  t: Tag
  new(t) { self.t = t }
}
println([local(), Holder.new(Tag.new(2)).t.n])" '[1.5, 2]'
# A stdlib value class is a value by its name, but only where the program
# declares nothing of that name: its own `Vector3` answers for itself.
check_eq "value field, the program's Vector3 holding itself" "@value class Vector3 {
  n: Long
  inner: Vector3
}" 'SyntaxError: @value class `Vector3`: field `inner` has non-value type `Vector3` (expected Long, Float, Bool, or another @value class)
  at t.cul:3:3'
check_eq "value field, the program's Vector2 and Vector3 holding each other" "@value class Vector2 {
  b: Vector3
}
@value class Vector3 {
  a: Vector2
}" 'SyntaxError: @value class `Vector2`: field `b` has non-value type `Vector3` (expected Long, Float, Bool, or another @value class)
  at t.cul:2:3'
check_eq "value field, a trait named Vector2" "trait Vector2 {
  len() -> Float
}
@value class Body {
  shape: Vector2
}" 'SyntaxError: @value class `Body`: field `shape` has non-value type `Vector2` (expected Long, Float, Bool, or another @value class)
  at t.cul:5:3'
check_same "value drop method"         "@value class A {
  x: Long
  __drop__() { 1 }
}"
check_same "value drop field"          "@value class A {
  __drop__: Long
}"
check_same "value and packable"        "@value @packable class A {
  x: Int32
}"
check_same "value on enum"             "@value enum E { A }"
check_same "value undeclared self write" "@value class A {
  x: Long
  new() { self.x = 1; self.y = 2 }
}"
check_same "value undeclared in method"  "@value class A {
  x: Long
  new() { self.x = 1 }
  bump() { self.n = 1 }
}"
check_same "value undeclared in closure" "@value class A {
  x: Long
  new() { self.x = 1; let f = fn () { self.q = 2 }; f() }
}"
# An inlined `@value` construction binds its parameters without a call, so the
# typed-parameter check cannot resolve its position the way ChkArg does (from
# the thread-locals a real call publishes). It reports the argument's own
# expression instead — the same place the boxed path lands on.
check_same "value inline typed param" "@value class A {
  x: Long
  new(x: Long) { self.x = x }
}
A.new('"'"'nope'"'"').x"
check_same "value inline typed param 2nd" "@value class A {
  x: Long
  y: Long
  new(x: Long, y: Long) { self.x = x; self.y = y }
}
A.new(1, '"'"'nope'"'"').y"

# An error the stdlib raises, uncaught: at the user's call into it, never at a
# line of the preamble — whose numbering differs between the executor (the
# spliced modules) and the baked JIT modules (each on its own), so a leak
# would diverge as well as mislead.
export CULEBRA_AUDIO=off CULEBRA_CANVAS_HEADLESS=1
check_eq "stdlib native, uncaught" 'let ok = 1
let s = Audio.Sound("not audio")' \
  'ValueError: not a valid WAV, MP3 or Ogg audio stream
  at t.cul:2:9'
check_eq "stdlib native, two modules" 'Canvas.init(4, 4)
let s = Audio.Sound("not audio")' \
  'ValueError: not a valid WAV, MP3 or Ogg audio stream
  at t.cul:2:9'
check_eq "stdlib throw, uncaught" 'let ok = 1
let m = StateMachine.new({initial: "a", states: {a: 1}})' \
  "TypeError: expected Object for state 'initial', got String
  at t.cul:2:9"

check_eq "stdlib dunder, uncaught" 'let d = Time.seconds(1)
let n = "x".size()
let e = d + 5' \
  "TypeError: expected Duration, got Long
  at t.cul:3:9"

# An exception no `catch` clause takes goes on as it was raised: the report
# is the one the program gives with the `try` taken away, on both lanes. The
# body keeps its line and column in both spellings (a blank first line where
# the `try {` was), so the two reports are compared byte for byte. With a
# fourth argument `untraced`, the first line only: the value goes on with no
# trace (docs/internals/vm.md §6.2).
check_passthrough() {
  local name="$1" body="$2" clauses="$3" untraced="${4-}"
  printf '\n%s\n' "$body" > "$TMP/bare.cul"
  printf 'try {\n%s\n} %s\n' "$body" "$clauses" > "$TMP/t.cul"
  local want out_i out_j rc_want rc_i rc_j
  want=$("$CULEBRA" --vm "$TMP/bare.cul" 2>&1); rc_want=$?
  out_i=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1); rc_i=$?
  out_j=$("$CULEBRA" --jit "$TMP/t.cul" 2>&1); rc_j=$?
  want=${want//bare.cul/t.cul}
  [[ -n "$untraced" ]] && want="${want%%$'\n'*}"$'\n  at 2:3'
  if [[ "$out_i" != "$want" || $rc_i -ne $rc_want ]]; then
    echo "FAIL passthrough [$name vm]: want (rc $rc_want) $want"
    echo "  got (rc $rc_i): $out_i"
    fail=1
  fi
  if [[ "$out_j" != "$want" || $rc_j -ne $rc_want ]]; then
    echo "FAIL passthrough [$name jit]: want (rc $rc_want) $want"
    echo "  got (rc $rc_j): $out_j"
    fail=1
  fi
}
check_passthrough "thrown string"   '  throw "boom"'            'catch Long { 1 }'
check_passthrough "thrown object"   '  throw {code: 1}'         'catch s: String { 1 } catch [a] { 2 }'
check_passthrough "runtime error"   '  nil.missing()'           'catch {kind: "ValueError"} { 1 }'
check_passthrough "rejecting guard" '  throw 7'                 'catch n: Long if n > 9 { 1 }'
check_passthrough "from a callee"   '  (fn () { [1][5] })()'    'catch NoSuchType { 1 }'
# A guard that throws and catches on its own must not move the position:
# its throw is the carrier's latest by the time the value is passed on. It
# took the trace with it, which the value goes on without rather than with
# the guard's.
check_passthrough "guard catches"   '  throw "boom"' \
  'catch e if (try { throw "inner" } catch _ { false }) { 1 }' untraced

# The line of code under the first call, which `check_same`'s wanted text leaves
# out: what stands before the position is counted as a terminal shows it (a
# wide character two, a tab itself), a line too long for one is cut around it,
# and one with nothing to see is not shown.
check_code() {
  local name="$1" body="$2" want="$3" lane out
  printf '%s\n' "$body" > "$TMP/t.cul"
  for lane in --vm --jit; do
    out=$(cd "$TMP" && "$CULEBRA" "$lane" t.cul 2>&1)
    out=$(sed 1,2d <<< "$out")
    if [[ "$out" != "$want" ]]; then
      echo "FAIL code line [$name $lane]:"; echo "$out"
      echo "  want:"; echo "$want"
      fail=1
    fi
  done
}
check_code "indented" 'fn f(x) {
  x.size() + x.no()
}
f("a")' \
'      2 |   x.size() + x.no()
        |              ^
  at t.cul:4:1'
check_code "wide, tab" $'let r = ["\u65e5\u672c",\t1 + "x"]' \
$'      1 | let r = ["\u65e5\u672c",\t1 + "x"]\n        |                 \t^'
pad=$(printf 'a%.0s' {1..200})
check_code "long" "let r = ['$pad', 1 + 'x', '$pad']" \
"      1 | ...${pad:0:57}', 1 + 'x', '${pad:0:50}...
        | $(printf ' %.0s' {1..63})^"
check_code "nothing to see" 'let r = (1 +
' ""

if [[ $fail -eq 0 ]]; then echo "jit_error_pos_test OK"; exit 0; fi
exit 1
