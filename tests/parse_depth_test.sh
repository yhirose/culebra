#!/usr/bin/env bash
# Regression test for the parser's behaviour on pathological nesting.
#
# Depth (include/frontend/parser.h's set_max_depth bound): deep
# machine-written nesting must be a SyntaxError, not a C-stack SIGSEGV;
# realistic generated nesting must still parse. Nesting descends through
# whichever recursive rule family probes first (a `[` tower dives through the
# *pattern* rules before the array literal), so all three bracket shapes are
# exercised.
#
# Time: nesting that parses must not backtrack exponentially. The towers below
# stay under 4000 rules deep, so they are pure time checks — they finish in
# milliseconds and would take 2^depth if peglib stopped memoizing the rules
# that alternatives sharing a consuming prefix re-parse (see TUPLE_PATTERN in
# grammar_def.h for the shape that depends on it).
# Usage: parse_depth_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: parse_depth_test.sh <culebra-binary>}"
TMP="${TMPDIR:-/tmp}/culebra_parse_depth_test.$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT
fail=0

deep() {  # deep <open> <close> <count> — `let x = <<<1>>>` nested N deep
  local n="$3" o="" c=""
  o=$(printf "%${n}s" | tr ' ' "$1")
  c=$(printf "%${n}s" | tr ' ' "$2")
  printf 'let x = %s1%s\nIO.println(1)\n' "$o" "$c"
}

run_ok() {  # run_ok <label> <expected-stdout> <culebra-args...>
  local label="$1" expected="$2" out
  shift 2
  if ! out=$("$CULEBRA" "$@" 2>&1) || [ "$out" != "$expected" ]; then
    echo "FAIL $label: expected '$expected', got: ${out:0:120}"
    fail=1
  fi
}

# --- too deep: clean SyntaxError, process must not crash -------------------
# `run`, `fmt` and `lint` all parse the file; peglib reports the bound
# through the logger, the ordinary parse-error channel, so each reports and
# exits with its usual error status. rc >= 128 is a signal death — the SIGSEGV
# this bound exists to prevent.
for shape in "[ ]" "{ }" "( )"; do
  set -- $shape
  deep "$1" "$2" 20000 > "$TMP/deep.cul"
  for cmd in "--vm" "fmt --check" "lint"; do
    out=$("$CULEBRA" $cmd "$TMP/deep.cul" 2>&1)
    rc=$?
    if [ $rc -ge 128 ]; then
      echo "FAIL $cmd deep '$1': died with signal (rc=$rc), expected a diagnostic"
      fail=1
    elif ! printf '%s' "$out" | grep -q "nesting too deep"; then
      echo "FAIL $cmd deep '$1': expected 'nesting too deep', got: ${out:0:120}"
      fail=1
    fi
  done
done

# --- realistic generated nesting still parses and runs ---------------------
deep "[" "]" 500 > "$TMP/ok.cul"
run_ok "500-deep array" 1 --vm "$TMP/ok.cul"
run_ok "500-deep array (jit)" 1 --jit "$TMP/ok.cul"

# --- nesting that parses must not backtrack exponentially ------------------
# `(` is the shape that costs: LET and MUTABLE are both optional, so
# EXPRESSION's first alternative (DESTRUCTURE_ASSIGN) reaches TUPLE_PATTERN
# for every `(`-initial expression, and TUPLE_PATTERN's two alternatives
# re-parse PATTERN at the same position. 200 parens took 2^200 steps until
# peglib's packrat filter started memoizing across a shared prefix.
deep "(" ")" 200 > "$TMP/paren.cul"
run_ok "200-deep parens" 1 --vm "$TMP/paren.cul"

# The same tower through TUPLE_PATTERN itself: nested single-element tuples,
# pattern and value alike.
{
  printf 'let mut '
  printf '(%.0s' $(seq 1 100); printf 'a'; printf ',)%.0s' $(seq 1 100)
  printf ' = '
  printf '(%.0s' $(seq 1 100); printf '1'; printf ',)%.0s' $(seq 1 100)
  printf '\nIO.println(a)\n'
} > "$TMP/tuple.cul"
run_ok "100-deep tuple pattern" 1 --vm "$TMP/tuple.cul"

# And through ARM_TUPLE_PATTERN, the copy a `match` arm parses with: peglib
# picks the rules it memoizes one by one, so the copy is its own case.
{
  printf 'IO.println(match 1 { '
  printf '(%.0s' $(seq 1 100); printf 'Long'; printf ',)%.0s' $(seq 1 100)
  printf ' => 0, _ => 1 })\n'
} > "$TMP/arm_tuple.cul"
run_ok "100-deep tuple arm pattern" 1 --vm "$TMP/arm_tuple.cul"

# --- flat width is not depth: long operator chains stay fine ---------------
# The subject is stack safety: a 50k-term chain must parse and be answered
# cleanly, never die on a signal. The bytecode compiler answers it with its
# frame-slot ceiling (a compile-time "--vm: unsupported: frame larger than
# N slots" reject, both compiled lanes) — a clean, positioned diagnostic,
# which is the language's documented limit for one flat expression since the
# tree-walker (which evaluated it) retired.
{
  printf 'let x = '
  printf '1+%.0s' $(seq 1 50000)
  printf '1\nIO.println(x)\n'
} > "$TMP/wide.cul"
out=$("$CULEBRA" --vm "$TMP/wide.cul" 2>&1); rc=$?
if [ "$rc" -ne 1 ]; then
  echo "FAIL 50k-term chain: expected the clean reject exit 1, got rc=$rc"; fail=1
elif ! printf '%s' "$out" | grep -q 'frame larger than'; then
  echo "FAIL 50k-term chain: expected the frame-slot reject, got: $out"; fail=1
fi

# --- the top level's budget is the wider one ---------------------------------
# Every dependency module runs in the top-level frame, so it is the frame that
# grows with the program: a 10k-element literal there runs, while the same
# literal in a function's frame is still the clean reject.
wide_list() {
  printf '['
  printf '1, %.0s' $(seq 1 10000)
  printf '1]'
}
{ printf 'let xs = '; wide_list; printf '\nIO.println(xs.size())\n'; } > "$TMP/wide_top.cul"
run_ok "10k-element literal at the top level" 10001 --vm "$TMP/wide_top.cul"
run_ok "10k-element literal at the top level (jit)" 10001 --jit "$TMP/wide_top.cul"
{ printf 'fn f() { '; wide_list; printf ' }\nIO.println(f().size())\n'; } > "$TMP/wide_fn.cul"
out=$("$CULEBRA" --vm "$TMP/wide_fn.cul" 2>&1)
if ! printf '%s' "$out" | grep -q 'frame larger than 8192 slots'; then
  echo "FAIL 10k-element literal in a function: expected the frame-slot reject, got: ${out:0:120}"; fail=1
fi

if [ $fail -eq 0 ]; then
  echo "parse_depth_test OK"
else
  exit 1
fi
