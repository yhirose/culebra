#!/usr/bin/env bash
# Build the culebra playground (WebAssembly, no LLVM) into site/playground/.
# The wasm artifacts are committed, and .github/workflows/pages.yml uploads
# site/ as-is — no runner has emsdk, so this never runs in CI. Invoke it via
# `just site-build`. Only a changed input triggers a recompile, so re-running
# it after editing only the frontend costs a copy rather than two engine
# builds.
#
# Two builds, and worker.js picks one at load time:
#
#   culebra-basic   plain wasm, runs anywhere.
#   culebra-full    adds JSPI, which unlocks two things that both need to
#                   suspend a synchronous wasm call over an async JS API:
#                   the WebGPU Tensor backend (tensorlib's gpu::flush()) and
#                   the TUI tab's Term.read_key (waiting for a keypress).
#
# They exist as separate binaries because a -sJSPI build cannot even be
# instantiated without JSPI — the glue calls `new WebAssembly.Suspending()`
# while wiring imports — so a single "full" build would take the whole page
# down on Safari (and on every iOS browser, all of which are WebKit).
# Chrome/Edge 137+, Firefox 153+ and Safari 27+ have JSPI; the basic build
# stays for as long as an older Safari (and so every iOS browser on it) is
# worth serving. Each visitor downloads exactly one of the two.
#
# Both builds share the engine, so they differ by roughly the size of
# the emdawnwebgpu port (tens of KB), not by a meaningful fraction. The basic
# build still runs a TUI script — Term.read_key stubs to "no key yet" (see
# term.h), so it degrades to non-interactive the way piped stdin does
# natively, instead of failing to link.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

EMSDK="${EMSDK_DIR:-$HOME/Projects/emsdk}"
if [ ! -f "$EMSDK/emsdk_env.sh" ]; then
  echo "error: emsdk not found at $EMSDK (set EMSDK_DIR)" >&2
  exit 1
fi
# shellcheck disable=SC1091
source "$EMSDK/emsdk_env.sh" >/dev/null 2>&1
EMCC_VERSION="$(emcc --version | sed -n 1p)"

# emcc routes clang through EM_COMPILER_WRAPPER, so a content-identical TU (a
# fresh worktree, a reverted edit) reuses the object instead of recompiling.
# CCACHE_BASEDIR — exported by the justfile — is what makes entries shared
# across worktrees rather than keyed on each checkout's absolute paths.
if command -v ccache >/dev/null; then
  export EM_COMPILER_WRAPPER=ccache
fi

OUT="site/playground"
# Dep files and stamps are local bookkeeping, not published output — keeping
# them out of $OUT means Pages serves only what a visitor needs.
CACHE="build-playground"
mkdir -p "$OUT" "$CACHE"

COMMON=(
  -std=c++23 -O2 -fwasm-exceptions
  # The same two diagnostics CMakeLists.txt turns off, and for the same
  # reasons — this build has no CMake to inherit them from.
  -Wno-return-type-c-linkage -Wno-vla-cxx-extension
  -sUSE_ZLIB=1 -sSTACK_SIZE=16MB -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=64MB
  -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createCulebra
  -sENVIRONMENT=web,worker
  -sEXPORTED_FUNCTIONS=_run_culebra,_malloc,_free
  -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,FS
  # A program reads its assets with FS.read, and resolves `import` against its
  # own path — both need a filesystem. Nothing is preloaded: worker.js fetches
  # what examples.json lists and writes it into MEMFS before the run.
  -sFORCE_FILESYSTEM=1
  # IDBFS backs the one subtree that has to outlive the page: `Sys.data_dir`'s
  # (worker.js mounts it). MEMFS serves everything else.
  -lidbfs.js
  -Iinclude
  -Ivendor/cpp-peglib -Ivendor/cpp-unicodelib -Ivendor/cpp-regexlib -Ivendor/cpp-midilib
  -Ivendor/cpp-tensorlib/include -Ivendor/cpp-tensorlib/kernels
  # The same roots CMakeLists.txt gives the Search stack: cpp-searchlib reaches
  # peglib, unicodelib and fstlib by bare name (one copy of each), and its
  # segmenter's third_party root is -isystem for the same warning reason.
  -Ivendor/cpp-fstlib -Ivendor/cpp-searchlib/include
  -isystem vendor/cpp-searchlib/third_party
  -Ivendor/stb
)

# Each build is the whole engine in one TU, and `just site-serve` asks for
# one on every invocation, so skip a compile whose inputs are all unchanged.
# The file list comes from the compiler (-MD) rather than being enumerated
# here, which is what covers the generated preambles and the vendored headers;
# a header that newly enters the TU can only arrive through a file already in
# the list, so a stale list cannot hide an edit.
fingerprint() {  # $1 = dep file, $2 = output .js, $3… = the emcc command line
  local dep=$1 out=$2; shift 2
  { printf '%s\n' "$EMCC_VERSION" "$@"
    # "out.o: a.cc b.h \" + continuation lines → one path per line. The outputs
    # ride along because they are committed: checking out an older wasm has to
    # invalidate the stamp too, not just an edited input.
    { sed -e 's/^[^:]*://' -e 's/\\$//' "$dep"
      printf '%s\n%s\n' "$out" "${out%.js}.wasm"; } |
      tr ' ' '\n' | sed '/^$/d' | sort -u | tr '\n' '\0' | xargs -0 shasum -a 256 2>/dev/null
  } | shasum -a 256 | cut -d' ' -f1
}

# CORE-MATH (include/stdlib/core_math.h): C, one object per file, with FMA
# contraction off as CMakeLists.txt compiles it, linked into both engines. The
# directory is the list. Built at most once a run, and only when an engine is
# rebuilt; their inputs join that engine's dep file, so editing one rebuilds.
CORE_MATH_SRCS=(vendor/core-math/src/binary64/*/*.c)
CORE_MATH_OBJS=()
for src in "${CORE_MATH_SRCS[@]}"; do
  CORE_MATH_OBJS+=("$CACHE/core-math/$(basename "${src%.c}").o")
done
core_math_built=
build_core_math() {
  [ -n "$core_math_built" ] && return
  mkdir -p "$CACHE/core-math"
  for i in "${!CORE_MATH_SRCS[@]}"; do
    emcc -O2 -ffp-contract=off -w -include playground/core_math_fenv.h \
      -c "${CORE_MATH_SRCS[$i]}" \
      -o "${CORE_MATH_OBJS[$i]}" -MD -MF "${CORE_MATH_OBJS[$i]}.d"
  done
  core_math_built=1
}

compile() {  # $1 = label, $2 = output .js, $3… = flags on top of COMMON
  local label=$1 out=$2; shift 2
  local base; base="$CACHE/$(basename "${out%.js}")"
  local dep="$base.d" stamp="$base.stamp" want
  local cmd=("${COMMON[@]}" "$@" playground/wasm_main.cc "${CORE_MATH_OBJS[@]}"
             -o "$out")
  # A vanished input makes fingerprint fail, which reads as "rebuild".
  if [ -s "$dep" ] && [ -f "$stamp" ] && [ -f "${out%.js}.wasm" ] &&
     want=$(fingerprint "$dep" "$out" "${cmd[@]}") && [ "$want" = "$(cat "$stamp")" ]; then
    echo "[playground] $label is up to date"
    return
  fi
  echo "[playground] compiling ${label}…"
  # em++, not emcc: this is one C++ TU compiled and linked in a single step,
  # and emcc links as C — 6.0.8 leaves operator new and the libc++ internals
  # undefined, where older toolchains inferred C++ from the input's extension.
  build_core_math
  em++ "${cmd[@]}" -MD -MF "$dep"
  cat "${CORE_MATH_OBJS[@]/%/.d}" >>"$dep"
  fingerprint "$dep" "$out" "${cmd[@]}" >"$stamp" || rm -f "$stamp"
}

compile "culebra-basic.wasm" "$OUT/culebra-basic.js"

# JSPI (not Asyncify) because it composes with -fwasm-exceptions, which the
# engine needs. JSPI_EXPORTS makes run_culebra return a Promise, so
# worker.js awaits it — harmless for the basic build, where it stays
# synchronous. CULEBRA_WASM_JSPI switches on the real Term.read_key (term.h)
# and IO.*_is_terminal (os_compat.h) instead of their "not interactive" stubs.
compile "culebra-full.wasm (WebGPU + TUI, JSPI)" "$OUT/culebra-full.js" \
  --use-port=emdawnwebgpu -DTENSORLIB_WEBGPU -DCULEBRA_WASM_JSPI \
  -sJSPI=1 -sJSPI_EXPORTS=run_culebra

# The mixer: what the page's AudioWorklet plays tones, schedules and graphs
# with (audio-worklet.js), and what the worker decodes a schedule's Sounds
# with, a native build's engine and raudio's decoders (audio_engine_wasm.cc).
# Standalone, with no JS runtime: a worklet has no fetch and no clock to
# give one. Skipped as the engine builds are, on a fingerprint of its inputs.
ENGINE="$OUT/audio-engine.wasm"
RAUDIO_CMD=(-O2 -w -Isrc/runtime -c src/runtime/culebra_raudio.c -o "$CACHE/raudio.o")
ENGINE_CMD=(-std=c++23 -O2 -fwasm-exceptions -Wno-vla-cxx-extension
  -Iinclude -Isrc/runtime -Ivendor/cpp-unicodelib
  playground/audio_engine_wasm.cc "$CACHE/raudio.o" -o "$ENGINE"
  --no-entry -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=16MB)
compile_mixer() {
  local dep="$CACHE/audio-engine.d" stamp="$CACHE/audio-engine.stamp" want
  if [ -s "$dep" ] && [ -f "$stamp" ] && [ -f "$ENGINE" ] &&
     want=$(fingerprint "$dep" "$ENGINE" "${RAUDIO_CMD[@]}" "${ENGINE_CMD[@]}") && [ "$want" = "$(cat "$stamp")" ]; then
    echo "[playground] audio-engine.wasm is up to date"
    return
  fi
  echo "[playground] compiling audio-engine.wasm…"
  emcc "${RAUDIO_CMD[@]}" -MD -MF "$CACHE/raudio.d"
  em++ "${ENGINE_CMD[@]}" -MD -MF "$CACHE/audio-engine-cc.d"
  cat "$CACHE/raudio.d" "$CACHE/audio-engine-cc.d" >"$dep"
  fingerprint "$dep" "$ENGINE" "${RAUDIO_CMD[@]}" "${ENGINE_CMD[@]}" >"$stamp" || rm -f "$stamp"
}
compile_mixer

# The static half — frontend, version stamp, mirrored examples — is its own
# script so the sync gate can replay it without emsdk.
playground/copy-frontend.sh "$OUT"

echo "[playground] done → $OUT/ (basic $(du -h "$OUT/culebra-basic.wasm" | cut -f1), full $(du -h "$OUT/culebra-full.wasm" | cut -f1), mixer $(du -h "$ENGINE" | cut -f1))"
