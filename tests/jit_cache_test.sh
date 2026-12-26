#!/usr/bin/env bash
# CULEBRA_JIT_CACHE — a program's compiled object, reached by two keys. The
# source key (the module as lowered, and this binary) skips the IR
# pipeline and the backend; the object key (the optimized module's text and
# the backend's identity) skips the backend alone, and holds for another
# build. Whichever answers, the run has to be the one a cold start gives:
# stdout, stderr and exit status.
#
# This can't be a tests/*.cul sweep test: it runs the same file twice against
# one cache directory, under two binaries, and reads what each run skipped.
#
# Usage: jit_cache_test.sh <path-to-culebra>
set -u

CULEBRA="${1:?usage: jit_cache_test.sh <culebra>}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export CULEBRA_REQUIRE_EXPLICIT_ENGINE=1
# Whether a run checks the call area's rule is this test's to say, below: the
# gate exports CULEBRA_JIT_CHECK_CALL_AREA, and with it every run here would
# check, the unchecked baseline the salt is held against included.
unset CULEBRA_JIT_CHECK_CALL_AREA

cat > "$TMP/a.cul" <<'EOF'
let xs = [1, 2, 3].map(|x| x * 2)
println("a: {xs}")
EOF

cat > "$TMP/b.cul" <<'EOF'
let xs = [1, 2, 3].map(|x| x + 1)
println("b: {xs}")
EOF

# Throws from inside a compiled function, so the report reads the trace off
# the object's own frames.
cat > "$TMP/throws.cul" <<'EOF'
println("before")
let f = fn (n) {
  throw {kind: 'ValueError', message: "bad {n}"} if n > 1
  n
}
f(1)
f(2)
println("after")
EOF

fail=0
bad() { echo "FAIL: $1" >&2; fail=1; }

# capture <name> <cmd...>: stdout, stderr and status into $TMP/<name>.*
capture() {
  local name="$1"; shift
  "$@" > "$TMP/$name.out" 2> "$TMP/$name.err"
  echo "$?" > "$TMP/$name.rc"
}
run() {  # run <name> <cache> <args...>
  local name="$1" cache="$2"; shift 2
  capture "$name" env CULEBRA_JIT_CACHE="$cache" "$CULEBRA" "$@"
}
same() {  # same <name1> <name2>: the two runs agree on all three
  cmp -s "$TMP/$1.out" "$TMP/$2.out" && cmp -s "$TMP/$1.err" "$TMP/$2.err" \
    && cmp -s "$TMP/$1.rc" "$TMP/$2.rc"
}
entries() { find "$1" -name '*.o' | wc -l | tr -d ' '; }

# --- a cold run stores one object; a warm run is the same run ---------------
run cold "$TMP/c" --jit "$TMP/a.cul"
[ "$(cat "$TMP/cold.out")" = "a: [2, 4, 6]" ] || bad "cold run printed: $(cat "$TMP/cold.out")"
[ "$(entries "$TMP/c")" = 1 ] || bad "a cold run left $(entries "$TMP/c") objects, want 1"
run warm "$TMP/c" --jit "$TMP/a.cul"
same cold warm || bad "a warm run differs from the cold one"
[ "$(entries "$TMP/c")" = 1 ] || bad "a warm run stored a second object"

# --- a hit runs neither the IR pipeline nor the backend ---------------------
CULEBRA_JIT_TIME_PASSES=1 run cold_t "$TMP/t" --jit "$TMP/a.cul"
CULEBRA_JIT_TIME_PASSES=1 run warm_t "$TMP/t" --jit "$TMP/a.cul"
grep -q '^\[jit-time\] optimize' "$TMP/cold_t.err" || bad "a cold run reported no optimize phase"
grep -q '^\[jit-time\] cached' "$TMP/warm_t.err" || bad "a warm run did not report the hit"
grep -q '^\[jit-time\] optimize' "$TMP/warm_t.err" && bad "a warm run ran the IR pipeline"
grep -q 'Pass execution timing report' "$TMP/warm_t.err" && bad "a warm run ran LLVM passes"

# --- the call area's check is part of the source key ------------------------
# A source-key hit skips the optimizer and the check after it, so a run with
# CULEBRA_JIT_CHECK_CALL_AREA set takes that shortcut only on what a checked
# run compiled (the object key, which the optimized module answers, may still
# hit). An assert build checks every run (the warm run above printed a check
# line), so there it is one key either way.
if ! grep -q '^\[jit-time\] check' "$TMP/warm_t.err"; then
  CULEBRA_JIT_CHECK_CALL_AREA=1 CULEBRA_JIT_TIME_PASSES=1 \
    run checked "$TMP/t" --jit "$TMP/a.cul"
  grep -q '^\[jit-time\] optimize' "$TMP/checked.err" \
    || bad "a checked run skipped the optimizer on an unchecked run's word"
  grep -q '^\[jit-time\] check .* optimized$' "$TMP/checked.err" \
    || bad "a checked run did not check the optimized module"
  cmp -s "$TMP/checked.out" "$TMP/cold_t.out" \
    || bad "a checked run printed something else"
fi

# --- the object is what runs: b's key holding a's object prints what a does --
run fill_a "$TMP/s" --jit "$TMP/a.cul"
a_obj="$(find "$TMP/s" -name '*.o')"
run fill_b "$TMP/s" --jit "$TMP/b.cul"
[ "$(cat "$TMP/fill_b.out")" = "b: [2, 3, 4]" ] || bad "b printed: $(cat "$TMP/fill_b.out")"
[ "$(entries "$TMP/s")" = 2 ] || bad "two programs left $(entries "$TMP/s") objects, want 2"
for o in "$TMP/s"/*.o; do
  [ "$o" = "$a_obj" ] || cp "$a_obj" "$o"
done
run swapped "$TMP/s" --jit "$TMP/b.cul"
[ "$(cat "$TMP/swapped.out")" = "a: [2, 4, 6]" ] || bad "a hit did not run the cached object: $(cat "$TMP/swapped.out")"

# --- another build: the same module to the same backend ---------------------
# The driver under a second path is another binary to the source key, and the
# same LLVM, CPU and settings to the object key: it optimizes, then links what
# the first one compiled.
OTHER="$TMP/culebra-other"
cp "$CULEBRA" "$OTHER"
CULEBRA_JIT_TIME_PASSES=1 run first_t "$TMP/o" --jit "$TMP/a.cul"
other() {  # other <name> <cache> <args...>: `run` under the second binary
  local name="$1" cache="$2"; shift 2
  capture "$name" env CULEBRA_JIT_CACHE="$cache" "$OTHER" "$@"
}
CULEBRA_JIT_TIME_PASSES=1 other other_t "$TMP/o" --jit "$TMP/a.cul"
grep -q '^\[jit-time\] optimize' "$TMP/other_t.err" || bad "another binary skipped the IR pipeline on the first binary's word"
grep -q '^\[jit-time\] cached' "$TMP/other_t.err" || bad "another binary compiled a module the cache held"
[ "$(entries "$TMP/o")" = 1 ] || bad "two binaries stored $(entries "$TMP/o") objects for one module, want 1"
cmp -s "$TMP/first_t.out" "$TMP/other_t.out" || bad "another binary's run printed something else"
CULEBRA_JIT_TIME_PASSES=1 other other_again "$TMP/o" --jit "$TMP/a.cul"
grep -q '^\[jit-time\] optimize' "$TMP/other_again.err" && bad "a binary ran the IR pipeline on its own second run"
other other_throw "$TMP/x2" --jit "$TMP/throws.cul"
run first_throw "$TMP/x2" --jit "$TMP/throws.cul"
same other_throw first_throw || bad "an uncaught throw reports differently off another build's object"

# --- an uncaught throw reports the same on a hit ----------------------------
run throw_cold "$TMP/x" --jit "$TMP/throws.cul"
run throw_warm "$TMP/x" --jit "$TMP/throws.cul"
[ "$(cat "$TMP/throw_cold.rc")" != 0 ] || bad "the throwing program exited 0"
[ "$(cat "$TMP/throw_cold.out")" = before ] \
  || bad "the throwing program did not run up to its throw: $(cat "$TMP/throw_cold.out")"
grep -q "^uncaught: {kind: 'ValueError'" "$TMP/throw_cold.err" \
  || bad "the cold throw reported no ValueError: $(cat "$TMP/throw_cold.err")"
grep -q 'in <lambda>$' "$TMP/throw_cold.err" \
  || bad "the cold throw's trace named no compiled frame: $(cat "$TMP/throw_cold.err")"
same throw_cold throw_warm || bad "an uncaught throw reports differently on a hit"
run throw_vm "" --vm "$TMP/throws.cul"
same throw_vm throw_warm || bad "a hit's uncaught throw differs from the executor's"

# --- the path a trace prints is part of the key -------------------------------
# A trace names the file relative to the working directory, and the lowered
# module holds that name: a run from another directory is another program.
printf 'fn f(n) {\n  [][n]\n}\nf(1)\n' > "$TMP/trace.cul"
mkdir -p "$TMP/sub"
( cd "$TMP" && CULEBRA_JIT_CACHE="$TMP/p" "$CULEBRA" --jit trace.cul ) \
  > /dev/null 2> "$TMP/path_here.err"
( cd "$TMP/sub" && CULEBRA_JIT_CACHE="$TMP/p" "$CULEBRA" --jit ../trace.cul ) \
  > /dev/null 2> "$TMP/path_sub.err"
grep -q '^  at trace.cul:2:3 in f$' "$TMP/path_here.err" \
  || bad "the trace named no trace.cul: $(cat "$TMP/path_here.err")"
grep -q "^  at $(cd "$TMP" && pwd -P)/trace.cul:2:3 in f\$" "$TMP/path_sub.err" \
  || bad "a run from another directory printed the first run's path: $(cat "$TMP/path_sub.err")"

# --- the options are part of the key ----------------------------------------
run o0 "$TMP/c" --jit -O0 "$TMP/a.cul"
run fast "$TMP/c" --jit-faststart "$TMP/a.cul"
[ "$(entries "$TMP/c")" = 3 ] || bad "-O0 and --jit-faststart share an entry: $(entries "$TMP/c") objects, want 3"
cmp -s "$TMP/o0.out" "$TMP/cold.out" && cmp -s "$TMP/fast.out" "$TMP/cold.out" \
  || bad "-O0 or --jit-faststart printed something else"

# --- --emit-llvm prints the pipeline's output, cache or no cache ------------
run emit "$TMP/c" --jit --emit-llvm "$TMP/a.cul"
grep -q '^define ' "$TMP/emit.out" || bad "--emit-llvm printed no IR against a warm cache"

# --- --debug is another program: `debugger` breaks in it alone --------------
printf 'println("a")\ndebugger\n' > "$TMP/dbg.cul"
run plain "$TMP/d" --jit "$TMP/dbg.cul"
run debug "$TMP/d" --jit --debug "$TMP/dbg.cul" < /dev/null
grep -q 'Break in' "$TMP/debug.out" "$TMP/debug.err" \
  || bad "--debug ran the code compiled without it"

# --- with no CULEBRA_JIT_CACHE, the user's cache directory ------------------
U="$TMP/user"
mkdir -p "$U"
by_default() {  # by_default <XDG_CACHE_HOME>: a.cul as a plain shell runs it
  capture default env -u CULEBRA_JIT_CACHE \
    HOME="$U" LOCALAPPDATA="$U" XDG_CACHE_HOME="$1" "$CULEBRA" --jit "$TMP/a.cul"
  cmp -s "$TMP/cold.out" "$TMP/default.out" || bad "a run with the default cache differs from the cold one"
}
by_default not/absolute
kept="$(find "$U" -type d -name jit)"
[ "$(entries "$U")" = 1 ] && [ "${kept%/culebra/jit}" != "$kept" ] \
  || bad "the default cache is not culebra/jit under the user's: $kept"
[ -e not ] && bad "a relative XDG_CACHE_HOME was used"
CULEBRA_JIT_TIME_PASSES=1 by_default not/absolute
grep -q '^\[jit-time\] cached' "$TMP/default.err" \
  || bad "a second run with the default cache compiled again"
if [ "$(uname -s)" = Linux ]; then
  by_default "$TMP/xdg"
  [ "$(entries "$TMP/xdg/culebra/jit")" = 1 ] || bad "XDG_CACHE_HOME was not used"
  chmod 777 "$kept"
  by_default ""
  [ "$(stat -c %a "$kept")" = 700 ] || bad "the default cache stayed open to other writers"
fi
# Where it cannot be made, the program runs all the same.
: > "$TMP/file"
U="$TMP/file" by_default "$TMP/file"
run off off --jit "$TMP/a.cul"
[ -e off ] && bad "CULEBRA_JIT_CACHE=off named a directory"

# --- the cache is bounded, and walked at most once in a while ---------------
# A miss trims the directory: an entry unread for days goes, and the
# rest stays under CULEBRA_JIT_CACHE_MAX_MB, the
# longest unread first. The walk is stamped (`trimmed`), and a miss within
# minutes of the stamp does not walk.
G="$TMP/g"
mkdir -p "$G"
miss() {  # miss <n> [env...]: a program no earlier run compiled
  printf 'println(%d)\n' "$1" > "$TMP/m$1.cul"
  run "m$1" "$G" --jit "$TMP/m$1.cul"
  [ "$(cat "$TMP/m$1.out")" = "$1" ] || bad "miss $1 printed: $(cat "$TMP/m$1.out")"
}
mb() { head -c $(($1 * 1048576)) /dev/zero; }
long_ago=200001010000
stale() { for f; do : > "$G/$f"; touch -t "$long_ago" "$G/$f"; done; }  # unread for years
stale 'culebra#unread.ref' 'culebra#unread.o'
: > "$G/culebra#recent.ref"
miss 1
[ -e "$G/culebra#unread.ref" ] || [ -e "$G/culebra#unread.o" ] \
  && bad "an entry unread for years outlived a trim under the cap"
[ -e "$G/culebra#recent.ref" ] || bad "a trim took an entry read today"
[ -e "$G/trimmed" ] || bad "a trim left no stamp"

mb 2 > "$G/culebra#big.o"
stale 'culebra#unread.ref'
CULEBRA_JIT_CACHE_MAX_MB=1 miss 2
[ -e "$G/culebra#big.o" ] && [ -e "$G/culebra#unread.ref" ] \
  || bad "a miss just after a trim walked the directory again"

touch -t "$long_ago" "$G/trimmed"
CULEBRA_JIT_CACHE_MAX_MB=1 miss 3
[ -e "$G/culebra#big.o" ] && bad "a trim left the cache over its cap"
[ -e "$G/culebra#unread.ref" ] && bad "a trim kept an entry unread for years"
[ "$(entries "$G")" -ge 1 ] || bad "a trim over the cap took the object just stored"

stale 'culebra#unread.ref'
touch -t 209901010000 "$G/trimmed"
miss 4
[ -e "$G/culebra#unread.ref" ] && bad "a stamp from the future put the trim off"

[ "$fail" = 0 ] && echo "jit_cache_test OK"
exit "$fail"
