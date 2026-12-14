#!/usr/bin/env bash
# Assert a Linux window build reaches its display and audio through SDL3's
# dlopen, with the backends a desktop or a handheld needs built in.
#
# Usage: misc/aot_axes/verify_sdl3_stack.sh <build dir>
#
# Two ways a window build goes wrong and still builds green:
# - a display or audio library in the driver's link: SDL3 is meant to dlopen
#   them, and a linked one stops every displayless start, `--version` included;
# - a backend SDL3 dropped: it leaves Wayland out silently when wayland-scanner
#   or a pkg-config file is missing, and the binary then cannot open a window
#   under a Wayland-only compositor (a handheld's Sway).
# The sibling of verify_canvas_window.sh, which says the window is on at all.
set -euo pipefail

build=${1:?usage: verify_sdl3_stack.sh <build dir>}
bin="$build/culebra"
[ -n "${GITHUB_ACTIONS:-}" ] && prefix="::error::" || prefix="ERROR: "

if [ "$(uname -s)" != Linux ]; then
  echo "verify_sdl3_stack: SKIP (Linux-only: macOS and Windows link system libraries)"
  exit 0
fi
[ -x "$bin" ] || { echo "${prefix}no $bin" >&2; exit 1; }

deps=$(ldd "$bin")
echo "Shared library dependencies:"
echo "$deps"
if grep -iE 'libX11|libGL|libEGL|libwayland|libSDL|libasound|libpulse|libpipewire' <<<"$deps"; then
  echo "${prefix}the driver links a display or audio library; it needs one to start" >&2
  exit 1
fi
echo "OK: no display or audio library in the link"

# Read once: `nm | grep -q` fails under pipefail when grep stops early.
syms=$(nm "$bin")
missing=
for backend in X11 Wayland ALSA PULSEAUDIO PIPEWIRE; do
  grep -q " ${backend}_bootstrap$" <<<"$syms" || missing="$missing $backend"
done
if [ -n "$missing" ]; then
  echo "${prefix}SDL3 was built without:$missing (a missing build dependency;" >&2
  echo "  misc/linux_sdl3_deps.txt)" >&2
  exit 1
fi
echo "OK: SDL3 has its X11 and Wayland video, ALSA, PulseAudio and PipeWire audio"
