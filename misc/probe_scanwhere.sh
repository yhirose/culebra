#!/usr/bin/env bash
# PROBE (throwaway): where the stack scan finds the Strings no other seed
# reaches, in tests/test_object_dictionary_mode.cul under gc-stress refs mode.
set -u
B=./build-asan/culebra
f=tests/test_object_dictionary_mode.cul
export CULEBRA_GC_STRESS=1
git log --oneline -1
echo "ASAN_OPTIONS=${ASAN_OPTIONS:-}"
file "$B" | cut -c1-200
fail=0
run() {
  local label="$1"; shift
  if "$@" "$B" "${args[@]}" "$f" > /tmp/probe.out 2> /tmp/probe.err; then
    echo "probe $label: ok"
  else
    echo "probe $label: FAIL"; grep -av '^\[scan-where\]' /tmp/probe.err | head -4; fail=1
  fi
}
args=(--jit); run "refs-jit no cache" env CULEBRA_JIT_CACHE=off CULEBRA_GC_REFS=1
args=(--vm); run "refs-vm" env CULEBRA_GC_REFS=1
for lane in jit vm; do
  CULEBRA_JIT_CACHE=off CULEBRA_GC_REFS=1 CULEBRA_GC_SCAN_WHERE=1 "$B" --$lane "$f" \
    > /tmp/w-$lane.out 2> /tmp/w-$lane.err
  echo "== where $lane exit $?"
  grep -av '^\[scan-where\]' /tmp/w-$lane.err | grep -a -B2 -A3 'Error' | head -8
  grep -a 'strings_on_stack' /tmp/w-$lane.err
done
for lane in jit vm; do
  echo "== detail $lane"
  python3 misc/probe_symbolize.py "$B" /tmp/w-$lane.err 5 9
done
# The default of ASan's fake stack in this toolchain, and what the scan does
# with it on: a root kept only in a fake frame is out of the scan's reach.
env ASAN_OPTIONS=help=1 "$B" --version 2>&1 | grep -a -A1 'detect_stack_use_after_return' | head -4
uar="${ASAN_OPTIONS/detect_stack_use_after_return=0/detect_stack_use_after_return=1}"
for t in tests/test_object_dictionary_mode.cul tests/test_string_view_gc.cul tests/test_string_concat.cul tests/test_string_prims.cul; do
  for lane in vm jit; do
    ASAN_OPTIONS="$uar" CULEBRA_JIT_CACHE=off "$B" --$lane "$t" > /tmp/uar.out 2> /tmp/uar.err
    rc=$?
    echo "== uar $lane $t exit $rc: $(grep -a -m1 -oE 'AddressSanitizer: [a-z-]+|[A-Za-z]+Error.{0,80}' /tmp/uar.err)"
    grep -a -m1 -A12 'AddressSanitizer: heap-use-after-free' /tmp/uar.err | grep -aE '^ *#[0-9]' | head -6
  done
done
exit $fail
