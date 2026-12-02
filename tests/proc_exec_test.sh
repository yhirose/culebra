#!/usr/bin/env bash
# Proc.exec: the process becomes the command, with the environment `env`
# lays on its own, so nothing after the call runs; what the program wrote
# before it is out first. A command that cannot start throws, and the program
# goes on as it was. A program restarts itself the way docs/stdlib.md says:
# Sys.script and the engine's flag on the executor and the JIT, the binary
# alone when `culebra build` made it. A .cul sweep cannot see a process
# replaced; this runs each engine, and with --aot a built binary too.
#
# Usage: tests/proc_exec_test.sh <culebra-binary> [--aot]
set -uo pipefail
CULEBRA="${1:?usage: proc_exec_test.sh <culebra-binary> [--aot]}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# The program the others become: what it was given and what it sees.
cat > "$TMP/target.cul" <<'EOF'
println("target: {Sys.argv} {Sys.env('EXEC_PROBE', 'unset')}")
EOF

# One program, its case named by its first argument, so AOT builds it once.
#   become:  becomes the command in the rest of its arguments, plus one word.
#   missing: a command that is not there throws; the program goes on.
#   restart: restarts itself once, with EXEC_RESTARTED set.
cat > "$TMP/exec.cul" <<'EOF'
let what = Sys.argv[0]
if what == "become" {
  # Without a newline: written out before the process is replaced.
  print("before ")
  Proc.exec(Sys.argv.slice(1, Sys.argv.size()) + ["word"],
            env: {EXEC_PROBE: "seen"})
  println("after exec")
} else if what == "missing" {
  let kind = try {
    Proc.exec(["culebra_no_such_cmd_xyzzy"], env: {EXEC_PROBE: "seen"})
    "returned"
  } catch e {
    e.kind
  }
  println("missing: {kind} {Sys.env('EXEC_PROBE', 'unset')}")
} else if Sys.env("EXEC_RESTARTED") == "" {
  let me = if Sys.script == nil {
    [Sys.executable]
  } else {
    [Sys.executable, Sys.env("EXEC_ENGINE"), Sys.script]
  }
  Proc.exec(me + Sys.argv, env: {EXEC_RESTARTED: "1"})
  println("after exec")
} else {
  println("restarted: {Sys.argv}")
}
EOF

lanes=(vm jit)
if [[ "${2:-}" == "--aot" ]]; then
  "$CULEBRA" build "$TMP/exec.cul" -o "$TMP/exec" > /dev/null || {
    echo "FAIL aot: culebra build"; exit 1; }
  lanes+=(aot)
fi

expect() {  # expect <label> <want> <command...>
  local out
  out=$("${@:3}" 2>&1)
  local rc=$?
  if (( rc != 0 )) || [[ "$out" != "$2" ]]; then
    echo "FAIL $1: exit $rc"
    printf '  got:  %s\n  want: %s\n' "$out" "$2"
    fail=1
  fi
}

for lane in "${lanes[@]}"; do
  case $lane in
    vm) run=("$CULEBRA" --vm "$TMP/exec.cul") ;;
    jit) run=("$CULEBRA" --jit "$TMP/exec.cul") ;;
    aot) run=("$TMP/exec") ;;
  esac
  expect "$lane become" \
    "before target: ['a b', 'word'] seen" \
    "${run[@]}" become "$CULEBRA" --vm "$TMP/target.cul" "a b"
  expect "$lane missing" "missing: ProcessError unset" "${run[@]}" missing
  expect "$lane restart" "restarted: ['restart', 'x']" \
    env EXEC_ENGINE="--$lane" "${run[@]}" restart x
done

[[ $fail == 0 ]] && echo "proc_exec_test OK"
exit $fail
