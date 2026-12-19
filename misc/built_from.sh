#!/usr/bin/env bash
# Which commit build/culebra was built from, so that `just install` can tell it
# has nothing to build.
#
#   built_from.sh noting <command...>   run a build, and note its commit
#   built_from.sh current               exit 0 when build/culebra is this clean
#                                       tree's HEAD
#
# A commit is noted only when the tree was clean at it both before and after
# the build: one that moved meanwhile (a landing on master) compiled some files
# of each commit, so its binary is neither. Run `noting` inside the heavy-lane
# lock, so neither the wait for it nor another build falls between the two looks.
# Not seen: a new misc/prebuilt_llvm.env landing between the configure and them.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
note="$root/build/built-from"

# HEAD, or a failure when the tree has changes or is no git checkout
clean_head() {
  [ -z "$(git -C "$root" status --porcelain 2>/dev/null || echo unknown)" ] &&
    git -C "$root" rev-parse HEAD
}

case "${1:-}" in
  noting)
    shift
    before="$(clean_head)" || before=
    rm -f "$note"
    "$@"
    if [ -n "$before" ] && [ "$(clean_head)" = "$before" ]; then
      echo "$before" >"$note"
    fi
    ;;
  current)
    [ -x "$root/build/culebra" ] && head="$(clean_head)" &&
      [ "$(cat "$note" 2>/dev/null)" = "$head" ]
    ;;
  *)
    echo "usage: built_from.sh noting <command...> | current" >&2
    exit 2
    ;;
esac
