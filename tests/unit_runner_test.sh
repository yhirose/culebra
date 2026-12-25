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

exit $fail
