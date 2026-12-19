#!/usr/bin/env bash
# The call area's rule is live in a binary: one tiny program under --jit, with
# CULEBRA_JIT_CHECK_CALL_AREA set, must report both checks with functions
# checked, the lowered IR's and the optimized module's (include/jit/
# call_area_rule.h, docs/internals/memory.md §6.2). The gate exports the
# variable for every program it lowers (justfile `_run-tests`); this is what
# fails when the export or the checker is lost, which otherwise passes
# silently. A build without the JIT lowers nothing and passes.
#
# Usage: check_call_area_live.sh <culebra>
set -euo pipefail

BIN="${1:?usage: check_call_area_live.sh <culebra>}"
[[ "$("$BIN" --version)" == *jit* ]] || exit 0

TMP="$(mktemp -d "${TMPDIR:-/tmp}/culebra-call-area.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
printf 'fn f(a) { a + 1 }\nprintln(f(1))\n' > "$TMP/p.cul"
# Off the object cache: a hit skips the optimizer and the check after it.
env -u CULEBRA_JIT_CACHE CULEBRA_JIT_CHECK_CALL_AREA=1 \
  CULEBRA_JIT_TIME_PASSES=1 "$BIN" --jit "$TMP/p.cul" \
  > "$TMP/out" 2> "$TMP/err" || {
  echo "call-area-live FAIL: $BIN could not run a two-line program:" >&2
  sed 's/^/  /' "$TMP/err" >&2
  exit 1
}
for stage in "as lowered" "optimized"; do
  grep -Eq "^\[jit-time\] check +[0-9.]+ ms +[1-9][0-9]* functions, $stage\$" \
    "$TMP/err" || {
    echo "call-area-live FAIL: $BIN did not check the call area's rule" \
      "($stage); is CULEBRA_JIT_CHECK_CALL_AREA still read?" >&2
    exit 1
  }
done
