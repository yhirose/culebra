#!/usr/bin/env bash
# misc/built_from.sh must call build/culebra current only when all of it was
# compiled from the clean HEAD, or `just install` installs an older binary as
# the newest. Each case is a build in a throwaway repository.
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
script="${BUILT_FROM:-$here/../../misc/built_from.sh}"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/culebra-built-from.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
cd "$tmp" && git init -q -b main && mkdir misc build
cp "$script" misc/built_from.sh
echo build/ >.gitignore
echo 0 >src
git add . && git commit -qm base

compile='cp src build/culebra; chmod +x build/culebra'
lands='echo $RANDOM$RANDOM >src; git commit -qam lands'
build() { misc/built_from.sh noting bash -c "$1"; }

fails=0
check() { # <name> <yes|no: is build/culebra current>
  local got=no
  misc/built_from.sh current && got=yes
  if [ "$got" = "$2" ]; then echo "ok: $1"; else
    echo "FAILED: $1 (current: $got, want $2)"; fails=$((fails + 1)); fi
}

check "nothing built" no
build "$compile"
check "a clean build" yes
eval "$lands"
check "a commit after the build" no
build "$compile; $lands"
check "a commit during the build" no
build "$compile"
check "the next build" yes
echo edit >>src
check "an edit after the build" no
build "$compile; git checkout -q src"
check "a build of an edit undone during it" no
build "$compile; echo edit >>src"
git checkout -q src
check "an edit during the build undone after it" no
build "$compile"
build "$compile; exit 3"; rc=$?
check "a failed build" no
[ "$rc" = 3 ] || { echo "FAILED: a failed build exits $rc, not 3"; fails=$((fails + 1)); }

(( fails == 0 ))
