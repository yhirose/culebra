#!/usr/bin/env bash
# Regression test for the static lint pass (include/frontend/lint.h): the
# let-reassignment check must abort BEFORE eval (the sound subset) and
# must NOT flag the sound-negative cases. Driven end-to-end through the
# culebra binary so it exercises the real ModuleLoader wiring that all
# backends share. Usage: lint_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: lint_test.sh <culebra-binary>}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# A rejected case prepends inspect("RAN"); a correct before-eval abort means
# "RAN" never prints and the diagnostic is ImmutableError.
expect_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  if [[ "$out" == *RAN* || "$out" != *ImmutableError* ]]; then
    echo "FAIL reject [$1]: $out"; fail=1
  fi
}

expect_accept() {
  printf '%s\n' "$2" > "$TMP/t.cul"
  if ! out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1); then
    echo "FAIL accept [$1]: $out"; fail=1
  fi
}

# A SyntaxError hoisted before eval: a sound abort means "RAN" never prints and
# the diagnostic carries the expected substring. The wrappers below pin one
# message each — break/continue outside a loop (what the compiler also raises
# at compile time), and `return` outside a function.
expect_syntax_reject() {
  printf 'inspect("RAN")\n%s\n' "$3" > "$TMP/t.cul"
  out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  if [[ "$out" == *RAN* || "$out" != *SyntaxError* || "$out" != *"$2"* ]]; then
    echo "FAIL syntax-reject [$1]: $out"; fail=1
  fi
}
expect_loop_reject() { expect_syntax_reject "$1" "outside loop" "$2"; }

# A range pattern's bounds are numeric literals: a `by` step or a bare `..`
# does not parse as a pattern.
expect_syntax_reject "range pattern with by" "syntax error" \
  'match 1 { 0..10 by 2 => 1, _ => 0 }'
expect_syntax_reject "bare range pattern" "syntax error" \
  'match 1 { .. => 1, _ => 0 }'

# What a syntax error says was expected (frontend/syntax_error.h): the token
# that was missing by name, the operators that may follow any expression as
# "an operator", what may start one as "an expression", and never whitespace.
expect_syntax_message() { expect_syntax_reject "$1" "syntax error$3" "$2"; }
expect_syntax_message "unclosed array"      'x = [1, 2' \
  ", expecting ',', ']' or an operator."
expect_syntax_message "unclosed call"       'foo(1 2)' \
  ", unexpected '2', expecting ',', ')' or an operator."
expect_syntax_message "missing operand"     'y = (1 +' \
  ", expecting an expression."
expect_syntax_message "operator as operand" 'x = 1 +* 2' \
  ", unexpected '*', expecting an expression."
# The comma makes a Tuple, so parentheses round a lone spread are no literal.
expect_syntax_message "lone spread"         'let b = (...[1])' \
  ", unexpected ')', expecting ','"
expect_syntax_message "empty argument list" 'foo(' \
  ", expecting '**', '*', ')' or an expression."
expect_syntax_message "dangling else"       'if x { 1 } else' \
  ", expecting 'if' or '{'."
expect_syntax_message "condition, no block" 'while true 1' \
  ", unexpected '1', expecting '{' or an operator."
expect_syntax_message "for without in"      'for x xs { }' \
  ", unexpected 'xs', expecting ',' or 'in'."
expect_syntax_message "member access"       'x.' \
  ", expecting <IDENTIFIER>."
expect_syntax_message "parameter list"      'fn f(a b) { }' \
  ", unexpected 'b', expecting ':', '=', ',' or ')'."
expect_syntax_message "class body"          'class C { 1 }' \
  ", unexpected '1', expecting 'static', 'get', '}' or <IDENTIFIER>."
# A digit separator sits between digits: not doubled, trailing, or after a
# radix prefix.
expect_syntax_reject "doubled digit separator"   "syntax error" 'x = 1__0'
expect_syntax_reject "trailing digit separator"  "syntax error" 'x = 1_'
expect_syntax_reject "separator after a prefix"  "syntax error" 'x = 0x_ff'
# A `"..."` escape that is not one of the table's is a syntax error at its
# backslash (line 2 and on: the harness puts a line first), wherever the string
# sits; a malformed `\x` says where too.
bs_tail='a backslash is `\\`, or the string goes in single quotes, which have no escapes'
expect_syntax_reject "unknown escape" \
  't.cul:2:11: unknown escape `\0` in a string: a byte is written `\xHH` (the byte 0 is `\x00`)' \
  'let s = "a\0b"'
expect_syntax_reject "escape in a regex" "t.cul:3:14: unknown escape \`\\d\` in a string: $bs_tail" \
  'let x = 1
let r = "{x}(\d+)"'
expect_syntax_reject "escape in a triple string" "t.cul:3:3: unknown escape \`\\é\` in a string: $bs_tail" \
  'let t = """
  \é
  """'
expect_syntax_reject "escape in a nested string" "t.cul:2:12: unknown escape \`\\q\` in a string: $bs_tail" \
  'let s = "{"\q"}"'
# A line break after the backslash is named, not printed.
expect_syntax_reject "escape before a line break" \
  "t.cul:2:11: unknown escape \`\\\` before a line break in a string: $bs_tail" \
  'let s = "a\
b"'
expect_syntax_reject "short hex escape" 't.cul:2:10: invalid \x escape: expected two hex digits (\xHH).' \
  'let s = "\x4"'
# An object pattern's `...rest` comes last and there is one.
expect_syntax_reject "object rest not last" "invalid variable name" 'let {...r, a} = {}'
expect_syntax_reject "two object rests"     "invalid variable name" 'let {...r, ...s} = {}'
expect_syntax_reject "lone comma pattern"   "unexpected ','" 'let {,} = {}'
# The field parameter's old spelling gets the new one named.
expect_syntax_reject "old field parameter" \
  " A field parameter is written \`@x\`, not \`.x\`." 'class C { new(.x) { } }'
# `f(x:)` names a variable, so an undefined one is the NameError `f(x: x)` is.
printf 'fn f(nope = 0) { nope }\nf(nope:)\n' > "$TMP/t.cul"
out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
if [[ "$out" != *NameError*nope* ]]; then
  echo "FAIL f(nope:) is not a NameError: $out"; fail=1
fi
# ...and only there: a `.` where an expression is due is not a field parameter.
printf 'xs = [.5]\n' > "$TMP/t.cul"
out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
if [[ "$out" != *SyntaxError* || "$out" == *"field parameter"* ]]; then
  echo "FAIL syntax-reject [dot in an expression]: $out"; fail=1
fi
# Ahead of a byte, where peglib lists a skipped alternative by its first
# literal: the newline that may precede the block is still not what was
# missing.
expect_syntax_message "else, no block"      'if x { 1 } else 2' \
  ", unexpected '2', expecting 'if' or '{'."
# A comment left open wants its closer, though nothing lists its opener.
expect_syntax_message "unclosed comment"    'x = 1 /* open' \
  ", expecting '*/'."

# A double-quoted string that opened on an earlier line and was still open
# where the parse stopped is named after the message (frontend/parser.h,
# open_string_note). A `{` in one starts an interpolation, so the failure is
# reported wherever the text it swallowed stops making sense: the note says
# where the string began and which brace it was. The case is line 2 of the
# file, after the `inspect("RAN")` line.
expect_syntax_message "brace in a string" $'if s == "{" {\n  f("x")\n}\nf("y")' \
  ", unexpected 'y', expecting '}' or an operator. The string opened at 2:9 is still open: its '{' at 2:10 starts an interpolation (write '\\{' for a brace)."
expect_syntax_message "brace in a triple-quoted string" $'let t = """\n  a { b\n"""' \
  ", unexpected '\"', expecting '}' or an operator. The string opened at 2:9 is still open: its '{' at 3:5 starts an interpolation (write '\\{' for a brace)."
# One `"` does not close a triple-quoted string, so the brace after it counts.
expect_syntax_reject "quote before the brace" \
  " The string opened at 2:9 is still open: its '{' at 3:12 starts an interpolation (write '\\{' for a brace)." \
  $'let t = """\n  say "hi" { b\n"""'
# The brace is the one that did not close, not the first one in the string:
# an interpolation that closed is not at fault, and the innermost open one is.
expect_syntax_reject "quote forgotten after an interpolation" \
  " The string opened at 2:9 is not closed." \
  $'let s = "total: {n}\nlet t = n + 1'
expect_syntax_reject "second interpolation is the open one" \
  " The string opened at 2:9 is still open: its '{' at 4:5 starts an interpolation" \
  $'let p = """\n  a {n}\n  b {n.}\n"""'
expect_syntax_message "string never closed" $'let s = "open\nlet b = 2' \
  ", expecting '\\', '{', '\"' or <INTERPOLATED_CONTENT>. The string opened at 2:9 is not closed."
# Nothing is added where no such string is open: a failure on the string's
# own line, an escaped brace, or an error that has nothing to do with one.
expect_no_string_note() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  if [[ "$out" != *"syntax error"* || "$out" == *"The string opened"* ]]; then
    echo "FAIL no-string-note [$1]: $out"; fail=1
  fi
}
expect_no_string_note "same line"     'print("a {x +} c")'
expect_no_string_note "escaped brace" $'let u = "a \\{ b"\nlet v = (1 +'
expect_no_string_note "closed string" $'let w = "fine {1}"\nlet z = )'

# `stmt if c` is an `if` arm, a scope of its own: a declaration or a `defer`
# there is refused at the modifier. A bare write is not a declaration.
expect_postfix_reject() {
  expect_syntax_reject "$1" "cannot take a trailing \`if\` or \`unless\`" "$2"
}
expect_postfix_reject "postfix let"          'let a = 1 if true'
expect_postfix_reject "postfix mut"          'mut a = 1 unless false'
expect_postfix_reject "postfix let mut"      'let mut a = 1 if true'
expect_postfix_reject "postfix destructure"  'let (a, b) = (1, 2) if true'
expect_postfix_reject "postfix fn"           'fn f() { 1 } if true'
expect_postfix_reject "postfix class"        'class K {} unless false'
expect_postfix_reject "postfix enum"         'enum E { A } if true'
expect_postfix_reject "postfix effect fn"    'effect fn ask() if true'
expect_postfix_reject "postfix defer"        'fn f() { defer { inspect(1) } if true }'
expect_postfix_reject "postfix let in a fn nothing calls" \
  'fn f(c) { let a = 1 if c }'
expect_syntax_reject "postfix defer names the fix" "defer { if c" \
  'fn f() { defer { inspect(1) } unless false }'
# An `import` belongs to the top level, modifier or not: its own error.
expect_syntax_reject "postfix import" "must be at the top level" \
  "import m from './m.cul' if true"
# A clause with its binding left out is not one whose pattern is `{ err }`
# and whose body is the block on the next line.
expect_syntax_reject "catch without a binding, block below" "syntax error" \
  'let err = 1
try { 1 } catch { err }
{ inspect(2) }'
expect_accept "object pattern clause on one line" \
  'inspect(try { throw {err: 3} } catch {err} { err })'
expect_accept "postfix bare write"           'mut a = 0
a = 1 if true
(a, b) = (2, 3) unless false
a += 1 if true'

# Rejected: reassigning a `let` binding (hoisted ImmutableError).
expect_reject "top-level let reassign"  'let a = 1
a = 2'
expect_reject "fn-scope let reassign"   'f = fn () { let b = 1; b = 2 }'
expect_reject "if-arm let reassign"     'if true { let b = 1; b = 2 }'
expect_accept "if-arm let, then the name" 'if true { let b = 1 }
b = 2'
expect_reject "closure writes outer let" 'let a = 1
f = fn () { a = 2 }'
# A name a default reads is not a parameter, and a bare pattern declares
# nothing that is already there: the `let` each names stays immutable.
expect_reject "let read by a default"   'let n = 1
fn f(a = n) { n = 2 }'
expect_reject "let under a bare tuple"  'let a = 1
fn g(p) { (a, b) = p; a = 5 }'
expect_reject "let under a bare pattern" 'let a = 1
fn g(p) { [a, b] = p; a = 5 }'
# Only a `let` the write follows: a `mut` after it comes too late.
expect_reject "mut after the write"     'let a = 1
a = 2
mut a = 3'

# Rejected: a write to an enum variant, where the source shows the target is
# one (a variant reached through its enum, or a name bound once to one).
expect_reject "nullary variant field"   'enum Color { Red, }
Color.Red.x = 1'
expect_reject "let-held variant payload" 'enum S { C(Float), }
let c = S.C(1.0)
c._0 = 2.0'
expect_reject "bare-held variant member" 'enum S { C(Float), Z, }
c = S.Z
f = fn () { c.y = 2.0 }'
expect_reject "mut-held variant, never written" 'enum S { C(Float), }
mut c = S.C(1.0)
c._0 = 2.0'
expect_accept "write before the binding" 'enum S { Z, }
g = fn () { c.x = 1 }
c = S.Z'
expect_accept "reassigned name, a variant no more" 'enum S { C(Float), }
mut c = S.C(1.0)
c = {mut _0: 1.0}
c._0 = 2.0'
expect_accept "variant read, not written" 'enum S { C(Float), }
let c = S.C(1.0)
x = {mut _0: 0}
x._0 = c._0'

# Accepted (sound-negative — must NOT be flagged):
expect_accept "let mut reassign"        'let mut a = 1
a = 2'
expect_accept "mut reassign"            'mut a = 1
a = 2'
expect_accept "no reassign"             'let a = 1'
# A write the walk reaches before the `let` is the run's to refuse.
expect_accept "write before the let"    'let poke = fn () { fixed = 1 }
let fixed = 0'
expect_accept "mut before the write"    'let a = 1
mut a = 2
a = 3'
# A parameter, a loop's, a catch's and a pattern's binding are the run's too.
expect_accept "let over a parameter"    'f = fn (a) { let a = 1; a }'
expect_accept "declaring pattern"       'let (p, q) = (1, 2)'
# `{ }` is a scope boundary: the inner `let a` is block-local; the outer
# `a = 2` is a fresh auto-local, not a reassignment.
expect_accept "block-local then outer"  '{ let a = 1 }
a = 2'
# Separate function scopes: same name, no cross-scope reassignment.
expect_accept "separate fn scopes"      'f = fn () { let a = 1 }
g = fn () { let a = 2 }'

# Rejected: break / continue with no enclosing loop in the same function.
# A function / lambda / defer body is a loop boundary (break cannot cross it),
# so these abort before eval — the JIT segfaults or the interp aborts with an
# uncaught Break/ContinueSignal without this hoist.
expect_loop_reject "break top-level"          'break'
expect_loop_reject "continue top-level"       'continue'
expect_loop_reject "break in fn"              'fn f() { break }'
expect_loop_reject "continue in fn"           'fn f() { continue }'
expect_loop_reject "break in fn inside loop"  'for i in [1] { fn f() { break } }'
expect_loop_reject "break in defer in loop"   'for i in [1] { defer { break } }'
expect_loop_reject "continue in defer in loop" 'for i in [1] { defer { continue } }'

# Accepted (sound-negative — break / continue legitimately inside a loop):
expect_accept "break in while"          'mut n = 0
while true { n = n + 1; if n > 1 { break } }'
expect_accept "continue in while"       'mut n = 0
while n < 3 { n = n + 1; if n == 2 { continue } }'
expect_accept "break in for"            'for i in [1, 2] { break }'
expect_accept "break in if in for"      'for i in [1, 2] {
  if i == 2 { break }
}'
expect_accept "break in block in loop"  'for i in [1, 2] {
  { if i == 2 { break } }
}'
expect_accept "break in try in loop"    'for i in [1, 2] {
  try { if i == 2 { break } } catch e { }
}'
# A loop nested inside a fn re-establishes loop context; its break is fine
# even though the fn itself is inside an outer loop.
expect_accept "nested loop in fn"       'for i in [1] {
  fn f() { for j in [1, 2] { break } }
}'

# Rejected: a loop label that names no enclosing loop, and one that shadows an
# enclosing loop's. Both abort before eval, with the same message the bytecode
# compiler rejects with (`no enclosing loop labelled` / `duplicate loop label`).
expect_syntax_reject "unknown label" "no enclosing loop labelled 'nope'" \
  'for i in [1] { break nope }'
expect_syntax_reject "unknown label on continue" \
  "no enclosing loop labelled 'nope'" 'for i in [1] { continue nope }'
expect_syntax_reject "label names an inner loop from outside" \
  "no enclosing loop labelled 'inner'" 'for i in [1] {
  inner: for j in [1] { }
  break inner
}'
expect_syntax_reject "label is not a variable" \
  "no enclosing loop labelled 'v'" 'let v = 1
for i in [1] { break v }'
expect_syntax_reject "duplicate label" "duplicate loop label 'dup'" \
  'dup: for i in [1] { dup: for j in [1] { break dup } }'
expect_syntax_reject "duplicate label across loop forms" \
  "duplicate loop label 'dup'" 'dup: while true { dup: for j in [1] { break } }'
# `|>` takes a name and its arguments on its right: a name alone, a call an
# operator goes on after, or a parenthesized expression is no step.
expect_syntax_reject "pipe to a bare name" "expecting '('" 'let a = 1 |> to_string
inspect(a)'
expect_syntax_reject "pipe then an operator" "unexpected '*'" 'let a = 1 |> to_string() * 2'
expect_syntax_reject "pipe to an expression" "expecting <IDENTIFIER>" 'let a = 1 |> (to_string())'
# A label reaches no further than the enclosing function, so this is the plain
# no-loop-here rejection rather than an unknown label.
expect_loop_reject "labelled break in fn in loop" \
  'outer: for i in [1] { fn f() { break outer } }'
expect_loop_reject "labelled break in defer in loop" \
  'outer: for i in [1] { defer { break outer } }'

expect_accept "labelled break out of a nest" 'outer: for i in [1] {
  for j in [1] { break outer }
}'
expect_accept "labelled continue out of a nest" 'outer: for i in [1] {
  for j in [1] { continue outer }
}'
expect_accept "label reused in a sibling nest" 'outer: for i in [1] { break outer }
outer: for i in [1] { break outer }'
expect_accept "label reused inside a fn" 'outer: for i in [1] {
  fn f() { outer: for j in [1] { break outer } }
}'
expect_accept "label shadowed by a nested unlabelled loop" 'outer: for i in [1] {
  for j in [1] { for k in [1] { break outer } }
}'

# Duplicate parameter names: the earlier binding is unreachable (calls bind
# last-wins), so it aborts before eval with "SyntaxError: duplicate parameter".
expect_dup_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  if [[ "$out" == *RAN* || "$out" != *"duplicate parameter"* ]]; then
    echo "FAIL dup-reject [$1]: $out"; fail=1
  fi
}
expect_dup_reject "fn dup"              'fn f(x, x) { x }'
expect_dup_reject "fn dup non-adjacent" 'fn f(a, b, a) { a }'
expect_dup_reject "lambda dup"          'let g = |x, x| x'
expect_dup_reject "typed dup"           'fn f(x: Int, x: Int) { x }'
expect_dup_reject "param vs rest dup"   'fn f(x, *x) { x }'
expect_dup_reject "ctor dup"            'class C { new(a, a) { } }'
expect_dup_reject "method dup"          'class C { greet(name, name) { } }'
expect_dup_reject "trait sig dup"       'trait T { sig(a, a) }'

# Accepted (sound-negative): `_` sink may repeat; distinct names / patterns ok.
expect_accept "sink params repeat"      'fn f(_, _) { 1 }'
expect_accept "distinct params"         'fn f(x, y) { x + y }'
expect_accept "defaulted distinct"      'fn f(a, b = 5) { a }'
expect_accept "args-rest distinct"      'fn f(x, *args) { x }'
expect_accept "destructuring param"     'fn f({a, b}) { a }'
expect_accept "param shadowed by let"   'fn f(x) { let mut x = 1 }'

# Reserved parameter names: the callee binds `self` (the receiver) and `fn`
# (itself) unconditionally, so a same-named parameter would shadow that
# binding. Abort before eval with "SyntaxError: '<name>' is a reserved name":
# `self` by the parameter check, `fn` as the name no declaration may take
# (resolve.h's reserved_binds; every binding form in jit_error_pos_test.sh).
expect_reserved_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  if [[ "$out" == *RAN* || "$out" != *"is a reserved name"* ]]; then
    echo "FAIL reserved-reject [$1]: $out"; fail=1
  fi
}
expect_reserved_reject "fn self"        'fn f(self, x) { x }'
expect_reserved_reject "fn fn"          'fn f(fn) { 1 }'
expect_reserved_reject "self non-first" 'fn f(x, self) { x }'
expect_reserved_reject "lambda self"    'let g = |self| self'
expect_reserved_reject "method self"    'class C { m(self, x) { x } }'
expect_reserved_reject "ctor fn"        'class C { new(fn) { } }'
expect_reserved_reject "trait sig self" 'trait T { go(self) }'
expect_reserved_reject "kw-only fn"     'fn f(x, *, fn) { x }'
expect_reserved_reject "typed self"     'fn f(self: Int) { 1 }'

# Accepted (sound-negative): names that merely CONTAIN self/fn are ordinary.
expect_accept "selfie param"            'fn f(selfie, x) { selfie }'
expect_accept "myself param"            'fn f(myself) { myself }'
expect_accept "fn_ param"               'fn f(fn_) { fn_ }'
expect_accept "this param"              'fn f(this) { this }'

# `return` outside any function is a SyntaxError (docs §return; `Sys.exit`
# is the early-exit mechanism, and the module interface is `export`, so a
# top-level return value goes nowhere).
expect_return_reject() {
  expect_syntax_reject "$1" "return outside function" "$2"
}
expect_return_reject "top-level return value" 'return 5'
expect_return_reject "top-level bare return"  'return'
expect_return_reject "return in top if"       'if true { return 1 }'
expect_return_reject "return in top for"      'for i in [1] { return }'

# Accepted: `return` inside a function / lambda / method, or a defer closure
# (a defer body is its own closure, so its `return` exits the defer).
expect_accept "return in fn"            'fn f() { return 5 }'
expect_accept "return in nested loop"   'fn f() { for i in [1] { return i } }'
expect_accept "return in method"        'class C { m() { return 9 } }'
expect_accept "return in defer"         'fn f() { defer { return } }'
expect_accept "return in top defer"     'for i in [1] { defer { return } }'

# Malformed parameter lists: ordering rules that are certain to fail. Hoisted
# into lint.h so every backend rejects them pre-eval with the same message
# (the JIT previously accepted `**` not-last, a duplicate `*`, and a trailing
# bare `*` silently — those were interp/JIT divergences). `$3` is a substring
# of the expected SyntaxError message.
expect_param_reject() {
  printf 'inspect("RAN")\n%s\n' "$3" > "$TMP/t.cul"
  out=$("$CULEBRA" --vm "$TMP/t.cul" 2>&1)
  if [[ "$out" == *RAN* || "$out" != *SyntaxError* || "$out" != *"$2"* ]]; then
    echo "FAIL param-reject [$1]: $out"; fail=1
  fi
}
expect_param_reject "non-default after default" "non-default parameter 'b' follows a default parameter" 'fn f(a = 1, b) { b }'
# A destructuring parameter takes no default, so it is a required one: after
# a defaulted parameter no arity can fill it (the interp raised a runtime
# ArityError naming the synthetic slot; the JIT read the unfilled slab entry
# and crashed).
expect_param_reject "pattern after default" "non-default parameter '__destructure_1' follows a default parameter" 'let f = fn (a = 1, [b, c]) { b }'
expect_param_reject "args not last"     "'*args' must be the last parameter"        'fn f(*args, b) { b }'
expect_param_reject "args after sep"    "'*args' cannot follow a '*' separator"     'fn f(a, *, *args) { a }'
expect_param_reject "kwargs not last"   "'**' catch-all must be the last parameter" 'fn f(**kw, b) { b }'
expect_param_reject "dup separator"     "duplicate '*' keyword-only separator"      'fn f(a, *, b, *, c) { a }'
expect_param_reject "dangling separator" "named arguments must follow '*' separator" 'fn f(a, *) { a }'
# The same rules apply in every param-bearing form (lambda / method / trait).
expect_param_reject "lambda non-default" "non-default parameter 'b' follows a default parameter" 'let g = |a = 1, b| a'
expect_param_reject "method kwargs not last" "'**' catch-all must be the last parameter" 'class C { m(**kw, b) { } }'
expect_param_reject "trait sig dangling sep" "named arguments must follow '*' separator" 'trait T { sig(a, *) }'
# A field parameter (`new(@x)`) belongs to a class's `new` alone, `@x?` takes
# its type and default from the field's declaration, and it counts as an
# optional parameter for the ordering rule.
expect_param_reject "field param in fn"      "field parameter '@x' is only allowed in a class's \`new\`" 'fn f(@x) { x }'
expect_param_reject "field param in lambda"  "field parameter '@x' is only allowed in a class's \`new\`" 'let g = |@x| x'
expect_param_reject "field param in method"  "field parameter '@x' is only allowed in a class's \`new\`" 'class C { m(@x) { x } }'
expect_param_reject "field param in static"  "field parameter '@x' is only allowed in a class's \`new\`" 'class C { static m(@x) { x } }'
expect_param_reject "field param shadows a method" "duplicate member 'x'" 'class C { new(@x) { }
x() { 1 } }'
expect_param_reject "optional field typed"   "field parameter '@x?' takes its type and default from the field's declaration" 'class C { x = 1
new(@x?: Long) { } }'
expect_param_reject "optional field default" "field parameter '@x?' takes its type and default from the field's declaration" 'class C { x = 1
new(@x? = 2) { } }'
expect_param_reject "required field after optional" "non-default parameter 'y' follows a default parameter" 'class C { x = 1
new(@x?, @y) { } }'
# Against the class's declared fields: `@x` never lets an initializer run, a
# type must repeat the declaration's, `@x?` needs a declaration to default
# from, and a parameter that declares the field falls under the @value /
# @packable field rules like a body declaration.
expect_param_reject "field param over initializer" "cannot have an initializer" 'class C { x = 1
new(@x) { } }'
expect_param_reject "field param type disagrees" "disagrees with the declaration \`x: Long\`" 'class C { x: Long
new(@x: Float) { } }'
expect_param_reject "optional field undeclared" "declares no field \`y\`" 'class C { x = 1
new(@y?) { } }'
expect_param_reject "overloads disagree on a declared field" "disagrees with the declaration \`k: Long\`" 'class C { new(@k: Long) { }
new(@k: Float, s) { } }'
expect_param_reject "untyped overload of a typed declaration" "field parameter '@k' (untyped) disagrees with the declaration \`k: Long\`" 'class C { new(@k: Long) { }
new(@k, s) { } }'
expect_param_reject "typed overload of an untyped declaration" "disagrees with the untyped declaration of \`k\`" 'class C { new(@k) { }
new(@k: Long, s) { } }'
expect_param_reject "value field param untyped" "needs a type annotation" '@value
class C { new(@k) { } }'
expect_param_reject "packable field param untyped" "needs a type annotation" '@packable
class C { new(@k) { } }'
# The retired Fixed* names of the bounded collections say what they are now.
expect_param_reject "retired FixedString" "which is now spelled \`BoundedString<8>\`" '@packable
class C { s: FixedString<8> }'
expect_param_reject "retired FixedSet" "which is now spelled \`BoundedSet<Int32, 4>\`" '@packable
class C { s: FixedSet<Int32, 4> }'
expect_param_reject "retired FixedMap" "which is now spelled \`BoundedMap<Int32, Byte, 4>\`" '@packable
class C { m: FixedMap<Int32, Byte, 4> }'
# Dead code still rejected (the win over the interp's eval-time check, which
# would never run a never-evaluated branch).
expect_param_reject "dead-code malformed" "'**' catch-all must be the last parameter" 'if false { fn f(**kw, b) { } }'

# Accepted (sound-negative): every well-formed parameter shape must still run.
expect_accept "plain params"            'fn f(a, b) { }'
expect_accept "trailing defaults"       'fn f(a, b = 1, c = 2) { }'
expect_accept "args rest last"          'fn f(a, *args) { }'
expect_accept "kwargs rest last"        'fn f(a, **kw) { }'
expect_accept "kw-only after sep"       'fn f(a, *, b) { }'
expect_accept "kw-only default + plain" 'fn f(a, *, b = 1, c) { }'
expect_accept "default before sep"      'fn f(a = 1, *, b) { }'
expect_accept "sep then kwargs"         'fn f(a, *, b, **kw) { }'

# Malformed assignments: shapes the interp's eval_assignment rejects before any
# write. Hoisted into lint.h so every backend rejects them pre-eval (the JIT
# previously ran a keyword LHS like `if = 1` silently). Reuses the SyntaxError
# substring helper.
expect_param_reject "compound declares (let)"  "compound assignment cannot declare a new variable" 'let x += 1'
expect_param_reject "compound declares (mut)"  "compound assignment cannot declare a new variable" 'mut x += 1'
expect_param_reject "compound declares (??=)"  "compound assignment cannot declare a new variable" 'let x ??= 1'
# `??=` on a complex lvalue (index / property) is accepted: it extends past
# the former simple-variable-only MVP to Object dot/subscript and Array
# elements.
expect_accept "??= on index target"            'mut o = [1]
o[0] ??= 9'
expect_accept "??= on property target"         'mut o = { a: 1 }
o.a ??= 9'
expect_param_reject "keyword LHS (if)"         "left-hand side is invalid variable name" 'if = 1'
expect_param_reject "keyword LHS (true)"       "left-hand side is invalid variable name" 'true = 1'
expect_param_reject "keyword LHS (match)"      "left-hand side is invalid variable name" 'match = 1'
# Declaration introducers are reserved too: the PEG backtracks them to
# IDENTIFIER, so only this check keeps `class`/`import` from naming a variable.
expect_param_reject "keyword LHS (class)"      "left-hand side is invalid variable name" 'let class = 1'
expect_param_reject "keyword LHS (trait)"      "left-hand side is invalid variable name" 'let trait = 1'
expect_param_reject "keyword LHS (enum)"       "left-hand side is invalid variable name" 'let enum = 1'
expect_param_reject "keyword LHS (import)"     "left-hand side is invalid variable name" 'let import = 1'
expect_param_reject "keyword LHS (export)"     "left-hand side is invalid variable name" 'let export = 1'
expect_param_reject "keyword LHS (yield)"      "left-hand side is invalid variable name" 'let yield = 1'
# A lone non-identifier target used to be declared as a nameless slot, so the
# statement silently did nothing.
expect_param_reject "literal LHS"              "left-hand side is invalid variable name" '1 = 2'
expect_param_reject "compound tuple LHS"       "left-hand side is invalid variable name" 'mut a = 1
mut b = 2
(a, b) += (1, 2)'
# A call has no storage to write; both backends used to abort with a
# non-CulebraError (and with different text) instead of rejecting it.
expect_param_reject "call target"              "cannot assign to a function call result" 'let f = fn () { [1] }
f() = 3'
# `(f(), x)` is a CTOR_PATTERN tuple (`Ok(v)` style), so a call target only
# reaches PLACE_ASSIGN when the chain starts with something no pattern matches.
expect_param_reject "call target in place assign" "cannot assign to a function call result" 'mut fs = [fn () { 1 }]
mut x = 0
(fs[0].call(), x) = (1, 2)'

# Accepted (sound-negative): well-formed assignments must still run.
expect_accept "plain reassign"          'mut x = 0
x = 5'
# Place assignment: a chain target reads its receiver / index, a plain-name
# target writes (and may declare). Getting either wrong makes the sound
# undefined-variable pass reject a correct program at load.
expect_accept "place assign swap"       'mut p = [1, 2]
mut i = 0
mut j = 1
(p[i], p[j]) = (p[j], p[i])'
expect_accept "place assign declares"   'mut q = [1]
(fresh, q[0]) = (7, 6)
inspect(fresh)'
expect_accept "compound on mut"         'mut x = 1
x += 2'
expect_accept "??= on simple var"       'mut x = nil
x ??= 7'
expect_accept "index assign"            'mut o = [1]
o[0] = 9'

# Shadow: a declaration in a nested function may not shadow a variable of an
# enclosing function (not the top level) that is visible where the nested
# function is written; every declaring form counts (parameters, let,
# destructuring, parameter defaults, class field initializers). A name from a
# closed or sibling scope is not visible, so it is no error. Single-sourced in lint.h (lint::check_resolution); the JIT now routes
# through it instead of its own collect_fn_locals pass, so assert BOTH backends
# reject before eval. For-loop variables are block-scoped to the body and are
# captured by closures there — shadowing one was previously missed by the interp.
expect_shadow_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1)
    if [[ "$out" == *RAN* || "$out" != *ShadowError* ]]; then
      echo "FAIL shadow-reject [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
expect_shadow_accept() {
  printf '%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    if ! out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1); then
      echo "FAIL shadow-accept [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
expect_shadow_reject "inner param shadows let"   'fn outer() { let x = 1; fn inner(x) { x } }'
expect_shadow_reject "for-var simple inside loop" 'fn f() { for i in [1] { fn g(i) { i } } }'
expect_shadow_reject "for-var destructure inside" 'fn f() { for (i, x) in [(1, 2)] { fn g(x) { x } } }'
expect_shadow_reject "block-let nested fn"        'fn f() { { let b = 1; fn g(b) { b } } }'
expect_shadow_reject "tuple destructure"          'fn o() { let a = 1; fn i() { let (a, b) = (1, 2); a } }'
expect_shadow_reject "array destructure"          'fn o() { let a = 1; fn i() { let [a] = [1]; a } }'
expect_shadow_reject "object destructure"         'fn o() { let a = 1; fn i() { let {a} = {a: 2}; a } }'
expect_shadow_reject "param default declaration"  'fn o() { let a = 1; fn i(x = (let a = 2)) { x } }'
expect_shadow_reject "class field initializer"    'fn o() { let a = 1; class C { f = (let a = 2) } }'
# Accepted (sound-negative): out of scope, or a legitimate capture.
expect_shadow_accept "closed sibling block"       'fn o() { { let a = 1 }; fn i() { let a = 2; a }; i() }
o()'
expect_shadow_accept "other match arm"            'fn o(v) { match v { 1 => { let a = 1; a }, _ => { fn i() { let a = 2; a }; i() } } }
o(2)'
expect_shadow_accept "loop body not enclosing"    'fn o() { for k in [1] { let a = 1 }; fn i() { let a = 2; a }; i() }
o()'
expect_shadow_accept "for-var after loop"         'fn f() { for i in [1] { }; fn g() { let i = 2 } }'
expect_shadow_accept "toplevel for-var"           'for i in [1] { fn g(i) { i } }'
expect_shadow_accept "nested captures for-var"    'fn f() { for i in [1] { let y = i; fn g() { y } } }'
expect_shadow_accept "toplevel binding shadowable" 'let x = 1
fn f() { let x = 2; x }'
# A defer body is a frame of its own: what it binds is not the enclosing
# function's, so it shadows nothing — but it may not rebind what it captures.
expect_shadow_accept "defer body let"             'fn f() { defer { let r = 1; r } }
f()'
expect_shadow_accept "defer body catch binding"   'fn f() { defer { try { throw 1 } catch q { q } } }
f()'
expect_shadow_reject "defer body shadows fn let"  'fn f() { let r = 1; defer { let r = 2 } }'

# `let {*} = NS` takes names the block never wrote, so one that already means
# something where it is taken is refused, on every lane, before eval: a name
# an enclosing scope declares (the top level included, unlike a plain `let`),
# a parameter, an earlier `{*}`'s. Its misuses are SyntaxErrors at the parse.
expect_shadow_reject "wildcard over a top-level let" 'let sine = 1
{
  let {*} = Synth
  inspect(hz(69))
}'
expect_shadow_reject "wildcard over a parameter"     'fn f(render) {
  let {*} = Synth
  render
}'
expect_shadow_reject "wildcard twice in a block"     '{
  let {*} = Synth
  let {*} = Synth
}'
expect_shadow_accept "wildcard beside other names"   'let tone = 1
{
  let {*} = Synth
  inspect(hz(69) + tone)
}'
expect_wildcard_syntax_reject() {
  printf 'inspect("RAN")\n{\n%s\n}\n' "$3" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1)
    if [[ "$out" == *RAN* || "$out" != *SyntaxError* || "$out" != *"$2"* ]]; then
      echo "FAIL wildcard-syntax-reject [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
expect_wildcard_syntax_reject "after a statement" "comes before the other statements" 'let x = 1
let {*} = Synth'
expect_wildcard_syntax_reject "a parameter"       "only in \`let {*} = NS\`" 'fn f({*}) { 1 }'
expect_wildcard_syntax_reject "a loop variable"   "only in \`let {*} = NS\`" 'for {*} in [1] { }'
expect_wildcard_syntax_reject "a match pattern"   "unexpected '*'" 'match 1 { {*} => 1, _ => 2 }'
expect_wildcard_syntax_reject "mut"               "a plain \`let\` names" 'let mut {*} = Synth'
expect_wildcard_syntax_reject "an expression"     "a plain \`let\` names" 'let {*} = Synth.render'
expect_wildcard_syntax_reject "a native namespace" "\`Math\` is not one" 'let {*} = Math'
expect_wildcard_syntax_reject "a variable"        "\`o\` is not one" 'let {*} = o'

# --- Undefined variable (sound subset): a name bound in no enclosing scope
# and not a builtin is certain to raise NameError, so it aborts before eval
# (like ShadowError, and regardless of whether the code is reachable). That
# covers a read no declaration is visible to: after the scope that declared
# it has closed, or above its declaration. A NameError that depends on when
# a function runs (a closure called before the declaration it reads) or on
# a skipped declaration stays a catchable runtime error. Load-stage check,
# so it fires on every backend.
expect_undef_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1)
    if [[ "$out" == *RAN* || "$out" != *NameError* ||
          "$out" != *"undefined variable"* ]]; then
      echo "FAIL undef-reject [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
expect_undef_accept() {
  printf '%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    if ! out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1); then
      echo "FAIL undef-accept [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
expect_undef_reject "top-level read"          'inspect(zzz)'
expect_undef_reject "uncalled fn body read"   'fn f() { inspect(zzz) }'
expect_undef_reject "undefined object value"  'let o = {k: zzz}'
expect_undef_reject "undefined kwarg value"   'fn f(a) { a }
f(a: zzz)'
expect_undef_reject "undefined index base"    'zzz[0] = 1'
expect_undef_reject "read after block"        '{ let a = 1 }
inspect(a)'
expect_undef_reject "for var after loop"      'for i in [1] { inspect(i) }
inspect(i)'
expect_undef_reject "catch var after catch"   'try { throw "x" } catch e { inspect(e) }
inspect(e)'
expect_undef_reject "match binding after arm" 'match 1 { n => n }
inspect(n)'
expect_undef_reject "read above declaration"  'inspect(a)
let a = 1'
expect_undef_reject "while body leak"         'mut k = 0
while k < 1 { leaked = 99; k = k + 1 }
inspect(leaked)'
expect_undef_reject "fn in block leak"        'fn f() { { fn g() { 1 } }; g() }'
expect_undef_reject "closed block read in fn" 'fn f() { { w = 1 }; fn() { w } }'
# An `if` / `cond` / `?:` arm is a scope of its own.
expect_undef_reject "if arm leak"             'if true { leaked = 1 }
inspect(leaked)'
expect_undef_reject "else arm leak"           'if false { 0 } else { let leaked = 1 }
inspect(leaked)'
expect_undef_reject "else-if arm leak"        'if false { 0 } else if true { leaked = 1 }
inspect(leaked)'
expect_undef_reject "cond arm leak"           'cond { true => { leaked = 1 }, _ => 0 }
inspect(leaked)'
expect_undef_reject "ternary arm leak"        'true ? (leaked = 1) : 0
inspect(leaked)'
expect_undef_reject "sibling arm read"        'fn f(c) { if c { let a = 1 } else { a } }'
expect_undef_reject "fn in if arm leak"       'fn f() { if true { fn g() { 1 } }; g() }'
expect_undef_reject "if arm read in fn"       'fn f() { if true { w = 1 }; fn() { w } }'
# Accepted (sound-negative — must run on both backends):
expect_undef_accept "forward-ref fn body"     'fn a() { b() }
fn b() { 1 }
a()'
expect_undef_accept "closure before decl"     'let g = fn () { x }
let r = try { g(); nil } catch e { e.kind }
let x = 1
if r != "NameError" { throw "no NameError" }'
expect_undef_accept "skipped conditional decl" 'let c = false
c && (let q = 5)
let r = try { q } catch e { e.kind }
if r != "NameError" { throw "no NameError" }'
expect_undef_accept "skipped later test"      'fn f(a) { if a { 0 } else if (let m = 1) > 0 { 0 }; m }
let r = try { f(true) } catch e { e.kind }
if r != "NameError" { throw "no NameError" }
if f(false) != 1 { throw "no m" }'
expect_undef_accept "if init binding in arms" 'if let k = 1; k > 0 { inspect(k) } else { inspect(k) }'
expect_undef_accept "destructure binding"     'let (p, q) = (1, 2)
inspect(p + q)'
expect_undef_accept "for-var read"            'for i in [1, 2] { inspect(i) }'
expect_undef_accept "match arm binding"       'let v = match 1 { n => n }
inspect(v)'
expect_undef_accept "catch var"               'try { throw "x" } catch e { inspect(e) }'
expect_undef_accept "self in method"          'class C { f() { self } }'
expect_undef_accept "fn recursion"            'fn f(n) { if n > 0 { fn(n - 1) } else { 0 } }
inspect(f(3))'
expect_undef_accept "dunder __ARGS__"         'fn f(*xs) { __ARGS__.size() }
inspect(f(1, 2))'
expect_undef_accept "ufcs method name"        'let xs = [1]
inspect(xs.size())'
expect_undef_accept "object shorthand"        'let k = 1
let o = {k}'
expect_undef_accept "enum variant names"      'enum Color { Red, Green, Blue }
inspect(Color.Red)'

# Duplicate class members abort before eval on every backend (the interp
# used to keep the first definition silently; the JIT threw a catchable
# ImmutableError mid-definition). Static and instance members are separate
# namespaces, so a static/instance same-name pair stays accepted.
expect_dup_member_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1)
    if [[ "$out" == *RAN* || "$out" != *"duplicate member"* ]]; then
      echo "FAIL dup-member reject [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
expect_dup_member_accept() {
  printf '%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    if ! out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1); then
      echo "FAIL dup-member accept [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
# A duplicate static member or a field clashing with a method name is a
# "duplicate member" error. (Constructors AND operator/dunder methods DO
# overload now — see the accept / identical-sig cases below.)
expect_dup_member_reject "static"       'class A { static v = 1 static v = 2 }'
expect_dup_member_reject "field/method" 'class A { foo(x){1} foo: Long = 0 }'

# Two instance methods with an IDENTICAL positional-type signature are
# unreachable / ambiguous — rejected with a distinct message.
identical_sig_reject() {
  printf 'inspect("RAN")\n%s\n' "$2" > "$TMP/t.cul"
  for be in "--vm" "--jit"; do
    out=$("$CULEBRA" $be "$TMP/t.cul" 2>&1)
    if [[ "$out" == *RAN* || "$out" != *"identical signature"* ]]; then
      echo "FAIL identical-sig reject [$1 ${be#--}]: $out"; fail=1
    fi
  done
}
identical_sig_reject "same arity, no types" 'class A { m() { 1 } m() { 2 } }'
identical_sig_reject "same types"           'class A { m(x: Long) { 1 } m(y: Long) { 2 } }'
# Constructors overload on the same rule: an identical `new` signature is
# an unreachable-overload error, distinct signatures merge (accepted below).
identical_sig_reject "dup new same sig"     'class A { new(x: Long){self.x=x} new(y: Long){self.x=y} }'
# Operator/dunder methods overload on the same rule too — an identical
# signature is the same unreachable-overload error.
identical_sig_reject "dup dunder same sig"  'class A { __call__(x) { x } __call__(y) { y + 1 } }'

expect_dup_member_accept "static vs instance" 'class A { static m = 1 m() { 2 } }
inspect(A.m + A.new().m())'
expect_dup_member_accept "two classes" 'class A { m() { 1 } }
class B { m() { 2 } }
inspect(A.new().m() + B.new().m())'
# Instance-method multidispatch: same name, distinct positional-type sigs.
expect_dup_member_accept "method overload" 'class A { new(){} m(x: Long) { "l" } m(x: String) { "s" } }
inspect(A.new().m(1) + A.new().m("a"))'
expect_dup_member_accept "arity overload" 'class A { new(){} m() { 1 } m(x) { x } }
inspect(A.new().m() + A.new().m(41))'
# Constructor multidispatch: same name (`new`), distinct positional-type
# / arity sigs merge into one ctor dispatcher.
expect_dup_member_accept "ctor overload" 'class A { new(x: Long){self.t="l"} new(x: String){self.t="s"} new(){self.t="e"} }
inspect(A(1).t + A("a").t + A().t)'
# Dunder / operator multidispatch: same dunder name, distinct operand-type
# sigs merge into one dispatcher picked by the operand type.
expect_dup_member_accept "dunder overload" 'class A { new(n: Long){self.n=n} __add__(o: A){A(self.n+o.n)} __add__(k: Long){A(self.n+k)} }
inspect((A(2)+A(3)).n + (A(2)+10).n)'

# --- `culebra lint` CLI: advisory warnings (unused locals) in report mode ---
# `culebra lint <file>` prints diagnostics without running and sets exit code
# 0 (clean) / 1 (warnings only) / 2 (errors). A warning case must name the
# unused variable and exit 1; a sound-negative must be clean (exit 0).
#
# The expect_lint_* cases are collected and linted by run_lint_cases, one
# process for all the cases of each expectation: a process spends about 35 ms
# starting up and a case about 1 ms. Each case is its own `l.cul` in a
# directory of its own, so the diagnostics read as they do alone and a line
# names its case. A case the shared run cannot vouch for is linted alone by
# lint_case_alone, the check as it was, so a failure reads the same.
lint_kinds=(); lint_labels=(); lint_srcs=(); lint_wants=()
lint_case() {  # $1=warns|clean|error $2=label $3=source [$4=substring]
  lint_kinds+=("$1"); lint_labels+=("$2"); lint_srcs+=("$3"); lint_wants+=("${4:-}")
}
expect_lint_warns() { lint_case warns "$@"; }  # $1=label $2=source $3=substring
expect_lint_clean() { lint_case clean "$@"; }  # $1=label $2=source
expect_lint_error() { lint_case error "$@"; }  # $1=label $2=source

lint_case_alone() {  # $1=kind $2=label $3=source $4=substring
  local out rc
  printf '%s\n' "$3" > "$TMP/l.cul"
  out=$("$CULEBRA" lint "$TMP/l.cul" 2>&1); rc=$?
  case $1 in
    warns) if [[ $rc -ne 1 || "$out" != *"$4"* ]]; then
             echo "FAIL lint-warn [$2]: rc=$rc out=$out"; fail=1
           fi ;;
    clean) if [[ $rc -ne 0 || -n "$out" ]]; then
             echo "FAIL lint-clean [$2]: rc=$rc out=$out"; fail=1
           fi ;;
    error) if [[ $rc -ne 2 ]]; then
             echo "FAIL lint-error [$2]: rc=$rc out=$out"; fail=1
           fi ;;
  esac
}

# What the shared run vouches for. Clean: the run printed nothing and exited
# 0, so no case in it said anything. Warns: it exited 1, so no case had an
# error, and this case's own lines hold a warning and the substring. Error:
# this case's own lines hold an error, which alone exits 2. Lines are the
# run's stdout, split at each line that starts with a case's path.
run_lint_cases() {
  local d="$TMP/lintcases" n=${#lint_kinds[@]} i kind rc line idx
  local re='^[0-9]+:[0-9]+: (warning|error): '
  local -a dirs=() got=() warned=() erred=() sel=() files=()
  for ((i = 0; i < n; i++)); do dirs+=("$d/$i"); done
  mkdir -p "${dirs[@]}"
  for ((i = 0; i < n; i++)); do printf '%s\n' "${lint_srcs[i]}" > "$d/$i/l.cul"; done
  for kind in clean warns error; do
    sel=(); files=()
    for ((i = 0; i < n; i++)); do
      [[ ${lint_kinds[i]} == "$kind" ]] && { sel+=("$i"); files+=("$d/$i/l.cul"); }
    done
    [[ ${#sel[@]} -eq 0 ]] && continue
    "$CULEBRA" lint "${files[@]}" > "$d/$kind.out" 2> "$d/$kind.err"; rc=$?
    idx=-1
    while IFS= read -r line; do
      if [[ "$line" == "$d/"*"/l.cul:"* ]]; then
        idx=${line#"$d/"}; idx=${idx%%/*}
        [[ "${line#"$d/$idx/l.cul:"}" =~ $re ]] &&
          case ${BASH_REMATCH[1]} in warning) warned[idx]=1 ;; error) erred[idx]=1 ;; esac
      fi
      [[ $idx -ge 0 ]] && got[idx]+="$line"$'\n'
    done < "$d/$kind.out"
    for i in "${sel[@]}"; do
      case $kind in
        clean) [[ $rc -eq 0 && ! -s "$d/$kind.out" && ! -s "$d/$kind.err" ]] && continue ;;
        warns) [[ $rc -eq 1 && ! -s "$d/$kind.err" && -n "${warned[i]:-}" &&
                  "${got[i]:-}" == *"${lint_wants[i]}"* ]] && continue ;;
        error) [[ -n "${erred[i]:-}" ]] && continue ;;
      esac
      lint_case_alone "$kind" "${lint_labels[i]}" "${lint_srcs[i]}" "${lint_wants[i]}"
    done
  done
}

# Where the run would report it: the statement.
printf 'enum S { C(Float), }\nlet c = S.C(1.0)\nmut y = 0\n  (c._0, y) = (1.0, 2)\n' > "$TMP/l.cul"
out=$("$CULEBRA" lint "$TMP/l.cul" 2>&1); rc=$?
if [[ $rc -ne 2 || "$out" != *"l.cul:4:3: error: immutable property '_0'"* ]]; then
  echo "FAIL lint-error [enum variant write]: rc=$rc out=$out"; fail=1
fi
expect_lint_warns "unused let" 'fn f() { let a = 1; 2 }'        "unused variable 'a'"
expect_lint_warns "unused mut" 'fn f() { mut a = 1; a = 2; 3 }' "unused variable 'a'"
# Sound-negatives — must NOT warn:
expect_lint_clean "read let"        'fn f() { let a = 1; a + 1 }'
expect_lint_clean "closure capture" 'fn f() { let a = 1; || a + 1 }'
expect_lint_clean "compound is use" 'fn f() { mut a = 0; a += 1; a }'
expect_lint_clean "sink"            'fn f() { let _ = 1; 2 }'
# Parameters are deliberately never flagged: an unused parameter is
# overwhelmingly intentional (fixed dispatch/callback/method arity), so the
# check can't meet the zero-false-positive bar.
expect_lint_clean "unused param"    'fn f(x) { 1 }'

# --- a function with parameters under a name the runtime calls with none ---
# The declaration raises DropContractError when it runs; lint says so ahead of
# the run, at the member, without refusing the load (the raise is catchable).
expect_lint_warns "wk class method" 'class Machine {
  next(state) { state }
}
Machine' "l.cul:2:3: warning: 'next' must be a Function taking no arguments: a \`for\` calls it for each element."
expect_lint_warns "wk hook method" 'class Basket {
  __drop__(item) { item }
}
Basket' "l.cul:2:3: warning: '__drop__' must be a Function taking no arguments: the runtime calls it when the object is released. Give a function that takes arguments another name. (DropContractError when it runs)"
expect_lint_warns "wk overload arm" 'class Pool {
  __drop__() { nil }
  __drop__(conn) { conn }
}
Pool' "l.cul:3:3: warning: '__drop__' must be"
# An overload set no arm of which takes a parameter is a dispatcher all the
# same: the compiler refuses its second arm, and lint reads the same rule.
expect_lint_warns "wk overload of rest" 'class It {
  next() { 1 }
  next(*rest) { 2 }
}
It' "l.cul:3:3: warning: 'next' must be"
expect_lint_warns "wk literal key" 'fn f() { {name: 1, next: fn (req) { req }} }
f' "l.cul:1:20: warning: 'next' must be"
expect_lint_warns "wk lambda value" 'fn f() { {iter: |x| x} }
f' "l.cul:1:11: warning: 'iter' must be"
expect_lint_warns "wk trait default" 'trait Stepper {
  tag() -> Long
  has_next(by) { by }
}' "l.cul:3:3: warning: 'has_next' must be"
# A trait default under the release hook's name would never run: refused
# where it is declared, whatever it takes.
expect_lint_warns "wk hook as a trait default" 'trait Closes {
  tag() -> Long
  __drop__() { nil }
}' "l.cul:3:3: warning: '__drop__' cannot be a trait default: the runtime runs a class's own \`__drop__\`, never a default. Define it on the class. (DropContractError when it runs)"
# Sound-negatives: what the contract accepts, and names it does not cover.
# `drop` is one of those: a method, a static, a key, with any parameters.
expect_lint_clean "wk zero-arg method" 'class It {
  iter() { self }
  has_next() { false }
  next() { nil }
  __drop__() { nil }
}
It'
expect_lint_clean "drop with a parameter" 'class Basket {
  drop(item) { item }
}
Basket'
expect_lint_clean "trait requires the hook" 'trait Closes {
  __drop__()
}'
expect_lint_clean "trait default named drop" 'trait Closes {
  drop() { nil }
}'
expect_lint_clean "drop method without arguments" 'class Res {
  drop() { nil }
}
Res'
expect_lint_clean "drop key without arguments" 'fn f() { {id: 1, drop: fn () { nil }} }
f'
expect_lint_clean "wk rest-only method" 'class It {
  next(*rest) { rest }
}
It'
expect_lint_clean "wk static member" 'class Pool {
  static drop(conn) { conn }
}
Pool'
expect_lint_clean "wk data key" 'fn f() { {next: "/page/2", drop: false} }
f'
expect_lint_clean "wk trait requirement" 'trait Stepper {
  next(by)
}'
expect_lint_clean "wk lookalike name" 'class Machine {
  next_state(s) { s }
}
Machine'

# --- unused top-level bindings (imports + top-level let/mut) ---
expect_lint_warns "unused toplevel let" 'let g = 1'   "unused top-level binding 'g'"
expect_lint_warns "unused toplevel mut" 'mut g = 1'   "unused top-level binding 'g'"
# Read anywhere (incl. inside a fn / via UFCS) or re-exported ⇒ used.
expect_lint_clean "toplevel read"    'let g = 1
inspect(g)'
expect_lint_clean "toplevel read in fn" 'let g = 1
fn f() { g + 1 }'
expect_lint_clean "toplevel ufcs use" 'let inc = fn (x) { x + 1 }
inspect((5).inc())'
expect_lint_clean "toplevel exported"  'let g = 1
export { g }'
# A top-level fn/class is the export surface — never a candidate.
expect_lint_clean "toplevel fn not flagged" 'fn helper() { 1 }'
# Underscore opt-out on a top-level binding.
expect_lint_clean "toplevel underscore"  'let _g = 1'
# `import` is the other unused-toplevel candidate. Lint runs below the
# module-loading layer (pure AST, no filesystem access), so the imported
# path need not resolve to a real file.
expect_lint_warns "unused import" "import Math from 'std/math'
inspect(1)" "unused import 'Math'"
expect_lint_clean "used import"  "import Math from 'std/math'
inspect(Math.sqrt(4))"

# --- unreachable code (straight-line terminator + a following statement) ---
expect_lint_warns "unreachable after return" 'fn f() { return 1
inspect(2) }'                                    "unreachable code"
expect_lint_warns "unreachable after throw"  'throw "x"
inspect(1)'                                       "unreachable code"
expect_lint_warns "unreachable after break"  'for i in [1] { break
inspect(i) }'                                     "unreachable code"
expect_lint_warns "unreachable after continue" 'for i in [1] { continue
inspect(i) }'                                     "unreachable code"
# A terminator that IS the last statement is fine; a return inside an if does
# not make the enclosing block dead.
expect_lint_clean "return is last"    'fn f() { let a = 1
return a }'
expect_lint_clean "return in if branch" 'fn f(x) { if x { return 1 }
2 }'

# --- unreachable match arm (an unguarded arm that accepts everything) -------
expect_lint_warns "arm after a binding" 'fn f(v) { match v { x => x, 0 => 1 } }
inspect(f(1))'                                    "unreachable match arm"
expect_lint_warns "arm after a sink"    'fn f(v) { match v { _ => 0, 1 => 1 } }
inspect(f(1))'                                    "unreachable match arm"
expect_lint_warns "arm after an or with a sink" 'fn f(v) { match v { 1 | _ => 0, 2 => 1 } }
inspect(f(1))'                                    "unreachable match arm"
# A guard may reject, a test may fail, and the last arm has nothing after it.
expect_lint_clean "guarded binding"  'fn f(v) { match v { x if x > 0 => x, _ => 0 } }
inspect(f(1))'
expect_lint_clean "typed binding"    'fn f(v) { match v { x: Long => x, _ => 0 } }
inspect(f(1))'
expect_lint_clean "binding is last"  'fn f(v) { match v { 0 => 1, x => x } }
inspect(f(1))'
# The same for a `catch` clause after one that takes whatever was thrown.
expect_lint_warns "clause after a binding" 'inspect(try { 1 } catch e { 2 } catch Long { 3 })' \
                                                  "unreachable catch clause"
expect_lint_clean "guarded clause"   'inspect(try { 1 } catch e if e == 2 { 2 } catch e { 3 })'
# `Any`, bound or bare, takes everything too.
expect_lint_warns "arm after Any" 'fn f(v) { match v { Any => 1, Long => 2 } }
inspect(f(1))'                                    "unreachable match arm"
expect_lint_warns "clause after a binding typed Any" \
  'inspect(try { 1 } catch E: Any { 2 } catch Long { 3 })' "unreachable catch clause"
# A clause's pattern is a constant position, as an arm's is.
expect_lint_error "interpolated clause pattern" 'let x = 1
inspect(try { throw "v1" } catch "v{x}" { 1 } catch _ { 0 })'

# --- idioms: forms that run and say the same thing the long way ------------
# `x = x <op> y` -> `x <op>= y`
expect_lint_warns "self add"  'mut i = 0
i = i + 1
inspect(i)'                                       "can be 'i += …'"
expect_lint_warns "self sub"  'mut i = 9
i = i - 1
inspect(i)'                                       "can be 'i -= …'"
expect_lint_warns "self mul"  'mut i = 2
i = i * 3
inspect(i)'                                       "can be 'i *= …'"
# Sound-negatives. A longer chain is NOT the compound form: `i = i - a + b`
# means `(i - a) + b`, while `i -= a + b` would subtract the sum.
expect_lint_clean "chain is not compound" 'mut i = 9
let a = 1
let b = 2
i = i - a + b
inspect(i)'
expect_lint_clean "already compound"  'mut i = 0
i += 1
inspect(i)'
expect_lint_clean "different name"    'mut i = 0
let j = 5
i = j + 1
inspect(i)'
expect_lint_clean "self on the right" 'mut i = 0
i = 1 + i
inspect(i)'

# `.size()` against 0 -> `.empty()`
expect_lint_warns "size eq zero"  'let xs = [1]
inspect(xs.size() == 0)'                          "use .empty()"
expect_lint_warns "size gt zero"  'let xs = [1]
inspect(xs.size() > 0)'                           "use !….empty()"
expect_lint_warns "size ne zero"  'let xs = [1]
inspect(xs.size() != 0)'                          "use !….empty()"
expect_lint_warns "zero eq size"  'let xs = [1]
inspect(0 == xs.size())'                          "use .empty()"
# Sound-negatives: another bound, a comparison the rewrite would not preserve,
# and a same-named method that takes an argument.
expect_lint_clean "size eq one"   'let xs = [1]
inspect(xs.size() == 1)'
expect_lint_clean "size ge zero"  'let xs = [1]
inspect(xs.size() >= 0)'
expect_lint_clean "count eq zero" 'let s = "ab"
inspect(s.count("a") == 0)'

# `range(0, n)` -> `range(n)`
expect_lint_warns "range zero start" 'inspect(range(0, 5).collect())' \
                                                  "range(0, n) is range(n)"
expect_lint_warns "range zero step"  'inspect(range(0, 9, step: 3).collect())' \
                                                  "range(0, n) is range(n)"
# Sound-negatives: a start that is not 0, and the single-argument form.
expect_lint_clean "range one start"  'inspect(range(1, 5).collect())'
expect_lint_clean "range single arg" 'inspect(range(5).collect())'

# --- more positional arguments than the callee takes ----------------------
# The run drops them (a literal, a constructor) or fails (a `fn name`), so
# the count is the whole message. Only a callee the file settles is judged.
expect_lint_warns "surplus: fn declaration" \
'fn two(a, b) { a + b }
inspect(two(1, 2, 3))' "two takes 2 arguments, 3 given"
expect_lint_warns "surplus: function literal" \
'let one = fn (a) { a }
inspect(one(1, 2))' "one takes 1 argument, 2 given"
expect_lint_warns "surplus: lambda" \
'let id = |a| a
inspect(id(1, 2))' "id takes 1 argument, 2 given"
expect_lint_warns "surplus: class with no new" \
'class E {
  x = 1
}
inspect(E(1).x)' "E takes 0 arguments, 1 given"
# A @value class is built from keywords; positional arguments are dropped and
# the fields stay at their defaults (V(1, 2).y is 0), which is the slip this
# warning is for.
expect_lint_warns "surplus: @value takes keywords" \
'@value
class V {
  x: Long
  y: Long
}
inspect(V(1, 2).y)' "V takes 0 arguments, 2 given"
expect_lint_clean "surplus: @value with keywords" \
'@value
class V {
  x: Long
  y: Long
}
inspect(V(x: 1, y: 2).y)'
expect_lint_warns "surplus: field parameters count" \
'class P {
  new(@x, @y) {}
}
inspect(P(1, 2, 3).x)' "P takes 2 arguments, 3 given"
expect_lint_warns "surplus: default parameters count" \
'fn d(a, b = 2) { a + b }
inspect(d(1, 2, 3))' "d takes 2 arguments, 3 given"
expect_lint_warns "surplus: after a keyword-only separator" \
'fn k(a, *, b = 1) { a + b }
inspect(k(1, 2))' "k takes 1 argument, 2 given"
# Sound-negatives: the exact count, a callee that keeps the extras (*rest,
# __ARGS__), an overload, a name written to, a member, a generic class.
expect_lint_clean "surplus: exact count" \
'fn two(a, b) { a + b }
inspect(two(1, 2))'
# A `*` spread passes a count known only when it runs.
expect_lint_clean "surplus: a spread is not judged" \
'fn two(a, b) { a + b }
let xs = [2]
inspect(two(1, *xs, 3))'
expect_lint_clean "surplus: *rest keeps them" \
'fn v(a, *rest) { a }
inspect(v(1, 2, 3))'
expect_lint_clean "surplus: __ARGS__ keeps them" \
'let logger = fn (level) { __ARGS__.size() }
inspect(logger(1, 2, 3))'
expect_lint_clean "surplus: overload is not judged" \
'fn over(a: Long) { a }
fn over(a: String) { a }
inspect(over(1, 2))'
expect_lint_clean "surplus: written name is not judged" \
'mut f = fn (a) { a }
f = fn (a, b) { a + b }
inspect(f(1, 2))'
expect_lint_clean "surplus: a member is not judged" \
'let o = {m: fn (a) { a }}
inspect(o.m(1, 2))'
expect_lint_clean "surplus: generic class is not judged" \
'class Box<T> {
  v: T
}
inspect(Box(1, 2))'
expect_lint_clean "surplus: a parameter shadows the name" \
'fn two(a, b) { a + b }
let use = fn (two) { two(1, 2, 3) }
inspect(use(fn (a, b, c) { a }))'

# --- non-exhaustive enum match (falls through to nil, not an error) --------
expect_lint_warns "missing nullary variant" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Rect(w, h) => w * h } }
inspect(area(Shape.Circle(2.0)))' "doesn't handle: Origin"
expect_lint_warns "missing payload variant" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, x: Origin => 0.0 } }
inspect(area(Shape.Circle(2.0)))' "doesn't handle: Rect"
# A guarded arm may reject at runtime, so it does not count as covering the
# variant it names, even though the variant appears in the source.
expect_lint_warns "guarded arm does not count" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) if r > 0.0 => r, Rect(w, h) => w * h, x: Origin => 0.0 } }
inspect(area(Shape.Circle(2.0)))' "doesn't handle: Circle"
# Sound-negatives: every variant named (ctor patterns + a type pattern for
# the nullary one), a bare `_` catch-all, and a type pattern naming the enum
# itself (matches every variant, same as a bare catch-all).
expect_lint_clean "all variants named" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Rect(w, h) => w * h, x: Origin => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
expect_lint_clean "wildcard catch-all" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, _ => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
expect_lint_clean "enum-name type pattern is a catch-all" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, x: Shape => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
# A variant name two enums in this file both declare is ambiguous when
# referenced unqualified — skip rather than risk a false positive (the
# runtime itself would match either enum'\''s instance by name alone).
expect_lint_clean "ambiguous unqualified variant name" \
'enum A { Foo(Long), Bar }
enum B { Foo(String) }
fn f(x) { match x { Foo(n) => n } }
inspect(f(A.Foo(1)))'
# The `Enum.Variant` qualifier disambiguates even when the bare variant name
# collides across enums in this file.
expect_lint_clean "qualified ctor disambiguates" \
'enum A { Foo(Long), Bar }
enum B { Foo(String) }
fn f(x) { match x { A.Foo(n) => n, x: Bar => 0 } }
inspect(f(A.Foo(1)))'
# A bare type name is the same test without the binding: a variant's name
# covers that variant, the enum's name covers them all.
expect_lint_warns "bare variant name covers one" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Origin => 0.0 } }
inspect(area(Shape.Circle(2.0)))' "doesn't handle: Rect"
expect_lint_clean "bare variant names cover all" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Rect(w, h) => w * h, Shape.Origin => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
expect_lint_clean "bare enum name is a catch-all" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Shape => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
# `Any` takes every value, and `T?` what `T` takes.
expect_lint_clean "Any is a catch-all" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Any => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
expect_lint_clean "an optional variant covers it" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Rect(w, h) => w * h, o: Origin? => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
expect_lint_clean "Object takes every variant" \
'enum Shape { Circle(Float), Rect(Float, Float), Origin }
fn area(s) { match s { Circle(r) => r, Object => 0.0 } }
inspect(area(Shape.Circle(2.0)))'
# A type name tests, so the arm after it is reachable.
expect_lint_clean "arm after a bare type name" \
'fn f(v) { match v { Long => 1, _ => 0 } }
inspect(f(1))'
# No enum declared in the file at all: nothing to check against.
expect_lint_clean "no enum in file" \
'fn f(x) { match x { 1 => "one", _ => "other" } }
inspect(f(1))'

# Errors propagate through the same CLI with exit 2:
expect_lint_error "undefined var"      'fn f() { nope }'
expect_lint_error "break outside loop" 'fn f() { break }'

# --- effects / generators through the CLI ---
# The CLI must run its error checks over the *lowered* AST (what the backends
# run). On the raw parse, `effect fn` and `handle … with` bind names no
# analyzer knows, so operations, clause parameters and `resume` all read as
# undefined and every effects file fails to lint.
expect_lint_clean "effects tail-resumptive" 'effect fn ask()
inspect(handle { perform ask() } with ask(resume) { resume(1) })'
expect_lint_clean "effects effect fn body" 'effect fn ask()
effect fn double() { let n = perform ask(); n * 2 }
inspect(handle { double() } with ask(resume) { resume(21) })'
expect_lint_clean "effects multi-shot" 'effect fn choose(a, b)
inspect(handle { perform choose(1, 2) } with choose(a, b, resume) { [resume(a), resume(b)] })'
expect_lint_clean "effects return clause" 'effect fn get()
mut cell = 0
inspect(handle { perform get() } with get(resume) { resume(cell) } with return(v) { v + 1 })'
expect_lint_clean "generator yield" 'fn counter(n) { mut i = 0; while i < n { yield i; i += 1 } }
mut t = 0
for v in counter(3) { t += v }
inspect(t)'
# Advisory warnings run over the source as written, so bindings the lowering
# synthesizes are never reported: an abort clause deliberately never reads its
# `resume`, and a clause may ignore an operation argument.
expect_lint_clean "abort clause ignores resume" 'effect fn fail()
inspect(handle { perform fail(); "x" } with fail(resume) { "aborted" })'
expect_lint_clean "clause ignores an op arg" 'effect fn pair(x, y)
inspect(handle { perform pair(1, 2) } with pair(x, y, resume) { resume(x) })'
# The lowering rejects malformed effects by throwing; the CLI must turn that
# into an error diagnostic (exit 2) rather than aborting on uncaught exception.
expect_lint_error "two return clauses" 'effect fn a()
inspect(handle { perform a() } with a(r) { r(1) } with return(v) { v } with return(w) { w })'
expect_lint_error "duplicate clause" 'effect fn a()
inspect(handle { perform a() } with a(r) { r(1) } with a(r) { r(2) })'
# A real unused local elsewhere in the same file is still reported:
expect_lint_warns "unused local beside effects" 'effect fn ask()
fn helper() { let dead = 1; 2 }
inspect(handle { perform ask() } with ask(resume) { resume(helper()) })' "unused variable 'dead'"
# An `effect fn` body and each handler clause body are their own scopes, so an
# unused local written in one is reported (at its authored position) just like
# in any function.
expect_lint_warns "unused in effect fn body" 'effect fn ask()
effect fn work() { let dead = 1; perform ask() }
inspect(handle { work() } with ask(resume) { resume(2) })' "unused variable 'dead'"
expect_lint_warns "unused in handler clause body" 'effect fn ask()
inspect(handle { perform ask() } with ask(resume) { let dead = 1; resume(2) })' "unused variable 'dead'"
expect_lint_warns "unused in return clause body" 'effect fn ask()
inspect(handle { perform ask() } with ask(resume) { resume(2) } with return(v) { let dead = 1; v })' "unused variable 'dead'"
# Sound-negatives — locals that ARE used in these scopes must stay clean:
expect_lint_clean "used in effect fn body" 'effect fn ask()
effect fn work() { let n = perform ask(); n * 2 }
inspect(handle { work() } with ask(resume) { resume(2) })'
expect_lint_clean "used in handler clause body" 'effect fn ask()
inspect(handle { perform ask() } with ask(resume) { let doubled = 2 * 3; resume(doubled) })'
# A clause captures an enclosing local — that read must count, so no warning:
expect_lint_clean "clause captures enclosing local" 'effect fn ask()
fn f() { let base = 100; handle { perform ask() } with ask(resume) { resume(base) } }
inspect(f())'

# --- A generator's and an effect's body are held to the scope checks ---
# The lowerings replace such a body with a state machine. The checks read the
# module as written, so they see it as they see a plain body.
expect_reject "generator let reassign" 'fn g() { let a = 1; yield a; a = 2 }'
expect_reject "effect fn let reassign" 'effect fn op()
effect fn e() { let a = 1; perform op(); a = 2 }'
expect_reject "handle body let reassign" 'effect fn op()
handle { let a = 1; perform op(); a = 2 } with op(k) { k(nil) }'
expect_undef_reject "generator read after block" \
  'fn g() { { a = 1 }; yield a }'
expect_undef_reject "generator read after arm" \
  'fn g(c) { if c { a = 1 }; yield a }'
expect_undef_reject "generator read above declaration" \
  'fn g() { yield a; a = 1 }'
expect_undef_reject "effect fn read after loop" 'effect fn op(x)
effect fn e() { for x in [1] { perform op(x) }; x }'
expect_shadow_reject "closure in a generator shadows its local" \
  'fn g() { a = 1; f = fn () { let a = 2; a }; yield f() }'
expect_shadow_reject "closure in an effect fn shadows its local" 'effect fn op()
effect fn e() { a = 1; f = fn () { let a = 2; a }; perform op(); f() }'
expect_lint_error "generator read after block" 'fn g() { { a = 1 }; yield a }
inspect(g().collect())'
# An operation meets its handler by name when it is performed: one that no
# `effect fn` declares is no undefined name.
expect_undef_accept "an operation nothing declares" \
  'inspect(handle { perform op(1) } with op(x, k) { k(x + 1) })'

# --- `culebra lint` surfaces ShadowError like the run path ---
# Shadowing an enclosing function's local is a pre-eval ShadowError when the
# file runs; the CLI must report it too, at the same position, not stay clean.
expect_lint_error "shadow in nested fn" 'fn outer() {
  let x = 1
  fn inner() { let x = 2; x }
  inner() + x
}
inspect(outer())'
expect_lint_error "shadow in handler clause" 'effect fn ask()
fn outer() {
  let x = 1
  handle { perform ask() } with ask(resume) { let x = 2; resume(x) }
  x
}
inspect(outer())'
# Sound-negative: a same name in sibling (non-nested) scopes is not shadowing.
expect_lint_clean "same name in sibling scopes" 'fn a() { let x = 1; x }
fn b() { let x = 2; x }
inspect(a() + b())'
run_lint_cases

# --- directory argument: recurse into `.cul` files, like `culebra fmt` ---
DIRTMP=$(mktemp -d)
mkdir -p "$DIRTMP/sub"
printf 'inspect(1)\n' > "$DIRTMP/clean.cul"
printf "import Math from 'std/math'\ninspect(1)\n" > "$DIRTMP/sub/dirty.cul"
out=$("$CULEBRA" lint "$DIRTMP" 2>&1); rc=$?
if [[ $rc -ne 1 || "$out" != *"dirty.cul"*"unused import 'Math'"* || "$out" == *"clean.cul"* ]]; then
  echo "FAIL lint-dir-recurse: rc=$rc out=$out"; fail=1
fi
rm -rf "$DIRTMP"

# --- `test` / `parametrize` are ambient in a test file and nowhere else ---
# One pass over a directory holding both kinds has to get each right, which is
# why the ambients are set per file rather than once.
AMBTMP=$(mktemp -d)
printf 'test("named", fn () {\n  assert_eq(1, 1)\n})\n' > "$AMBTMP/test_amb.cul"
printf 'test("named", fn () {\n  assert_eq(1, 1)\n})\n' > "$AMBTMP/notatest.cul"
out=$("$CULEBRA" lint "$AMBTMP" 2>&1); rc=$?
if [[ $rc -ne 2 || "$out" == *"test_amb.cul"* ||
      "$out" != *"notatest.cul"*"undefined variable 'test'"* ]]; then
  echo "FAIL lint-test-ambients: rc=$rc out=$out"; fail=1
fi
rm -rf "$AMBTMP"

# --- `--fix`: mechanically remove unused-import lines ---
# A used import is left alone; an unused one is deleted and the file re-lints
# clean afterward. `--fix` reports the file it rewrote and exits 0.
FIXTMP=$(mktemp -d)
printf "import Math from 'std/math'\nimport IO from 'std/io'\n\nIO.inspect(Math.sqrt(4))\n" > "$FIXTMP/keep.cul"
out=$("$CULEBRA" lint --fix "$FIXTMP/keep.cul" 2>&1); rc=$?
if [[ $rc -ne 0 || -n "$out" ]]; then
  echo "FAIL lint-fix-noop-when-clean: rc=$rc out=$out"; fail=1
fi
if ! grep -q "^import Math" "$FIXTMP/keep.cul"; then
  echo "FAIL lint-fix-noop-when-clean: used import was removed"; fail=1
fi

printf "import Math from 'std/math'\nimport IO from 'std/io'\nimport Time from 'std/time'\n\nIO.inspect(1)\n" > "$FIXTMP/dead.cul"
out=$("$CULEBRA" lint --fix "$FIXTMP/dead.cul" 2>&1); rc=$?
if [[ $rc -ne 0 || "$out" != *"fixed 2 unused imports"* ]]; then
  echo "FAIL lint-fix-removes-unused: rc=$rc out=$out"; fail=1
fi
if grep -qE "^import (Math|Time)" "$FIXTMP/dead.cul"; then
  echo "FAIL lint-fix-removes-unused: a dead import survived: $(cat "$FIXTMP/dead.cul")"; fail=1
fi
if ! grep -q "^import IO" "$FIXTMP/dead.cul"; then
  echo "FAIL lint-fix-removes-unused: the live import was removed"; fail=1
fi
out=$("$CULEBRA" lint "$FIXTMP/dead.cul" 2>&1); rc=$?
if [[ $rc -ne 0 || -n "$out" ]]; then
  echo "FAIL lint-fix-removes-unused: file not clean after fix: rc=$rc out=$out"; fail=1
fi

# `--fix` deletes whole lines, so it must leave alone any dead import that
# shares its line with something else (the grammar allows `;`-joined
# statements). Deleting such a line drops the neighbour, and no re-parse check
# can catch it: the rest of the file still parses and lints just as cleanly.
# Three shapes, all of which must survive untouched:
#   a statement neighbour, a live import, a live import that shadows a builtin.
for shape in "import Math from 'std/math'; inspect(42)" \
             "import Alpha from './alpha'; import Beta from './beta'
inspect(Beta.x)" \
             "import Math from 'std/math'; import IO from 'std/io'
IO.inspect(1)"; do
  printf '%s\n' "$shape" > "$FIXTMP/shared.cul"
  before=$(cat "$FIXTMP/shared.cul")
  out=$("$CULEBRA" lint --fix "$FIXTMP/shared.cul" 2>&1); rc=$?
  if [[ "$(cat "$FIXTMP/shared.cul")" != "$before" ]]; then
    echo "FAIL lint-fix-shared-line: rewrote [$shape] -> [$(cat "$FIXTMP/shared.cul")]"; fail=1
  fi
  if [[ $rc -ne 1 || "$out" != *"skipped 1 unused import sharing a line"* ]]; then
    echo "FAIL lint-fix-shared-line: rc=$rc out=$out"; fail=1
  fi
done

# A write that fails must not be reported as a fix. (Skipped as root, which
# can write through a read-only mode.)
if [[ ${EUID:-$(id -u)} -ne 0 ]]; then
  printf "import Math from 'std/math'\ninspect(1)\n" > "$FIXTMP/ro.cul"
  chmod 444 "$FIXTMP/ro.cul"
  out=$("$CULEBRA" lint --fix "$FIXTMP/ro.cul" 2>&1); rc=$?
  if [[ $rc -ne 2 || "$out" != *"can't write"* || "$out" == *"fixed 1 unused import"* ]]; then
    echo "FAIL lint-fix-unwritable: rc=$rc out=$out"; fail=1
  fi
  chmod 644 "$FIXTMP/ro.cul"
fi
rm -rf "$FIXTMP"

# A directory holding no .cul file is a mistake, not a clean run — reporting
# exit 0 here would make lint a silent no-op in a CI gate.
EMPTYTMP=$(mktemp -d)
out=$("$CULEBRA" lint "$EMPTYTMP" 2>&1); rc=$?
if [[ $rc -ne 2 ]]; then
  echo "FAIL lint-empty-dir: expected exit 2, got rc=$rc out=$out"; fail=1
fi
rm -rf "$EMPTYTMP"

# --- unknown flags are an error, not a file name ---
# `lint --fixx a.cul` used to report "can't open '--fixx'" and then lint a.cul
# anyway, so a typo looked like a successful run that just didn't fix anything.
printf "import Math from 'std/math'\ninspect(1)\n" > "$TMP/opt.cul"
for bad in --fixx -f --help=1; do
  out=$("$CULEBRA" lint "$bad" "$TMP/opt.cul" 2>&1); rc=$?
  if [[ $rc -ne 2 || "$out" != *"unknown option '$bad'"* || "$out" == *"unused import"* ]]; then
    echo "FAIL lint-unknown-option [$bad]: rc=$rc out=$out"; fail=1
  fi
done

if [[ $fail -eq 0 ]]; then echo "lint_test OK"; exit 0; fi
exit 1
