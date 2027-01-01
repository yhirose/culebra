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
# the bytes trigger; GC.stat then collects on request.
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

# What paces the collections: a loop of drops, after what stays alive.
churn() { # <program> <kept> <rounds> <dropped each round>
  printf 'let kept = %s\nmut n = 0\nfor i in 0..%s {\n  %s\n}\nassert_eq(kept.size() + n > 0, true)\n' \
    "$2" "$3" "$4" > "$TMP/$1.cul"
}
string="let s = 'x'.repeat(100); n += s.size()"
array="let a = [i]; n += a.size()"
churn strings '[0]' 200_000 "$string"
churn arrays '[0]' 200_000 "$array"
churn both '[0]' 200_000 "$string; $array"
churn few '[0]' 40 "n += 'x'.repeat(1000000).size()"
churn few_beside_big '(0..1_000_000).to_array()' 40 "n += 'x'.repeat(1000000).size()"

# Frames in cycles, and nothing else allocated.
cat > "$TMP/frames.cul" <<'EOF'
fn gen(a) { yield a }
fn run() {
  for i in 0..200_000 {
    let g = gen(i)
    g.me = g
  }
}
run()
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

count_trips() { # <lane> <program>: collections a threshold set off, in $trips
  CULEBRA_GC_TRACE=1 "$CULEBRA" "$1" "$TMP/$2.cul" >/dev/null 2>"$TMP/err" ||
    fail_with "$2.cul failed"
  trips=$(grep -cE 'trigger=(count|bytes)' "$TMP/err")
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
  # Strings are collected as often whatever else a refcount frees beside them.
  count_trips $lane strings
  strings=$trips
  count_trips $lane both
  apart=$((trips - strings))
  [ "$strings" -ge 4 ] && [ "${apart#-}" -le 1 ] ||
    fail_with "$strings collections for Strings, $trips with Arrays beside them"
  # Arrays alone set one off too: a cycle may hold what no trigger sees grow.
  count_trips $lane arrays
  [ "$trips" -ge 1 ] || fail_with "no collection while only Arrays are dropped"
  count_trips $lane frames
  [ "$trips" -ge 1 ] || fail_with "no collection while only generators are dropped"
  # A big Array alive makes each collection dear, so there are fewer.
  count_trips $lane few
  few=$trips
  count_trips $lane few_beside_big
  [ $((trips * 2)) -le "$few" ] ||
    fail_with "$few collections alone, $trips beside a big Array"
  # Off by default: nothing on stderr.
  "$CULEBRA" $lane "$TMP/garbage.cul" >/dev/null 2>"$TMP/err"
  [ -s "$TMP/err" ] && fail_with "stderr without CULEBRA_GC_TRACE"
done

[ $fail -eq 0 ] && echo "gc_trace_test: ok"
exit $fail
