#!/usr/bin/env bash
# Audio ratchet for the tests/*.cul sweep. `just` and CI run it with
# CULEBRA_AUDIO=off, and the files are written for a closed device: a graph's
# clock runs from play(). Run directly, a file that did not say so opened the
# machine's own device and failed on timings it was never written for. So a
# file that names Audio, Synth or Kauai closes the device itself
# (Sys.set_env, before its first audio call), or asks whether it is open
# (Audio.available(), or the variable).
set -euo pipefail
cd "$(dirname "$0")/../.."
shopt -s nullglob

files=(tests/*.cul)
# Comments go first: prose neither plays nor closes anything.
result=$(awk -v ns='(^|[^A-Za-z0-9_])(Audio|Synth|Kauai)' '
  # `let {*} = Synth` opens its block, so the switch comes after it.
  function done() {
    if (first) { users++; if (!said || (call && said > call)) print name ":" first }
  }
  FNR == 1 { done(); name = FILENAME; first = call = said = 0 }
  {
    line = $0
    sub(/\/\/.*/, "", line)
    sub(/#.*/, "", line)
    if (!said && line ~ /CULEBRA_AUDIO|Audio\.available\(\)/) said = FNR
    if (!first && line ~ (ns "([.]|[ \t]*$)")) first = FNR
    if (!call && line ~ (ns "[.]")) call = FNR
  }
  END { done(); print "users " users + 0 }' "${files[@]}")
users=$(sed -n 's/^users //p' <<<"$result")
hits=$(grep -v '^users ' <<<"$result" || true)

# A ratchet that finds no audio test passes while measuring nothing.
if (( users < 20 )); then
  echo "tests-audio-off FAIL: only $users audio tests in tests/*.cul — did they move?" >&2
  exit 1
fi
if [[ -n "$hits" ]]; then
  echo "tests-audio-off FAIL: audio with the device left as the caller had it:" >&2
  echo "$hits" >&2
  echo '  Put Sys.set_env("CULEBRA_AUDIO", "off") before the first use.' >&2
  exit 1
fi
echo "tests-audio-off OK ($users file(s))"
