#!/usr/bin/env bash
# Sys.on_uncaught: the function is called once, as the program ends on an
# error nothing caught, with the text the program then prints on stderr. The
# report and the exit status stay as they are without it, unless the function
# itself calls Sys.exit, on every engine. A .cul sweep cannot see how a
# process ends.
# Usage: on_uncaught_test.sh <path-to-culebra> [--aot]
#   --aot also builds the program with `culebra build` and runs the binary,
#   which needs the runtime archive a full build produces (justfile's AOT lane).
set -u
CULEBRA="${1:?usage: on_uncaught_test.sh <culebra-binary> [--aot]}"
WITH_AOT="${2:-}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# Told before this module's own body runs, so an error there is told too.
cat > "$TMP/tell.cul" <<'EOS'
let prefix = "told"
if Sys.argv[0] != "unset" {
  Sys.on_uncaught(fn (report) { println("never: replaced") })
  Sys.on_uncaught(fn (report) {
    println("{prefix}: {report.lines()[0]}")
    if Sys.argv[0] == "raises" { nil.no_such() }
    if Sys.argv[0] == "exits" { Sys.exit(7) }
  })
}
export {prefix}
EOS
cat > "$TMP/late.cul" <<'EOS'
if Sys.argv[0] == "import" { throw "no data" }
let ready = true
export {ready}
EOS
cat > "$TMP/main.cul" <<'EOS'
import tell from './tell.cul'
import late from './late.cul'
defer { println("defer") }
# what a collection meanwhile would free, were the function not held
if Sys.argv[0] == "throw" {
  let junk = range(200_000).map(|i| "{i}").collect()
  GC.stat()
}
fn deep(n) { deep(n + 1) + 1 }
match Sys.argv[0] {
  "fine" => println("done"),
  "exit" => Sys.exit(3),
  "caught" => { try { throw "x" } catch e { println("caught {e}") } },
  "runtime" => { [1][5] },
  "deep" => deep(0),
  "isolate" => {
    let h = Isolate.spawn(fn () {
      Sys.on_uncaught(fn (r) { println("never: an isolate's") })
      throw "from a worker"
    })
    h.join()
  },
  "interrupt" => {
    println("waiting")
    while true { Time.sleep(0.01) }
  },
  _ => { throw "boom" },
}
EOS

# <label> <case> <exit status> <stdout> <first line of stderr> <command...>
# @REPORT@ in <stdout> is the report this same run printed on stderr: its
# first line, past the function's own failure and that one's trace.
expect() {
  local out rc err report want
  out=$("${@:6}" "$2" 2> "$TMP/err")
  rc=$?
  err=$(head -1 "$TMP/err")
  report=$(grep -v -e "^in Sys.on_uncaught's function: " -e '^  ' "$TMP/err" |
    head -1)
  want=${4//@REPORT@/"$report"}
  if (( rc != $3 )) || [[ "$out" != "$want" || "$err" != $5 ]]; then
    echo "FAIL $1 $2: exit $rc"
    printf '  stdout: %s\n  want:   %s\n  stderr: %s\n  want:   %s\n' \
      "$out" "$want" "$err" "$5"
    fail=1
  fi
}

check() { # <label> <command...>
  local l=$1 nl=$'\n'
  shift
  expect "$l" fine 0 "done${nl}defer" "" "$@"
  expect "$l" exit 3 "" "" "$@"
  expect "$l" caught 0 "caught x${nl}defer" "" "$@"
  expect "$l" unset 1 "defer" "uncaught: boom at*" "$@"
  expect "$l" throw 1 "defer${nl}told: @REPORT@" "uncaught: boom at*" "$@"
  local boom
  boom=$(head -1 "$TMP/err")
  expect "$l" runtime 1 "defer${nl}told: @REPORT@" "IndexError: *" "$@"
  expect "$l" deep 1 "defer${nl}told: @REPORT@" "RecursionError: *" "$@"
  # Before the entry's own defer is there to run.
  expect "$l" import 1 "told: @REPORT@" "uncaught: no data at*" "$@"
  expect "$l" isolate 1 "defer${nl}told: @REPORT@" "uncaught: from a worker*" "$@"
  expect "$l" raises 1 "defer${nl}told: @REPORT@" "in Sys.on_uncaught's function: *" "$@"
  # It ends the program there, with nothing printed.
  expect "$l" exits 7 "defer${nl}told: $boom" "" "$@"

  # Ctrl+C is told as the program reports it.
  "$@" interrupt > "$TMP/out" 2> "$TMP/err" &
  local pid=$!
  for _ in $(seq 200); do
    grep -q waiting "$TMP/out" && break
    sleep 0.05
  done
  kill -INT "$pid"
  wait "$pid"
  local rc=$?
  if (( rc != 130 )) ||
     [[ "$(cat "$TMP/out")" != "waiting${nl}defer${nl}told: interrupted" ]]; then
    echo "FAIL $l interrupt: exit $rc, [$(cat "$TMP/out")]"
    fail=1
  fi
}
# A child of a script starts with SIGINT ignored when it is in the background.
set -m
check vm "$CULEBRA" --vm "$TMP/main.cul"
check jit "$CULEBRA" --jit "$TMP/main.cul"
if [[ "$WITH_AOT" == "--aot" ]]; then
  if "$CULEBRA" build "$TMP/main.cul" -o "$TMP/main" > "$TMP/build.err" 2>&1; then
    check aot "$TMP/main"
  else
    echo "FAIL aot: build failed"; cat "$TMP/build.err"; fail=1
  fi
fi

if [[ $fail -eq 0 ]]; then echo "on_uncaught_test OK"; exit 0; fi
echo "on_uncaught_test FAILED"; exit 1
