#!/usr/bin/env bash
# Iterator-protocol wiring ratchet (docs/language.md §18.5).
#
# Two invariants, same ratchet style as check_rc_discipline.sh (ceilings may
# only shrink; lower one when you convert a site, never raise one without
# review):
#
# 1. Terminal drive discipline: every terminal drain goes through
#    JitIterDrive (rt_iter.inc.h), which owns the protocol closures AND the
#    dispose-on-every-exit contract. A hand-rolled pull loop skips the
#    dispose, so raw uses of the drive primitives are pinned:
#      - `_iter_pull(`   outside JitIterDrive = 0 (hard zero)
#      - `_iter_advance_raw(` / `_iter_has_next_closure(` ceilings cover the
#        audited non-terminal users (a lazy step's pull, protocol open, the
#        codegen-facing iter_advance, JitIterDrive itself). A new terminal reaching for them fails here.
#
# 2. Combinator upstream wiring: a lazy combinator hands its upstream(s) to
#    `_iter_wrap_fast<Step>({upstreams}, {own values})`, which marks each step
#    running and forwards dispose through the chain. A leaf source (range,
#    string iters, File/Net/stdin lines, ...) is built by `_iter_wrap_source`
#    or `_iter_wrap_guarded_source`, which take no upstream; that population
#    is the audited leaf set, so a new leaf is a conscious ceiling bump in
#    review, and a combinator built as a leaf fails here.
set -euo pipefail
cd "$(dirname "$0")/../.."

fail=0
ratchet() { # name actual ceiling
  if ! [[ $2 =~ ^[0-9]+$ ]]; then
    echo "iter-wiring FAIL: $1 produced no count ('$2') — the pattern or the" >&2
    echo "  path it scans moved; this ratchet is measuring nothing." >&2
    fail=1
    return
  fi
  # A nonzero ceiling asserts a population exists. If it has emptied, the code
  # being guarded was renamed, moved or deleted, and the ratchet now passes
  # while measuring nothing. Hard-zero invariants carry ceiling 0 and are
  # unaffected.
  if (( $3 > 0 && $2 == 0 )); then
    echo "iter-wiring FAIL: $1 = 0 against ceiling $3 — the population this" >&2
    echo "  ratchet guards is empty, so it proves nothing. Repoint it at the" >&2
    echo "  code that replaced it, or retire it." >&2
    fail=1
    return
  fi
  if (( $2 > $3 )); then
    echo "iter-wiring FAIL: $1 = $2 (ceiling $3)" >&2
    echo "  Terminals drive through JitIterDrive; lazy combinators pass" >&2
    echo "  their upstream(s) to the wrapper factory (docs §18.5)." >&2
    fail=1
  fi
}

# --- 1. terminal drive discipline -----------------------------------------

# _iter_pull outside JitIterDrive::next (its only caller) and its own
# definition: hard zero.
pull=$(grep -rn "_iter_pull(" include/ \
       | grep -v "inline bool _iter_pull(" \
       | grep -v "has_next_cls_, next_cls_, iter_" \
       | grep -vcE ":[[:space:]]*//" || true)
ratchet "raw _iter_pull uses (outside JitIterDrive)" "$pull" 0

# _iter_advance_raw: _iter_pull's impl, a lazy combinator's pull
# (_iter_pull_up) and the codegen-facing culebra_runtime_iter_advance.
adv=$(grep -rn "_iter_advance_raw(" include/ \
      | grep -v "inline bool _iter_advance_raw(" \
      | grep -vcE ":[[:space:]]*//" || true)
ratchet "raw _iter_advance_raw uses" "$adv" 3

# _iter_has_next_closure: protocol open, a lazy combinator's upstream
# (_iter_set_up), JitIterDrive's ctor. A new hand-resolved drive would add
# one here.
hnc=$(grep -rn "_iter_has_next_closure(" include/ \
      | grep -v "inline JitHeldMethod _iter_has_next_closure(" \
      | grep -vcE ":[[:space:]]*//" || true)
ratchet "raw _iter_has_next_closure uses" "$hnc" 3

# --- 2. combinator upstream wiring -----------------------------------------

# Calls of a factory, its definition aside.
count_calls() { # name
  grep -rnE "\b$1<" include/ | grep -vcE ":[[:space:]]*//|inline " || true
}

# The leaf sources, each a step that pulls from no iterator and runs none of
# the program's code: 8 in rt/iter.inc.h, a Shared view's, and the stdlib's 8
# (File lines and chunks, FS.watch, stdin, two over sockets, WebSocket,
# XML.events). The guarded one is the Object iterator over non-String keys, which finds a key
# again by its `eq`.
ws=$(count_calls _iter_wrap_source)
ratchet "_iter_wrap_source calls (leaves)" "$ws" 17
wg=$(count_calls _iter_wrap_guarded_source)
ratchet "_iter_wrap_guarded_source calls (guarded leaves)" "$wg" 1

if (( fail )); then exit 1; fi
echo "iter-wiring OK (pull=$pull/0 advance_raw=$adv/3 has_next_closure=$hnc/3" \
     "wrap_source-leaves=$ws/17 wrap_guarded_source-leaves=$wg/1)"
