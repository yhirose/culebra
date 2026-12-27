#!/usr/bin/env bash
# `culebra test` must report a test that calls Sys.exit as a failure and go on
# to the rest. The process ending there hid every later verdict — and, at
# exit(0), reported the run green. Not reachable from a .cul sweep: the case
# is about what the runner process does.
# Usage: unit_runner_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: unit_runner_test.sh <culebra-binary>}"
[[ "$CULEBRA" = /* ]] || CULEBRA="$PWD/$CULEBRA"
# Physical: macOS keeps its temp dir behind a symlink the runner resolves.
TMP=$(cd "$(mktemp -d)" && pwd -P)
trap 'rm -rf "$TMP"' EXIT
fail=0

printf 'test("exits", fn () {\n  Sys.exit(0)\n})\n' > "$TMP/test_a.cul"
printf 'test("passes", fn () {\n  assert_eq(1, 1)\n})\n' > "$TMP/test_b.cul"
out=$(cd "$TMP" && "$CULEBRA" test --vm . 2>&1); rc=$?
[[ $rc -eq 1 ]] || { echo "FAIL rc: expected 1, got $rc"; echo "$out"; fail=1; }
[[ "$out" == *"ExitError"* ]] || { echo "FAIL: no ExitError reported"; echo "$out"; fail=1; }
[[ "$out" == *"1 passed, 1 failed"* ]] || { echo "FAIL summary: $out"; fail=1; }

# --slow: the run's time and the files over the bound, the slowest first, the
# same from children; the exit code is the tests'.
mkdir "$TMP/slow"
printf 'test("quick", fn () {\n  assert_eq(1, 1)\n})\n' > "$TMP/slow/test_a.cul"
printf 'Time.sleep(0.3)\n' > "$TMP/slow/test_b.cul"
printf 'test("naps", fn () {\n  Time.sleep(0.6)\n})\n' > "$TMP/slow/test_c.cul"
for jobs in 1 3; do
  out=$(cd "$TMP/slow" && "$CULEBRA" test --vm --jobs $jobs --slow 0.2 . 2>&1); rc=$?
  [[ $rc -eq 0 ]] || { echo "FAIL --slow rc ($jobs): $rc"; echo "$out"; fail=1; }
  tail=$(tail -n 3 <<< "$out" | sed -E "s/[0-9]+\.[0-9] s/N s/; s|$TMP/slow/||")
  want=$'took N s, 2 file(s) over 0.2 s\n  N s  test_c.cul\n  N s  test_b.cul'
  [[ "$tail" == "$want" ]] || { echo "FAIL --slow ($jobs): $out"; fail=1; }
  out=$(cd "$TMP/slow" && "$CULEBRA" test --vm --jobs $jobs --slow=0.2 --reporter json . 2>&1 | tail -n 1 | sed "s|$TMP/slow/||g")
  [[ "$out" =~ \"seconds\":[0-9.]+,\"slow\":\[\{\"source\":\"test_c.cul\",\"seconds\":0\.[0-9]+\},\{\"source\":\"test_b.cul\" ]] ||
    { echo "FAIL --slow json ($jobs): $out"; fail=1; }
done
out=$(cd "$TMP/slow" && "$CULEBRA" test --vm . 2>&1)
[[ "$out" != *took* ]] || { echo "FAIL: times without --slow: $out"; fail=1; }
for bad in "--slow x" "--slow -1" "--slow 1 --list" "--slow 1 --doc"; do
  (cd "$TMP/slow" && "$CULEBRA" test --vm $bad . > /dev/null 2>&1)
  [[ $? -eq 2 ]] || { echo "FAIL: accepted $bad"; fail=1; }
done

# Where an error was raised, by file: an imported module's line is not the test
# file's, whichever way the error reached the runner.
mkdir -p "$TMP/files/lib"
cat > "$TMP/files/lib/deep.cul" <<'EOF'
fn low(x) { x + 'a' }
export { low }
EOF
cat > "$TMP/files/lib/mid.cul" <<'EOF'
import deep from './deep.cul'
fn raises(x) { x + 'a' }
fn via(x) { deep.low(x) }
fn asserts() { assert_eq(1, 2) }
fn throws() { throw 'plain' }
export { raises, via, asserts, throws }
EOF
cat > "$TMP/files/test_a.cul" <<'EOF'
import mid from './lib/mid.cul'
test('own', fn () { 1 + 'a' })
test('own throw', fn () { throw 'mine' })
test('raised', fn () { mid.raises(1) })
test('deeper', fn () { mid.via(1) })
test('assert', fn () { mid.asserts() })
test('throw', fn () { mid.throws() })
test('again', fn () {
  try { mid.raises(1) } catch e { throw e }
})
test('moved', fn () {
  Sys.chdir('lib')
  1 + 'a'
})
EOF
json=$(cd "$TMP/files" && "$CULEBRA" test --vm --reporter json test_a.cul 2>&1)
got=$(sed -nE 's/.*"name":"([^"]*)".*"file":"([^"]*)","line":([0-9]+).*/\1 \2:\3/p' <<< "$json" |
  sed "s|$TMP/files/||")
want='own test_a.cul:2
own throw test_a.cul:3
raised lib/mid.cul:2
deeper lib/deep.cul:1
assert lib/mid.cul:4
throw lib/mid.cul:5
again lib/mid.cul:2
moved test_a.cul:13'
[[ "$got" == "$want" ]] ||
  { echo "FAIL files (json): $json"; diff <(echo "$want") <(echo "$got"); fail=1; }
# The snippet is of the test file, so only its own lines have one.
[[ $(grep -c '"snippet":""' <<< "$json") -eq 5 ]] || { echo "FAIL snippets: $json"; fail=1; }
out=$(cd "$TMP/files" && "$CULEBRA" test --vm test_a.cul 2>&1)
for line in "  FAIL own — TypeError: cannot apply '+' to Long and String
    at test_a.cul:2:21 in <lambda>
        2 | test('own', fn () { 1 + 'a' })
          |                     ^
" \
            "  FAIL raised — TypeError: cannot apply '+' to Long and String
    at lib/mid.cul:2:16 in raises
        2 | fn raises(x) { x + 'a' }
          |                ^
    at test_a.cul:4:24 in <lambda>
"; do
  [[ "$out" == *"$line"* ]] || { echo "FAIL files: no '$line': $out"; fail=1; }
done

# The same for a module that fails as it is imported, or is read to be.
printf "let a = 1\nlet b = a + 'x'\nexport { b }\n" > "$TMP/files/lib/bad.cul"
printf "import bad from './lib/bad.cul'\ntest('b', fn () { bad.b })\n" > "$TMP/files/test_b.cul"
out=$(cd "$TMP/files" && "$CULEBRA" test --vm test_b.cul 2>&1)
[[ "$out" == *$'String\n  at lib/bad.cul:2:9\n      2 | let b = a + \'x\'\n        |         ^\n'* ]] ||
  { echo "FAIL import: $out"; fail=1; }
printf "let a = 1\nexport { a, a }\n" > "$TMP/files/lib/bad.cul"
out=$(cd "$TMP/files" && "$CULEBRA" test --vm test_b.cul 2>&1)
[[ "$out" == *$'name \'a\'\n  at lib/bad.cul:2:13\n      2 | export { a, a }\n'* ]] ||
  { echo "FAIL import, read: $out"; fail=1; }
json=$(cd "$TMP/files" && "$CULEBRA" test --vm --reporter json test_b.cul 2>&1)
[[ "$json" == *'"file":"lib/bad.cul","line":2,"col":13'* ]] ||
  { echo "FAIL import (json): $json"; fail=1; }

# A doc block that does not parse is reported the same way.
printf '```culebra\nf(1 2)\n```\n' > "$TMP/files/d.md"
out=$(cd "$TMP/files" && "$CULEBRA" test --vm --doc d.md 2>&1)
[[ "$out" == *"/d.md#1 — SyntaxError: unexpected '2', "*$'\n    at d.md#1:1:5\n        1 | f(1 2)\n          |     ^\n'* ]] ||
  { echo "FAIL doc block: $out"; fail=1; }

exit $fail
