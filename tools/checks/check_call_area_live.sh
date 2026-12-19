#!/usr/bin/env bash
# The call area's rule is live where this runs: the caller has
# CULEBRA_JIT_CHECK_CALL_AREA set, and the binary acts on it. One tiny program
# under --jit, in the caller's environment, must report both checks with
# functions checked, the lowered IR's and the optimized module's (include/jit/
# call_area_rule.h, docs/internals/memory.md §6.2). The gate's recipes export
# the variable for every program they lower (justfile `_run-tests`,
# `_doctest`), and CI's Windows jobs set it for the job. This does not set it
# itself, so it fails when that export is lost as well as when the binary lost
# the checker, either of which otherwise passes silently; a caller that asks
# only whether the binary checks (check_alloca_discipline.sh) sets it on its
# call. On success it prints the two counts, the sign in a log that the check
# ran. A build without the JIT lowers nothing and passes.
#
# Usage: check_call_area_live.sh <culebra>
set -euo pipefail

BIN="${1:?usage: check_call_area_live.sh <culebra>}"
[[ "$("$BIN" --version)" == *jit* ]] || exit 0

if [[ -z "${CULEBRA_JIT_CHECK_CALL_AREA:-}" ]]; then
  echo "call-area-live FAIL: CULEBRA_JIT_CHECK_CALL_AREA is not set here, so" \
    "the programs run after this go unchecked; the caller's export is gone." >&2
  exit 1
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/culebra-call-area.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
printf 'fn f(a) { a + 1 }\nprintln(f(1))\n' > "$TMP/p.cul"
# Off the object cache: a hit skips the optimizer and the check after it.
env -u CULEBRA_JIT_CACHE CULEBRA_JIT_TIME_PASSES=1 "$BIN" --jit "$TMP/p.cul" \
  > "$TMP/out" 2> "$TMP/err" || {
  echo "call-area-live FAIL: $BIN could not run a two-line program:" >&2
  sed 's/^/  /' "$TMP/err" >&2
  exit 1
}
counts=()
for stage in "as lowered" "optimized"; do
  line="$(grep -E "^\[jit-time\] check +[0-9.]+ ms +[1-9][0-9]* functions, $stage\$" \
    "$TMP/err" || true)"
  if [[ -z "$line" ]]; then
    echo "call-area-live FAIL: $BIN did not check the call area's rule" \
      "($stage) with CULEBRA_JIT_CHECK_CALL_AREA set; is it still read?" >&2
    exit 1
  fi
  counts+=("$(sed -E 's/.* ([0-9]+) functions, .*/\1/' <<< "$line") $stage")
done
echo "call-area-live OK: $BIN checked ${counts[0]}, ${counts[1]}"
