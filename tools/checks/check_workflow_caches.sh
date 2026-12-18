#!/usr/bin/env bash
# Every cache the workflows keep goes through .github/actions/cache, which
# restores on any ref and saves on master only (its header says why).
#
# Usage: tools/checks/check_workflow_caches.sh
#
# What this holds:
# - No workflow or action names actions/cache itself: its post step saves on
#   every ref, and only after the job succeeded.
# - setup-msys2's own package cache is off. It saves on every ref too, and it
#   bought nothing: over 30 Windows jobs (2026-12-18) the step took 75 s on
#   average with its cache restored and 79 s without, against ~1.6 GB of the
#   quota per ref (one entry per package list, 130-475 MB each).
# - No cache prefix begins another. Restore falls back to the newest entry
#   under <prefix>-, so test-macos's macOS-ccache took docs-cpp-macos's
#   macOS-ccache-docscpp, a dev build's objects, whenever that was the newer
#   (2026-12-17: 207 of 345 hits). Prefixes are compared as written, a ${{ }}
#   as its text.
set -euo pipefail
cd "$(dirname "$0")/../.."
shopt -s nullglob
files=(.github/workflows/*.yml .github/actions/*/action.yml)
fail=0

direct=$(grep -nHE '^[^#]*uses:[[:space:]]*actions/cache(/restore|/save)?@' "${files[@]}" \
           | grep -v '^\.github/actions/cache/action\.yml:' || true)
if [[ -n "$direct" ]]; then
  echo "workflow-caches FAIL: actions/cache used directly (use ./.github/actions/cache):" >&2
  sed 's/^/  /' <<<"$direct" >&2
  fail=1
fi

# A setup-msys2 step's lines are those indented past its `- uses:`.
msys=$(awk '
  function flush() { if (at != "" && !off) print at; at = "" }
  FNR == 1 { flush() }
  /^ *- uses: *msys2\/setup-msys2@/ { at = FILENAME ":" FNR; ind = index($0, "-") - 1; off = 0; next }
  at != "" && /[^ ]/ && match($0, /^ */) && RLENGTH <= ind { flush() }
  at != "" && /^ *cache: *false([ #]|$)/ { off = 1 }
  END { flush() }
' "${files[@]}")
if [[ -n "$msys" ]]; then
  echo "workflow-caches FAIL: setup-msys2 without cache: false:" >&2
  printf '  %s\n' $msys >&2
  fail=1
fi

prefixes=$(grep -hE '^[^#]*[[:space:]]prefix:[[:space:]]+[^[:space:]]' "${files[@]}" \
             | sed -E 's/^[^:]*prefix:[[:space:]]*//; s/[[:space:]]+(#.*)?$//' | sort -u)
clash=$(awk '{ p[NR] = $0 } END { for (i in p) for (j in p) if (i != j && index(p[j] "-", p[i] "-") == 1) print p[i] " begins " p[j] }' <<<"$prefixes")
if [[ -n "$clash" ]]; then
  echo "workflow-caches FAIL: a cache prefix begins another, whose restore then reads it:" >&2
  sed 's/^/  /' <<<"$clash" >&2
  fail=1
fi

(( fail )) && exit 1
n=$(cat "${files[@]}" | grep -cE '^[^#]*uses:[[:space:]]*\./\.github/actions/cache[[:space:]]*$')
m=$(cat "${files[@]}" | grep -cE '^[^#]*uses:[[:space:]]*msys2/setup-msys2@')
echo "workflow-caches OK ($n steps through .github/actions/cache, $m setup-msys2 with its cache off)"
