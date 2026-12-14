#!/usr/bin/env bash
# Every script a release runs, CI runs on every push.
#
# Usage: tools/checks/check_release_covered_by_ci.sh
#
# Both release failures this project has had were the same failure: a command
# that only a `v*` tag reaches, broken by a batch that could not have run it.
# v0.1.0 linked Windows with an LTO setting release.yml alone had; v0.3.0 smoked
# the stripped binary with a bare launch that release.yml alone performed. In
# each case the change was made, every lane was green, and the tag was the first
# execution.
#
# This is the ratchet for that shape, in the only form that is decidable: the
# set of `misc/*.sh` invocations in release.yml must be a subset of ci.yml's,
# and so must the set of `cmake/release_*.cmake` initial caches it loads.
# It says nothing about which branches of those scripts run — only that a push
# runs them at all, which is exactly what was missing both times.
#
# What it deliberately does not cover: whether a `gh release` call works (only
# that an msys2 step finds gh, below), the `prepare` job and the tag input are
# release-only by nature, and none is a `misc/` script. The
# remaining hole is a build command spelled inline in a workflow rather than in
# a script — release.yml's Windows cmake line is the live example. Moving one
# into misc/ brings it under this check; that is the argument for doing so.
set -eu

cd "$(dirname "$0")/../.."
ci=.github/workflows/ci.yml
rel=.github/workflows/release.yml

# Every misc/[<dir>/]<name>.sh and cmake/release_<name>.cmake the file names
# outside a comment line: a comment that mentions one runs nothing.
scripts_in() {
  grep -v '^[[:space:]]*#' "$1" \
    | grep -oE 'misc/([A-Za-z0-9_]+/)?[A-Za-z0-9_]+\.sh|cmake/release_[A-Za-z0-9_]+\.cmake' | sort -u
}

missing=$(comm -23 <(scripts_in "$rel") <(scripts_in "$ci"))

if [ -n "$missing" ]; then
  echo "release runs scripts CI does not:" >&2
  printf '  %s\n' $missing >&2
  echo >&2
  echo "A release is then the first execution of each — which is how the last" >&2
  echo "two releases broke. Call it from a ci.yml job, or explain here why a" >&2
  echo "tag is the only place it can run." >&2
  exit 1
fi

# Every runner a release builds on, CI builds on too. The scripts above are
# shared across platforms, so a release job on a new runner (arm64 Linux was
# the first) passes the subset check while no push has ever built there. The
# label is read where a job names it: `runs-on:`, or a matrix entry's
# `runner:` that `runs-on:` expands.
runners_in() {
  grep -E '^[[:space:]]*(runs-on|runner):' "$1" | sed 's/#.*//' \
    | grep -oE '(ubuntu|macos|windows)-[0-9a-z.]+(-arm)?' | sort -u
}
missing_runners=$(comm -23 <(runners_in "$rel") <(runners_in "$ci"))
if [ -n "$missing_runners" ]; then
  echo "release builds on runners CI never uses:" >&2
  printf '  %s\n' $missing_runners >&2
  echo "Give the ci.yml job that mirrors it the same runner (a matrix entry)." >&2
  exit 1
fi

# The `gh release` calls are release-only, so nothing else runs them. Under an
# msys2 shell gh is found only with MSYS2_PATH_TYPE: inherit (windows-x64's
# "Package and upload" says why); v0.9.0's windows-x64-slim built for 20
# minutes and then could not upload. Every step that runs gh in an msys2 job
# must set it.
no_gh_path=$(awk '
  function flush() {
    if (step != "" && (msys || body ~ /shell: msys2/) && body ~ /(^|[ \t;|&(])gh / && body !~ /MSYS2_PATH_TYPE: inherit/ && body !~ /shell: (pwsh|bash|cmd)/)
      print job ": " step
    step = ""; body = ""
  }
  /^  [A-Za-z0-9_-]+:[ \t]*$/ { flush(); job = $1; sub(/:$/, "", job); msys = 0; next }
  step == "" && /^        shell: msys2/ { msys = 1 }
  /^      - / { flush(); step = $0; sub(/^      - /, "", step) }
  /^[ \t]*#/ { next }
  step != "" { body = body "\n" $0 }
  END { flush() }
' "$rel")

if [ -n "$no_gh_path" ]; then
  echo "release.yml runs gh in an msys2 step without MSYS2_PATH_TYPE: inherit:" >&2
  echo "$no_gh_path" | sed 's/^/  /' >&2
  exit 1
fi

echo "release-covered-by-ci OK ($(scripts_in "$rel" | wc -l | tr -d ' ') scripts, $(runners_in "$rel" | wc -l | tr -d ' ') runners)"
