#!/usr/bin/env bash
# misc/rebase_onto_master.sh must leave a rebased worktree's submodules where
# its commit points, or `just land` builds and tests a vendor/ the branch will
# not land with. Two ways master and a branch can disagree about them, each in
# a throwaway superproject set as this repository is (submodule.recurse on):
#
#   added   the branch adds a submodule master lacks: the rebase passes
#           through master's tree, which empties it, and it stays empty.
#   bumped  master moves a submodule the branch's worktree has checked out:
#           the worktree's own clone of it lacks the new commit, so a rebase
#           that recurses cannot check it out and stops.
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
rebase="${REBASE_ONTO_MASTER:-$here/../../misc/rebase_onto_master.sh}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# The submodules are local paths, which git refuses to clone unless told to.
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=protocol.file.allow GIT_CONFIG_VALUE_0=always
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
q() { git "$@" >/dev/null 2>&1; }

# <dir>: a one-file repository whose f says v1
lib() {
  mkdir "$1" && q -C "$1" init -b main && echo v1 >"$1/f" && q -C "$1" add f && q -C "$1" commit -m v1
}

# <case>: a superproject with vendor/a on master and a worktree on topic
setup() {
  local c=$tmp/$1
  mkdir "$c" && lib "$c/a" && lib "$c/b"
  mkdir "$c/super"
  q -C "$c/super" init -b master
  q -C "$c/super" config submodule.recurse true
  echo x >"$c/super/x"
  q -C "$c/super" add x
  q -C "$c/super" submodule add "$c/a" vendor/a
  q -C "$c/super" commit -m base
  q -C "$c/super" worktree add "$c/wt" -b topic
  q -C "$c/wt" submodule update --init
  echo "$c"
}

# master moves on by a commit of its own, so the rebase has work to do
master_moves() {
  echo y >>"$1/super/x" && q -C "$1/super" commit -am "master moves"
}

fails=0
check() { # <name> <worktree> <submodule> <its f>
  local status
  status=$(git -C "$2" submodule status -- "$3" 2>&1)
  if [ "$(cat "$2/$3/f" 2>/dev/null)" = "$4" ] && [[ "$status" == " "* ]]; then
    echo "ok: $1"
  else
    echo "FAILED: $1 ($3: ${status:-no submodule}; f: $(cat "$2/$3/f" 2>/dev/null || echo missing))"
    fails=$((fails + 1))
  fi
}

c=$(setup added)
q -C "$c/wt" submodule add "$c/b" vendor/b
q -C "$c/wt" commit -m "add b"
master_moves "$c"
"$rebase" "$c/wt" >/dev/null 2>&1
check "a submodule the branch added is checked out" "$c/wt" vendor/b v1

c=$(setup bumped)
echo z >>"$c/wt/x" && q -C "$c/wt" commit -am topic
echo v2 >"$c/a/f" && q -C "$c/a" commit -am v2
q -C "$c/super/vendor/a" pull origin main
q -C "$c/super" commit -am "bump a"
"$rebase" "$c/wt" >/dev/null 2>&1
check "a submodule master moved follows it" "$c/wt" vendor/a v2

# a conflict stops the landing and leaves the branch as it was
c=$(setup conflict)
echo branch >"$c/wt/x" && q -C "$c/wt" commit -am topic
before=$(git -C "$c/wt" rev-parse HEAD)
echo master >"$c/super/x" && q -C "$c/super" commit -am "master moves"
if "$rebase" "$c/wt" >/dev/null 2>&1; then
  echo "FAILED: a conflicting rebase is reported as done"; fails=$((fails + 1))
elif [ "$(git -C "$c/wt" rev-parse HEAD)" != "$before" ] || [ -d "$(git -C "$c/wt" rev-parse --git-path rebase-merge)" ]; then
  echo "FAILED: a conflicting rebase is not undone"; fails=$((fails + 1))
else
  echo "ok: a conflict stops and leaves the branch as it was"
fi

(( fails == 0 ))
