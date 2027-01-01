#!/usr/bin/env bash
# An exception that is not culebra's, reaching a root (include/base/root_guard.h):
# the defers it unwinds through run, innermost first, then one line on stderr
# names it and the process aborts, on every engine and from every root — main,
# an isolate's thread, a Parallel worker. `__eff_abort` raises one (an effect's
# abort signal with no `handle` to end, a C++ type of its own), from paths the compiled lanes build
# differently: nested trys in one frame, a try whose own defer raises it, a
# library frame, a generator. A .cul sweep cannot see how a process ends.
# Usage: uncaught_foreign_test.sh <path-to-culebra> [--aot]
#   --aot also builds the program with `culebra build` and runs the binary,
#   which needs the runtime archive a full build produces (justfile's AOT lane).
set -u
CULEBRA="${1:?usage: uncaught_foreign_test.sh <culebra-binary> [--aot]}"
WITH_AOT="${2:-}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# One program, its case named by its first argument, so AOT builds it once.
cat > "$TMP/foreign.cul" <<'EOF'
fn g() {
  defer { IO.eprintln("defer g") }
  __eff_abort(1)
}
fn top() {
  defer { IO.eprintln("defer top") }
  g()
}
fn nested() {
  defer { IO.eprintln("defer nested") }
  try {
    defer { IO.eprintln("defer outer try") }
    try {
      defer { IO.eprintln("defer inner try") }
      __eff_abort(1)
    } catch e {
      IO.eprintln("caught inner")
    }
  } catch e {
    IO.eprintln("caught outer")
  }
}
fn own_defer() {
  defer { IO.eprintln("defer own_defer") }
  try {
    defer { __eff_abort(1) }
    throw "replaced"
  } catch e {
    IO.eprintln("caught {e}")
  }
}
fn library() {
  defer { IO.eprintln("defer library") }
  let q = PriorityQueue.new(key: fn (x) { __eff_abort(x) })
  q.push(1)
  q.push(2)
}
fn gen() {
  defer { IO.eprintln("defer gen") }
  yield 1
  __eff_abort(1)
}
fn generator() {
  defer { IO.eprintln("defer generator") }
  for x in gen() {
    IO.eprintln("got {x}")
  }
}
fn isolate() {
  defer { IO.eprintln("defer isolate") }
  Isolate.spawn(fn () {
    defer { IO.eprintln("defer child") }
    __eff_abort(1)
  }).join()
}
fn parallel() {
  defer { IO.eprintln("defer parallel") }
  Parallel.map([1], fn (x) {
    defer { IO.eprintln("defer worker") }
    __eff_abort(x)
  })
}
defer { IO.eprintln("defer main") }
let cases = {top, nested, own_defer, library, generator, isolate, parallel}
cases[Sys.argv[0]]()
IO.eprintln("after")
EOF

LINE="uncaught foreign exception: CulebraEffAbort"
# <case>|<stderr, a line per field>, then LINE. An abort on another thread
# (isolate, parallel) ends the process before the main thread's defers.
CASES=(
  "top|defer g|defer top|defer main"
  "nested|defer inner try|defer outer try|defer nested|defer main"
  "own_defer|defer own_defer|defer main"
  "library|defer library|defer main"
  "generator|got 1|defer gen|defer generator|defer main"
  "isolate|defer child"
  "parallel|defer worker"
)

# Runs <command...> under a timeout with its stderr alone in <file>, and
# prints its exit status (called in $(...), where bash does not report the
# abort as a job). Only the program's own lines are compared: GNU timeout
# reports a child that dumped core on its own stderr ("timeout: the monitored
# command dumped core", printed whenever WCOREDUMP holds in coreutils 8.32 to
# 9.7, src/timeout.c), and a Linux core_pattern that pipes to a collector
# (apport, systemd-coredump) dumps whatever RLIMIT_CORE says. Cores are off
# besides, so a file core_pattern leaves none in the working directory.
run_case() { # <file> <command...>
  timeout 60 bash -c 'ulimit -c 0; exec "$@" 2> "$0" > /dev/null' "$@"
  echo $?
}

check() { # <label> <command...>
  local spec name want got rc
  for spec in "${CASES[@]}"; do
    name=${spec%%|*}
    want="$(tr '|' '\n' <<< "${spec#*|}")"$'\n'"$LINE"
    rc=$(run_case "$TMP/err" "${@:2}" "$name")
    got=$(cat "$TMP/err")
    if (( rc != 134 )) || [[ "$got" != "$want" ]]; then
      echo "FAIL $1 $name: exit $rc (want 134), stderr:"
      sed 's/^/  | /' <<< "$got"
      echo "  want:"
      sed 's/^/  | /' <<< "$want"
      fail=1
    fi
  done
}

check vm "$CULEBRA" --vm "$TMP/foreign.cul"
# One module for every case: the first compiles it, the rest link that object
# from the cache (tests/jit_cache_test.sh keeps a hit the same as a compile).
check jit env CULEBRA_JIT_CACHE="$TMP/jit-cache" CULEBRA_JIT_CACHE_MAX_MB=4096 \
  "$CULEBRA" --jit "$TMP/foreign.cul"
if [[ "$WITH_AOT" == "--aot" ]]; then
  if "$CULEBRA" build "$TMP/foreign.cul" -o "$TMP/foreign" > "$TMP/build.err" 2>&1; then
    check aot "$TMP/foreign"
  else
    echo "FAIL aot: build failed"; cat "$TMP/build.err"; fail=1
  fi
fi

if [[ $fail -eq 0 ]]; then echo "uncaught_foreign_test OK"; exit 0; fi
echo "uncaught_foreign_test FAILED"; exit 1
