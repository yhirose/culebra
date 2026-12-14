Contributing to Culebra
=======================

Proposing a feature
-------------------

For new syntax, a new standard-library namespace or type, or a change to
existing semantics, open an issue to discuss it before implementing.
Bug fixes, docs, refactors and tests can go straight to a PR.

Building from source
--------------------

Requires a C++23 compiler and [`just`](https://github.com/casey/just).
The JIT and AOT (`culebra build`) backends also need LLVM 20+; a build
without them still has the bytecode VM, with no LLVM dependency. The
toolchain versions CI builds against are in
[`.github/workflows/ci.yml`](.github/workflows/ci.yml).

On a fresh Ubuntu machine, [`misc/setup_ubuntu.sh`](misc/setup_ubuntu.sh)
installs the same toolchain (gcc-14, LLVM 22, `just`) CI does. On macOS,
`brew install llvm just ccache coreutils bash` is enough; `justfile` finds
Homebrew's `clang++` on its own. The recipes and scripts run on Homebrew's
bash, as CI does, not on the system's 3.2.

Or skip installing anything: [`.devcontainer/devcontainer.json`](.devcontainer/devcontainer.json)
builds the same Ubuntu toolchain into a container, and its `postCreateCommand`
initializes submodules for you. Open this repo in
[GitHub Codespaces](https://codespaces.new/yhirose/culebra) — `gh` comes
pre-authenticated for this repo, so `gh pr create` works with no extra
login — or use VS Code's "Reopen in Container" locally. The container is
headless Ubuntu: `just test-dev` / `just test` build and run fine, but
Canvas/Scene/Webview real-window tests and the Tensor CUDA backend don't
run there, the same gap as any Ubuntu CI job.

The same image builds a Linux arm64 driver natively in Docker on an Apple
Silicon Mac, with the window, `Scene` and the JIT, as the header of
[`misc/repro_ubuntu/Dockerfile`](misc/repro_ubuntu/Dockerfile) shows (the
release builds its own on GitHub's arm64 runner); its `build.sh` prints the
glibc and libstdc++ versions the binary needs on the machine it is carried
to.

```bash
just build              # with JIT (Release + LTO)
just build-no-jit       # no LLVM: interpreter + bytecode VM, ~1 MB binary
just clean              # remove build/, build-dev/, build-asan/
```

`just build` produces `./build/culebra`:

```bash
./build/culebra --shell                   # REPL  (always the interpreter)
./build/culebra        path/to/script.cul # interpreter
./build/culebra --jit  path/to/script.cul # JIT
./build/culebra build  path/to/script.cul -o ./out   # AOT standalone binary
```

Inner-loop development
----------------------

`just dev` is the fast path: LTO off, `-O1` instead of `-O3`, and a separate
`build-dev/` tree so it doesn't fight `just build`'s cache. Pair it with
`ccache` (auto-detected by CMake) for near-instant rebuilds.

```bash
just dev                # fast no-LTO -O1 build into build-dev/ (inner loop)
just test-dev           # quick interp == JIT check against build-dev/
```

Run `just test-dev` after each edit. It does not cover AOT or the C++
embedding smoke — run the full gate before opening a PR.

`build-dev/` is not a binary to measure with: `-O1` costs the interpreter
roughly 2.4x. Use `just build` (`-O3` + LTO) for anything performance-related.

The justfile exports `CCACHE_BASEDIR` so cache entries are shared between
git worktrees of the same commit. That works only while no cacheable
translation unit bakes in an absolute path — the one that does
(`CULEBRA_SOURCE_DIR`) is isolated in `src/source_dir.cc`. Keep new
path-valued defines out of `src/main.cc`.

Testing
-------

```bash
just test               # commit gate: interp vs JIT vs AOT + embedding smoke
just test wrap          # `culebra wrap` end-to-end (not in the gate; see below)
just test-assert        # the same sweep with asserts live (not in the gate)
just doctest            # run the `# =>` doctests in docs and tests/doctest
just difftest           # differential corpus, every engine (tools/difftest)
just release-diff path/to/culebra    # ... against a previous release's binary
just perf               # microbench regression check (tests/perf/*.cul)
just bench-langs        # five programs, both engines vs. other languages
```

`just test` is the gate to run before every commit. `just perf` is not
part of it — microbench runtimes are noisy and machine-dependent.

`just bench-langs` is a report rather than a check: the same five programs
under both engines and under python3, ruby, lua, guile, node, dotnet and go,
in milliseconds. A runtime that is not installed is reported as "-", so it
runs with whatever is on the machine.

The `wrap` lane is not in the gate either: it rebuilds the whole source tree
into its own cache dir, which roughly doubles the gate's wall time to guard a
path only a `culebra wrap`, `CMakeLists.txt`, or AOT-runtime change can break.
Run `just test wrap` when you touch one of those; CI runs it on every Ubuntu
build (`CULEBRA_TEST_WRAP=1`).

Every lane above is `CMAKE_BUILD_TYPE=Release`, so `NDEBUG` compiles the tree's
asserts away — and they check internal invariants no test can observe from
script level, like a cross-Runtime slab free. `just test-assert` runs the same
sweep against a build without it (into `build-assert/`); CI runs it on Ubuntu
(`linux-assert`). Reach for it when touching `Runtime` teardown, the GC heap,
or the slab allocator. `just asan` builds with AddressSanitizer and UBSan
and runs the embedding smokes, the vm/jit sweep and gc-stress on it, with
every slab block handed to `malloc` so a use after free is reported where
it happens; CI runs it on Ubuntu (`linux-asan`).

Grammar
-------

`misc/culebra.peg` and the `cul.vim` keyword list are generated from
`include/frontend/grammar_def.h`:

```bash
just sync-grammar        # regenerate after touching the grammar
just check-grammar-sync  # CI gate: verify they are in sync
```

Adding a file
-------------

`include/` is ten directories, and the directory is the layer an include
may point down into. `docs/internals/layout.md` is the rule for where a
file goes and what it is called — the layer table, what `jit`, `.gen.h`
and `.inc.h` are allowed to mean, and the checklist for a new
standard-library namespace. Two gates hold it, both inside
`just test-dev`:

```bash
just check-layering       # no include points up a layer
just check-header-naming  # jit / .gen.h / .inc.h still mean what they claim
```
