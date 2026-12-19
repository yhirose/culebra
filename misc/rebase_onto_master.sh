#!/usr/bin/env bash
# Rebase a topic worktree onto local master and leave its submodules where
# the rebased commit points, so what `just land` builds and tests is the
# vendor/ the branch lands with (tools/checks/check_land_rebase_test.sh).
#
# The rebase itself moves gitlinks only (submodule.recurse off for it). With
# this repository's submodule.recurse on, it would check each submodule out on
# the way: a worktree's submodules are clones of its own, so one master moved
# lacks the new commit and the rebase stops, and one the branch added is
# emptied when the rebase passes through master's tree and stays empty. The
# submodule update after it fetches what is missing and checks out every
# submodule, a new one included, at the commit's gitlink.
#
# Usage: misc/rebase_onto_master.sh <worktree>
set -euo pipefail

worktree=$1

if ! git -C "$worktree" -c submodule.recurse=false rebase master; then
  git -C "$worktree" -c submodule.recurse=false rebase --abort
  echo "land: rebase conflict -- resolve manually (git -C \"$worktree\" rebase master), then rerun" >&2
  exit 1
fi
if ! git -C "$worktree" submodule update --init --recursive; then
  echo "land: the rebased worktree's submodules could not be checked out; run" >&2
  echo "  git -C \"$worktree\" submodule update --init --recursive" >&2
  exit 1
fi
