#!/usr/bin/env bash
# Regression test for the REPL (include/cli/repl.h): what a session echoes and
# what state it carries across lines. Driving it needs a process with a piped
# stdin, so no .cul sweep can reach any of this. Each session asserts its own
# expected output — the cross-engine diff retired with the tree-walker's
# oracle duty (B7-c).
# Usage: repl_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: repl_test.sh <culebra-binary>}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# Never touch the developer's real history file.
export CULEBRA_HISTFILE="$TMP/history"

# Feed lines to one REPL session and capture everything it wrote.
session() { printf '%s\n' "$@" | "$CULEBRA" --vm 2>&1; }

# What a line echoes: a nil result is suppressed (`println` writes its own
# line and evaluates to nil — echoing that doubled every line of output), a
# non-nil result prints in its display form.
out=$(session "println('hello')" "nil" "if false { 1 }" "1 + 2" "'str'" \
              "[1, 2]" "{'k': 1}"); rc=$?
[[ $rc -eq 0 && "$out" == "hello"$'\n'"3"$'\n'"'str'"$'\n'"[1, 2]"$'\n'"{k: 1}" ]] ||
  { echo "FAIL echo: rc=$rc out=$out"; fail=1; }

# Multi-line input accumulates until the openers close, then evaluates once —
# and the `fn` declaration itself stays quiet.
out=$(session "fn g(a) {" "  a + 1" "}" "g(1)")
[[ "$out" == "2" ]] || { echo "FAIL continuation: $out"; fail=1; }

# An empty line inside an open construct is part of it: a multi-line string
# keeps it, and an error below it reports its own line.
out=$(session 'let s = "a' '' 'b"' "s.size()" "fn k() {" "" "  throw 'x'" "}" "k()")
[[ "$out" == *$'\n'"4"$'\n'*"(repl):3:3 in k"* ]] ||
  { echo "FAIL blank line in continuation: $out"; fail=1; }

# An error lists the calls that led to it, as a program's does.
out=$(session "fn f(x) { x + 'a' }" "f(1)")
[[ "$out" == *"to Long and String"$'\n  at (repl):1:11 in f\n  at (repl):1:1' ]] ||
  { echo "FAIL calls: $out"; fail=1; }
out=$(session "f(1 2)")
[[ "$out" == "SyntaxError: unexpected '2', "*$'\n  at (repl):1:5' ]] ||
  { echo "FAIL syntax error: $out"; fail=1; }

# Bindings outlive the line they were made on.
out=$(session "let x = 1" "x + 1" "mut m = 5" "m = m + 1" "m")
[[ "$out" == "1"$'\n'"2"$'\n'"5"$'\n'"6"$'\n'"6" ]] ||
  { echo "FAIL bindings: $out"; fail=1; }

# An `if` arm on a line is a scope of its own: what it declares is no session
# binding, and the name is free on the next line. A write to a session
# binding from an arm still lands in it.
out=$(session "if true { y = 1 }" "y" "y = 2" "y" "mut z = 0" \
              "if true { z = 5 }" "z")
[[ "$out" == "1"$'\n'*"NameError"*$'\n'"2"$'\n'"2"$'\n'"0"$'\n'"5"$'\n'"5" ]] ||
  { echo "FAIL if arm scope: $out"; fail=1; }

# A redeclaration lands in the same binding, so a closure made before it reads
# the new value — one persistent session environment, entry for entry.
out=$(session "mut c = 0" "let bump = fn () {" "  c = c + 1" "}" \
              "bump()" "mut c = 100" "bump()" "c")
[[ "$out" == *$'\n'"101" ]] || { echo "FAIL redeclare: $out"; fail=1; }

# ...and a closure can name a binding no line has made yet.
out=$(session "let h = fn () { later }" "h()" "let later = 5" "h()")
[[ "$out" == *"NameError"*$'\n'"5"$'\n'"5" ]] ||
  { echo "FAIL forward ref: $out"; fail=1; }

# A closure carries the cells for the session names it reads, so it means the
# same thing on a thread that has neither the session nor the Runtime those
# cells were minted in — an earlier line's binding, and a stdlib name whose
# session cell is still unbound (the worker resolves that one for itself).
out=$(session "let helper = fn (x) { x * 2 }" \
              "Parallel.map([1, 2], |x| helper(x))" \
              "Isolate.spawn(|| helper(5)).join()" \
              "Parallel.map([0 - 1, 0 - 2], |x| Math.abs(x))")
[[ "$out" == *$'\n'"[2, 4]"$'\n'"10"$'\n'"[1, 2]" ]] ||
  { echo "FAIL cross-thread session names: $out"; fail=1; }

# Mutability is the session's: a `let` over a `mut` takes it back, and a bare
# assignment to a name nothing holds declares it without one.
out=$(session "mut v = 1" "v = 2" "let v = 3" "v = 4" "w = 7" "w = 8")
[[ "$out" == "1"$'\n'"2"$'\n'"3"$'\n'*"ImmutableError"*$'\n'"7"$'\n'*"ImmutableError"* ]] ||
  { echo "FAIL mutability: $out"; fail=1; }

# `fn` overloads accumulate across lines the way they do down a statement list,
# and a same-arity redeclaration replaces just that arm.
out=$(session "fn f() { 1 }" "fn f(a) { 2 }" "f()" "f(1)" \
              "fn f() { 9 }" "f()" "f(1)")
[[ "$out" == "1"$'\n'"2"$'\n'"9"$'\n'"2" ]] || { echo "FAIL multifn: $out"; fail=1; }

# Classes, enums and the lazy stdlib namespaces, each first named on its own
# line — the session registers a namespace's builder once, when a line first
# mentions it.
out=$(session "class P { new(a) { self.a = a } }" "let p = P.new(21)" "p.a * 2" \
              "enum E { A, B }" "type_of(E.A)")
[[ "$out" == *"42"*"'A'"* ]] || { echo "FAIL classes: $out"; fail=1; }
out=$(session "Math.abs(-3)" "to_string(42)" "assert_eq(1, 1)" \
              "type_of(Time.now())" "[1, 2].map(|v| v * 2)")
[[ "$out" == "3"$'\n'"'42'"$'\n'"'Instant'"$'\n'"[2, 4]" ]] ||
  { echo "FAIL stdlib: $out"; fail=1; }

# A session binding outranks the stdlib name on every later line, including
# the calls the compiler would otherwise replace (a direct println/to_float,
# an Ns.f call, a counted `for i in range(...)`): nothing on a line may
# assume the name is the stdlib's.
out=$(session "let to_float = |x| 7" "to_float(1)" \
              "let Math = {abs: |x| 'mine'}" "Math.abs(0 - 3)" \
              "let range = |n| [n, n]" "for i in range(3) { println(i) }" \
              "let println = |x| 0" "println('stdlib?')")
[[ "$out" == *$'\n'"7"$'\n'*$'\n'"'mine'"$'\n'*$'\n'"3"$'\n'"3"$'\n'*$'\n'"0" ]] ||
  { echo "FAIL session binding over a stdlib call: $out"; fail=1; }

# ...and so does a method call that reaches the name through UFCS: a stdlib
# name the session rebound, and a name only the session declares.
out=$(session 'let inspect = |x| "mine"' "5.inspect()")
[[ "$out" == *$'\n'"'mine'" ]] ||
  { echo "FAIL session binding over a stdlib UFCS call: $out"; fail=1; }
out=$(session 'let shout = |s| s.upper() + "!"' "'hi'.shout()")
[[ "$out" == *$'\n'"'HI!'" ]] ||
  { echo "FAIL session binding as a UFCS call: $out"; fail=1; }

# An error leaves the session usable, and a failed declaration leaves the name
# undeclared rather than half-made.
out=$(session "1 + 'a'" "undefined_name" "let z = 1" "z = 2" "z" \
              "let q = undefined_thing" "q = 5" "q")
[[ "$out" == *"TypeError"*"NameError"*"1"*"ImmutableError"*"1"*"NameError"*"5"$'\n'"5" ]] ||
  { echo "FAIL errors: $out"; fail=1; }

# The echoed value's own lifetime: a resource bound to nothing drops right
# after the echo, not one line later.
out=$(session "class R {" "  new(n) { self.n = n }" "  __drop__() { println('DROP') }" "}" \
              "R.new(9)" "println('after')")
[[ "$out" == *"DROP"$'\n'"after" ]] || { echo "FAIL drop: $out"; fail=1; }

# The echo runs the value's `__str__`, which is the program's code: what it
# throws or raises is the line's failure, the value still drops before the
# next prompt, and the prompt goes on. An error the echo itself raises names
# no position, where the last op an earlier line ran would otherwise show.
out=$(session "class T {" "  __drop__() { println('DROP') }" \
              "  __str__() { throw 'boom' }" "}" "T()" \
              "class Z { __str__() { 1 / 0 } }" "Z()" \
              "class W { __str__() { 42 } }" "let w = W()" \
              "let z = [5, 6].map(|x| x)" "w" "1 + 1"); rc=$?
[[ $rc -eq 0 && "$out" == "DROP"$'\n'"uncaught: boom"*$'\n'"ZeroDivisionError: "*$'\n'"TypeError: __str__ must return a String"$'\n'"2" ]] ||
  { echo "FAIL echo __str__: rc=$rc out=$out"; fail=1; }

# A session name reached from two arms of the same function. The slot holding
# the session's cell is filled by an instruction the compiler emits where the
# name is first mentioned, and that is inside whichever arm mentioned it — so
# a call taking the other arm used to read an empty slot and segfault.
out=$(session "let helper = fn () { 7 }" \
      "let pick = fn (n) { if n == 2 { return helper() }; if n == 1 { return helper() + 1 }; 0 }" \
      "pick(1)" "pick(2)")
[[ "$out" == *$'\n'"8"$'\n'"7" ]] ||
  { echo "FAIL session branches: $out"; fail=1; }

# A bare write in a function is its own local unless the session declared the
# name (the second `z` used to be an ImmutableError on the session's).
out=$(session "let t1 = fn () { z = 5; z + 1 }" "let t2 = fn () { z = 6; z + 2 }" \
              "t1()" "t2()" "mut k = 1" "let bump = fn () { k = k + 1 }" "bump()" "k")
[[ "$out" == *$'\n'"6"$'\n'"8"$'\n'"1"$'\n'*$'\n'"2"$'\n'"2" ]] ||
  { echo "FAIL function-local bare decl: $out"; fail=1; }

# A `fn` an earlier line declared too still recurses through its own
# dispatch, not through the session's binding of the name, which a later line
# rebinds.
out=$(session "fn f(a, b) { a + b }" \
              "fn f(n) { if n == 0 { 'done' } else { f(n - 1) } }" \
              "let g = f" "let f = 5" "g(3)")
[[ "$out" == *$'\n'"'done'" ]] || { echo "FAIL own name across lines: $out"; fail=1; }

# A line declaring `fn` is refused as a file's is, and the session goes on.
out=$(session "for fn in [1] { 1 }" "1 + 1")
[[ "$out" == *"'fn' is a reserved name and cannot be declared"*$'\n'"2" ]] ||
  { echo "FAIL fn declared on a line: $out"; fail=1; }

# Out of the VM's slice is a report the session survives, not a crash.
out=$(session "let t = Tensor.from([[1.0]])" "1 + 1")
[[ "$out" == *$'\n'"2" ]] || { echo "FAIL slice recovery: $out"; fail=1; }

# The built-in trait behind `files()` comes in once the session has named the
# five methods it requires, over all its lines rather than on any one.
out=$(session "class Bare {}" "let b = Bare()" "b.read = |p| 'x'" \
              "b.list_dir = |p| p == '' ? ['a'] : []" "b.exists = |p| true" \
              "b.is_file = |p| p == 'a'" "b.is_dir = |p| p == ''" "b.files()")
[[ "$out" == *$'\n'"['a']" ]] ||
  { echo "FAIL trait methods across lines: $out"; fail=1; }

if [[ $fail -eq 0 ]]; then echo "repl_test OK"; exit 0; fi
echo "repl_test FAILED"; exit 1
