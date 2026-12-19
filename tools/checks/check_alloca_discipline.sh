#!/usr/bin/env bash
# Entry-block alloca gate (the bytecode VM's LLVM lowering = `--jit`).
#
# LLVM only folds an `alloca` into the frame layout when it is a constant size
# AND sits in the function's entry block (AllocaInst::isStaticAlloca). One left
# in an ordinary block is lowered as a dynamic stack bump that is not undone
# until the function returns — so a loop body containing it grows the stack
# every pass and eventually SIGSEGVs, with no leak gate and no test able to see
# it short of running millions of rounds.
#
# The lowering therefore builds its scratch slots through an entry-block
# builder (`entryB` in jit.h, `eb` in vm.h). Two real crashes came from sites
# that missed it: the class meta's method slab (`class` declared in a loop) and
# the compound / `??=` index read-back slots (`a[i] += 1` in a loop).
#
# Checked over emitted IR rather than the source, so it holds for whichever
# emitter produced the alloca.
#
# The same emission also checks the call area's rule (call_area::breaches in
# include/jit/call_area_rule.h, docs/internals/memory.md §6.2): no scratch slot but the frame's call area and
# result slot is handed to a call, and each call's window is cleared, by
# volatile stores, on its normal edge and at its landing pad, so a value the
# frame dropped is not kept by the memory it crossed. The lowering states the
# rule and checks it with asserts on; CULEBRA_JIT_CHECK_CALL_AREA turns the
# check on in this release binary, and a breach stops the emission.
set -euo pipefail
cd "$(dirname "$0")/../.."

BIN="${1:-build-dev/culebra}"
if [[ ! -x "$BIN" ]]; then
  echo "alloca-discipline FAIL: culebra binary not found at $BIN" >&2
  exit 2
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/culebra-alloca.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

# Probe: the shapes whose emitters allocate scratch slots, each inside a loop
# body so a stray alloca lands outside the entry block; and in `calls`, every
# emitter that hands Values through the call area (keyword and `**` calls, a
# Math helper, a class's methods, a reboxed @value and one stored into a
# field, a multimethod, the gate of a lone annotated function, a closure, a
# function's own name read as a value, an imported module's member, the
# helpers that answer through out pointers, a `for` over an iterator). A
# helper that marks each of those kinds is listed below the probe, and the
# run fails when the emitted IR no longer calls one, so the probe cannot
# drift away from what it is meant to reach.
cat > "$TMP/mod.cul" <<'CUL'
fn twice(x) { x * 2 }
CUL
cat > "$TMP/probe.cul" <<'CUL'
import mod from './mod.cul'
fn helper(x) {
  x + 1
}
fn ann(a: Long) { a + 1 }
@value
class V2 {
  new(@x: Float, @y: Float) {}
  __add__(o) { V2(@x + o.x, @y + o.y) }
  __mul__(k) { V2(@x * k, @y * k) }
}
class Body {
  vel: V2 = V2(0.0, 0.0)
  step(k: Float) {
    let g = V2(1.0, 2.0)
    @vel = @vel + g * k
  }
  named() {
    let me = fn
    if me == nil { 0 } else { 1 }
  }
}
@value
class Pt {
  x: Long
  new(@x) {}
}
class Up {
  new(@n) {}
  has_next() { @n < 3 }
  next() {
    @n += 1
    @n
  }
  iter() { self }
}
fn kw(a, *, by = 1) { a + by }
fn usept(p) { p.x }
fn typed(a: Long) { a }
fn typed(a: String) { a.size() }
fn calls(n) {
  mut acc = 0
  mut i = 0
  while i < n {
    let opts = {by: 2}
    acc += kw(i, by: 3) + kw(i, **opts) + Math.max(i, 1)
    let p = Pt(i)
    acc += usept(p) + typed(i) + typed("ab")
    let add = |x| x + acc
    acc += add(1)
    mut xs = [3, 1, 2]
    acc += xs.pop() + xs.find(|x| x > 0) + xs.reduce(0, |s, x| s + x)
    acc += xs.iter().first() + xs.remove_at(0)
    for k in Up(0) {
      acc += k
    }
    acc += match {k: 1} {
      {k: v} => v,
      _ => 0
    }
    let show = inspect
    acc += ann(i) + mod.twice(i)
    let body = Body()
    body.step(0.5)
    acc += body.named()
    i += 1
  }
  acc
}
fn shapes(n) {
  mut a = [0, nil, 1]
  mut o = {'k': 0, 'n': nil}
  mut acc = 0
  mut i = 0
  while i < n {
    class Local {
      one() { 1 }
      two() { 2 }
    }
    a[0] += 1
    a[1] ??= 5
    a[1] = nil
    o.k += 1
    o.n ??= 7
    o.n = nil
    acc += helper(i) + a[0] + Local.new().one()
    let r = 0..3
    acc += a[r].size()
    let t = (i, i)
    let m = match t {
      (x, y) => x + y
    }
    acc += m + Math.abs(-1)
    i += 1
  }
  acc
}
println(shapes(2) + calls(2))
CUL

scan() {  # $1 = lane flag, $2 = label
  local ir="$TMP/${2}.ll"
  if ! CULEBRA_JIT_CHECK_CALL_AREA=1 "$BIN" "$1" --emit-llvm "$TMP/probe.cul" \
      > "$ir" 2>"$TMP/$2.err"; then
    if grep -q '^\[call-area\]' "$TMP/$2.err"; then
      echo "alloca-discipline FAIL: $2 breaks the call area's rule:" >&2
      grep '^\[call-area\]' "$TMP/$2.err" | sed 's/^/  /' >&2
    else
      echo "alloca-discipline FAIL: $2 could not emit IR" >&2
      sed 's/^/  /' "$TMP/$2.err" >&2
    fi
    exit 1
  fi
  awk -v lane="$2" '
    /^define / { infn = 1; entry = 1; first = 1; next }
    !infn { next }
    /^}/ { infn = 0; next }
    /^[ \t]*$/ { next }
    # The first label after `define` names the entry block itself; every later
    # one opens a block the frame does not own.
    /^[-A-Za-z0-9_.$]+:/ { if (first) first = 0; else entry = 0; next }
    { first = 0 }
    / = alloca / && !entry { printf "  %s: %s\n", lane, $0; bad++ }
    END { exit(bad ? 1 : 0) }
  ' "$ir" && return 0
  return 1
}

# The rule is checked at all in this binary, as lowered and as optimized
# (this script turns the check on itself, so it sets the variable on the call).
CULEBRA_JIT_CHECK_CALL_AREA=1 bash tools/checks/check_call_area_live.sh "$BIN"

fail=0
scan --jit jit || fail=1
if (( fail )); then
  echo "alloca-discipline FAIL: alloca outside the entry block (see above)." >&2
  echo "  Build scratch slots with the entry-block IRBuilder (entryB / eb)." >&2
  exit 1
fi

# The probe still reaches what it is meant to: the IR as lowered (-O0, before
# the optimizer inlines a helper away) calls one helper for each kind of call
# area user the probe is written to reach, the lone annotated function's gate
# included. It is a marker per kind, not every helper that takes the area or
# the result slot: the gate checks every program it lowers, and this probe is
# the check that also runs where the gate does not.
if ! CULEBRA_JIT_CHECK_CALL_AREA=1 "$BIN" --jit -O0 --emit-llvm \
    "$TMP/probe.cul" > "$TMP/lowered.ll" 2> "$TMP/lowered.err"; then
  echo "alloca-discipline FAIL: the probe could not be lowered at -O0:" >&2
  sed 's/^/  /' "$TMP/lowered.err" >&2
  exit 1
fi
for helper in call_with_kwargs ns_call build_class_meta materialize_value \
    value_store fn_handle mono_admits module_get for_call_iter; do
  grep -q "@culebra_runtime_${helper}(" "$TMP/lowered.ll" || {
    echo "alloca-discipline FAIL: the probe no longer reaches" \
      "culebra_runtime_${helper}; give it back a shape that calls it." >&2
    exit 1
  }
done
echo "alloca-discipline OK (allocas entry-block; the call area's rule holds)"
