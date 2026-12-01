#!/usr/bin/env bash
# CULEBRA_GC_TRACE=1's line per collection on stderr (include/rt/gc.h): a
# .cul sweep cannot see what the collector writes there.
# Usage: gc_trace_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: gc_trace_test.sh <culebra-binary>}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# Strings are the collector's alone to free, so 40 MB of them dropped trips
# the bytes trigger (16 MB at the least); GC.stat then collects on request.
cat > "$TMP/garbage.cul" <<'EOF'
for i in range(0, 40) {
  let s = "x".repeat(1024 * 1024)
}
GC.stat()
EOF

# A cycle whose drop asks for a collection while the one that found it runs:
# that one still prints its line.
cat > "$TMP/reentrant.cul" <<'EOF'
let ev = []
mut a = nil
mut b = nil
fn build_pair() {
  a = {__drop__: fn () { ev.push(GC.stat().live_objects) }}
  b = {__drop__: fn () { ev.push(1) }}
  a.other = b
  b.other = a
  nil
}
build_pair()
a = nil
b = nil
GC.stat()
assert_eq(ev.size(), 2)
EOF

# The line's shape, fields in their order (the docs quote it).
LINE='^\[gc-trace\] heap=[0-9]+ n=[0-9]+ t=[0-9.]+s trigger=(count|bytes|explicit) roots=(conservative|refcounts|precise) pause=[0-9.]+ms mark=[0-9.]+ms objects=[0-9]+->[0-9]+ bytes=[0-9]+->[0-9]+$'

fail_with() { # <what>, reported for $label with the stderr it read
  echo "FAIL $label: $1"
  sed 's/^/  | /' "$TMP/err"
  fail=1
}

check() { # <condition-description> <grep-args...>
  local what=$1
  shift
  grep -Eq "$@" "$TMP/err" || fail_with "$what"
}

for lane in --vm --jit; do
  label="gc_trace $lane"
  CULEBRA_GC_TRACE=1 "$CULEBRA" $lane "$TMP/garbage.cul" >/dev/null 2>"$TMP/err"
  check "a line of the documented shape" "$LINE"
  check "a collection set off by the bytes trigger" 'trigger=bytes roots=conservative'
  check "GC.stat's collection, explicit and refcount-seeded" 'trigger=explicit roots=refcounts'
  if grep -Ev "$LINE" "$TMP/err" | grep -q .; then
    fail_with "a line on stderr that is not a trace line"
  fi
  CULEBRA_GC_TRACE=1 "$CULEBRA" $lane "$TMP/reentrant.cul" >/dev/null 2>"$TMP/err" ||
    fail_with "the reentrant program failed"
  check "a collection whose drop collects prints its line" 'trigger=explicit roots=refcounts'
  # Off by default: nothing on stderr.
  "$CULEBRA" $lane "$TMP/garbage.cul" >/dev/null 2>"$TMP/err"
  [ -s "$TMP/err" ] && fail_with "stderr without CULEBRA_GC_TRACE"
done

[ $fail -eq 0 ] && echo "gc_trace_test: ok"
exit $fail
