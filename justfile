set shell := ["bash", "-cu"]

# Background-friendly scheduling priority for local builds/tests. Several
# worktree sessions building/testing at once would otherwise each claim every
# core, degrading interactive Mac use; `nice` only yields under contention —
# a solo run still gets full CPU, since there's nothing to yield to.
# Override with CULEBRA_NICE (0 = no-op, matches un-niced behavior; CI leaves
# it at the default since nothing else competes for cores there either).
nice_cmd := "nice -n " + env_var_or_default("CULEBRA_NICE", "10")

# Serialize the heavy lanes machine-wide. `nice` above shares the cores kindly
# but does not stop two full gates from thrashing the same 15 GB box; this puts
# them in a queue, which finishes the same work sooner and keeps only one
# session blocked. Wraps every build but `dev` (each compiles translation
# units of 4-7 GB), the C++ docs examples and the gate itself — never
# `dev`/`test-dev`, which must stay responsive while a gate runs.
# A dev build is up to 7 GB too, so those queue among themselves, under a lock
# of their own: one waits for another worktree's dev build, never for a gate.
# CULEBRA_GATE_LOCK=0 opts out of both (see misc/one_at_a_time.sh).
lock_cmd := justfile_directory() / "misc/one_at_a_time.sh"
dev_lock_cmd := lock_cmd + ' --lock "$(git rev-parse --git-common-dir 2>/dev/null || echo "${TMPDIR:-/tmp}")/culebra-dev-build.lock" --wait-msg "waiting: another dev build is running…"'

# Parallel compile jobs for every build recipe: one per 2 GB of RAM, at most
# one per core (misc/jobs_within.sh says why). CULEBRA_BUILD_JOBS overrides
# it; CI caps the memory-tight macOS runner that way.
build_jobs := "${CULEBRA_BUILD_JOBS:-$(" + justfile_directory() / "misc/jobs_within.sh" + " 2000000000)}"

# Compiler for tools/gen_grammar_blob.cc, a tool built outside CMake.
blob_cxx := if path_exists("/opt/homebrew/opt/llvm/bin/clang++") == "true" { "/opt/homebrew/opt/llvm/bin/clang++" } else { env_var_or_default("CXX", "c++") }

# Share ccache entries between worktrees of the same commit: every -I CMake
# generates is an absolute path into this checkout, so without a base_dir each
# new worktree pays a full cold build. Only sound while no cacheable TU bakes in
# an absolute path — see include/base/source_dir.h.
export CCACHE_BASEDIR := justfile_directory()

# Keep Canvas headless under every recipe. A window-enabled build (the default
# where a window works) must not open one here: the gate compares framebuffer
# bytes (PPM md5), and no test should steal focus mid-run. Run a game with its
# window by invoking the binary directly, or with CULEBRA_CANVAS_HEADLESS=0.
export CULEBRA_CANVAS_HEADLESS := env_var_or_default("CULEBRA_CANVAS_HEADLESS", "1")
# The same for sound: every recipe keeps the audio device closed, so a test run
# plays nothing and a machine without a device prints nothing about it. A run
# that should be heard sets CULEBRA_AUDIO=on.
export CULEBRA_AUDIO := env_var_or_default("CULEBRA_AUDIO", "off")

# `culebra --jit` keeps what it compiled in the user's cache directory. Not
# under a recipe: a gate reads and leaves nothing outside its own directories
# (the ones that share compiled objects name theirs, misc/gate_jit_cache.sh),
# and a bench times the compile. One set in the environment still counts.
export CULEBRA_JIT_CACHE := env_var_or_default("CULEBRA_JIT_CACHE", "off")

# Make every recipe name the engine it runs on: a lane that launches culebra
# bare picks one by accident, and a future default switch would silently move
# what such a lane measures. With this set an implicit pick aborts instead
# (`--jit` / `--vm`). On by default so a new recipe cannot reintroduce a bare
# launch unnoticed; set the variable to 0 to opt out. Only recipes get it — a
# bare `./build/culebra prog.cul` in a shell is unaffected either way.
export CULEBRA_REQUIRE_EXPLICIT_ENGINE := env_var_or_default("CULEBRA_REQUIRE_EXPLICIT_ENGINE", "1")

# Where a prebuilt exists (misc/prebuilt_llvm.env lists the platforms), the JIT
# links the optimized static LLVM that misc/prebuilt_llvm.sh fetches, not the
# one cmake finds: Homebrew's static libraries are compiled at -O0.
# CULEBRA_SYSTEM_LLVM=1 keeps the one cmake finds (a platform with no prebuilt
# does, always). Switching a build directory between the two recompiles every
# JIT translation unit.
llvm_dir := if env_var_or_default("CULEBRA_SYSTEM_LLVM", "") != "1" { `misc/prebuilt_llvm.sh --flag` } else { "" }

# Where `install` and `kauai-install` put a binary unless told otherwise: the
# user's own prefix, so no update needs sudo.
install_prefix := home_directory() / ".local"

# List recipes
default:
    @just --list

# Configure and build with LLVM JIT enabled (Release + LTO by default).
# Extra cmake flags can be passed positionally — CI uses this to wire
# ccache, contributors can pass `-DCULEBRA_LTO=OFF` to skip LTO link.
[group("build")]
build *extra:
    mkdir -p build
    cd build && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON {{llvm_dir}} {{extra}} .. > /dev/null
    # make.log keeps the whole output: a parallel failure's own error line
    # sits far above the "Error 2" it ends on.
    cd build && set -o pipefail && {{lock_cmd}} ../misc/built_from.sh noting {{nice_cmd}} make -j{{build_jobs}} 2>&1 | tee make.log

# Fast dev build: LTO off and -O1, still Release + JIT,
# uses a separate `build-dev/` so it doesn't fight `just build`'s cache.
# CULEBRA_DEV_NO_RT skips the four AOT runtime archives (each a full
# culebra_rt.cc recompile), so a header touch rebuilds one TU instead of
# five. `culebra build` (AOT) is disabled here — use `just build` for it.
# Build 2:20 -> 1:33 vs the -O3 gate build, with an unchanged test sweep;
# benchmark with `just build`, never with build-dev/ (see CULEBRA_DEV_O1).
# Pair with ccache (auto-detected by CMake) for near-instant rebuilds
# when only ephemeral mtimes changed.
[group("build")]
dev *extra:
    @misc/gen_preambles.sh
    mkdir -p build-dev
    cd build-dev && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON -DCULEBRA_LTO=OFF -DCULEBRA_DEV_NO_RT=ON -DCULEBRA_DEV_O1=ON {{llvm_dir}} {{extra}} .. > /dev/null
    cd build-dev && {{dev_lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

# Gate build for `just test`: Release + JIT like `just build`, but LTO OFF.
# LTO is a pure link-time optimization — every test phase's output is identical
# with or without it — so the gate skips it and keeps its own ccache: the LTO
# define flips every key, so build-gate/ holds the warm no-LTO half `just build`
# would otherwise keep evicting. Unlike `just dev` it keeps the AOT runtime
# archives (no DEV_NO_RT) and builds the whole tree (the embedding-test
# executables included), so the AOT and ctest phases still run. `just build`
# stays LTO for release / the CI LTO-link check.
[group("build")]
build-gate *extra:
    mkdir -p build-gate
    cd build-gate && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON -DCULEBRA_LTO=OFF {{llvm_dir}} {{extra}} .. > /dev/null
    cd build-gate && set -o pipefail && {{lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} 2>&1 | tee make.log

# Compile and link separately: ccache passes a combined compile+link command
# through uncached (`called_for_link`). Keying on the preprocessed source also
# rebuilds on a grammar_def.h edit or a peglib bump, which a mtime rule wouldn't.
[private]
_gen-blob-tool:
    mkdir -p build-dev
    ccache=$(command -v ccache || true); $ccache "{{blob_cxx}}" -std=c++23 -O2 -I include -I vendor/cpp-peglib -c tools/gen_grammar_blob.cc -o build-dev/gen_grammar_blob.o
    "{{blob_cxx}}" build-dev/gen_grammar_blob.o -o build-dev/gen_grammar_blob

# Regenerate include/frontend/grammar_blob.gen.h — the serialized grammar that lets
# get_parser() skip peglib's ~10 ms meta-parse on startup. Run after editing the
# grammar (grammar_def.h) or bumping vendor/cpp-peglib (the blob layout is
# peglib-version-specific). Skipping it still runs correctly — get_parser()
# falls back to load_grammar() on hash mismatch — but costs that ~10 ms on every
# startup, silently. `just check-blob` is the gate that catches it.
[group("build")]
gen-blob: _gen-blob-tool
    ./build-dev/gen_grammar_blob include/frontend/grammar_blob.gen.h

# Verify include/frontend/grammar_blob.gen.h is in sync with the grammar (CI gate).
[group("build")]
check-blob: _gen-blob-tool
    ./build-dev/gen_grammar_blob --check include/frontend/grammar_blob.gen.h

# Every built-in method name reaches the differential corpus (tools/difftest).
[group("build")]
[doc("Verify the difftest corpus applies every built-in method name")]
check-difftest-coverage:
    tools/checks/check_difftest_coverage.sh

# Recompute the JIT shape set: the smallest set of test files that still lowers
# every bytecode op, which is what the landing gate's --jit leg sweeps. Run it
# when the check below says the cover no longer holds — a new op, or a test file
# the set named and that moved.
[group("test")]
[doc("Regenerate tools/checks/jit_shape_set.txt (the landing gate's JIT lane)")]
gen-jit-shape-set: dev
    @CULEBRA=./build-dev/culebra tools/checks/gen_jit_shape_set.sh

# What the gate sweeps, held to the numbers in tools/checks/gate_budget.txt.
# The populations are what grows quietly; the per-item costs live in the
# justfile's gate table.
[group("test")]
[doc("Verify the swept populations match tools/checks/gate_budget.txt")]
check-gate-budget:
    tools/checks/check_gate_budget.sh

# Every script release.yml runs, ci.yml runs too — a `v*` tag must not be the
# first execution of anything. Both release failures were that shape.
[group("test")]
[doc("Verify CI exercises every script a release runs")]
check-release-coverage:
    tools/checks/check_release_covered_by_ci.sh

# Every section of the spec that states a rule carries a runnable example, or
# is filed in tools/checks/spec_unpinned_sections.txt. A runnable block is the only
# check that lives in the same file as the rule it pins.
[group("test")]
[doc("Verify docs/language.md sections carry runnable examples (ratchet)")]
check-spec-examples:
    tools/checks/check_spec_examples.sh

# Every namespace function docs/quick-guide.md documents, and every grammar
# keyword, has a durable caller — a tests/*.cul, tests/*.sh or executed
# doctest block. Catches the class of hole Http.put/FS.abspath sat in.
[group("test")]
[doc("Verify every documented Ns.fn and grammar keyword has a durable caller")]
check-api-coverage:
    tools/checks/check_api_coverage.sh

# What a value-type built-in method returns is recorded twice: in the
# reference docs and in CanonSig::return_type, which the compiled lanes read.
# The table stopped being generated, so nothing held the two together.
[group("test")]
[doc("Verify CanonSig::return_type agrees with the reference docs")]
check-canon-return-types:
    tools/checks/check_canon_return_types.sh

# An interrupt is never a program error. A handler that catches CulebraError —
# or std::exception, or `...`, which catch it too — and reports it turns Ctrl+C
# into a failed file/block and runs on, one-shot flag consumed. Written three
# times in this tree, never caught by a test.
[group("test")]
[doc("Verify no run-host handler reports an interrupt as a program error (ratchet)")]
check-interrupt-discipline:
    tools/checks/check_interrupt_discipline.sh

# A script's `throw <value>` is the engine's to end: reported as `uncaught`,
# handed to a `catch`, or made the error a host reads. A `catch (...)` in
# native code takes one too, and has stopped one in the wrong place three
# times.
[group("test")]
[doc("Verify no catch-all stops a script's thrown value unaccounted for (ratchet)")]
check-thrown-value-discipline:
    tools/checks/check_thrown_value_discipline.sh

# No header carries a variable that exists only for its initializer's side
# effect: lld drops the COMDAT and the registration goes missing at run time on
# Windows alone, with no link error to notice.
[group("test")]
[doc("Verify no header roots a registration in an inline variable (ratchet)")]
check-registrar-rooted:
    tools/checks/check_registrar_rooting.sh

# vendor/cpp-vmlib owns the IR's vocabulary now (name_of/from_name); CodeGen
# only re-exports it. A member added upstream reaches scripts the moment the
# submodule bumps -- undocumented, and for a new Tag with no builder and no
# reader at all.
[group("test")]
[doc("Verify every cpp-vmlib IR enum member is documented and reachable from CodeGen")]
check-codegen-enums:
    tools/checks/check_codegen_enum_coverage.sh

# The PE export-table generator, against a fixed nm listing. It runs on no
# other platform, so this is the only place a change to it is exercised before
# Windows CI — where a wrong one is a short .def and a JIT that resolves
# nothing.
[group("test")]
[doc("Verify cmake/gen_pe_exports.cmake emits the expected .def")]
check-pe-exports-gen:
    tools/checks/check_pe_exports_gen.sh

# What the names in include/ claim: `jit` means LLVM, `.gen.h` means generated,
# `.inc.h` means rt.h's body. Each of those drifted before it was checked, and
# the rename that fixed them was reintroduced in three comments by the very
# next rebase — a branch written before the rename, landing after it.
[group("test")]
[doc("Verify header names still mean what they claim (LLVM / generated / fragment)")]
check-header-naming:
    tools/checks/check_header_naming.sh

# Under pipefail a pipe into `grep -q` or `head` answers with its writer's
# SIGPIPE whenever the reader leaves first, which is a matter of timing: the
# codegen-enums check above failed a landing gate that way, on a busy machine.
[group("test")]
[doc("Verify no pipefail script pipes into a reader that can leave early")]
check-pipefail-readers:
    tools/checks/check_pipefail_readers.sh

# `just land` and CI each decide from tools/checks/change_scopes.txt which
# checks a change can affect; ci.yml can only say it as `paths-ignore`, so
# this keeps that copy equal to the table.
[group("test")]
[doc("Verify ci.yml's paths-ignore is the none scope of change_scopes.txt")]
check-change-scopes:
    tools/checks/check_change_scopes.sh

# What a `none` change (tools/checks/change_scopes.txt) can still break: the
# checks that read the whole tree. misc/land.sh runs only this for one.
[private]
check-none-scope: check-header-naming check-pipefail-readers

# `catch IOError` takes an engine error by its kind, and the kinds that work
# as type names are a list (culebra::is_error_kind_name). A kind the sources
# raise and the list lacks is never caught by name, and nothing else says so.
[group("test")]
[doc("Verify every error kind the sources raise by name is a type name")]
check-error-kinds:
    tools/checks/check_error_kinds.sh

# interop/search_splitter.h is what a library outside this repo includes to
# implement a splitter for Search, so its value is that it needs nothing else.
# Every ordinary build has the rest of the tree on the include path and would
# never notice that stopping being true — this compiles it alone.
[group("test")]
[doc("Verify interop/search_splitter.h compiles and runs on its own")]
check-search-splitter:
    tools/checks/check_search_splitter_standalone.sh

# bench-audio-graph compares this checkout with a ref by building the ref's
# own bench, so a version whose bench no longer builds against its audio.h
# could never be compared with again: build it here, unoptimized, and render
# each graph briefly.
[group("test")]
[doc("Verify the Audio.Graph bench builds and renders against this audio.h")]
check-bench-audio-graph:
    tools/bench/audio_graph/run.sh --check

# include/ is ten directories and the directory is the layer, so an include
# either goes down the stack or is one of the three recorded inversions. This
# is the check the directories were for: while the tree was flat, which layer
# a file belonged to was a question only a reader could answer.
[group("test")]
[doc("Verify every include crosses layers in an allowed direction (ratchet)")]
check-layering:
    tools/checks/check_layering.sh

# The executor's kLabels is indexed by the opcode, so a row in the wrong place
# runs the wrong instruction — and a label address is not a constant
# expression, so the table cannot name its own indices and the static_assert
# beside it can only count rows. kNames has the same shape and is read every
# time anyone looks at a --vm-dump, so this holds the one against the other.
[group("test")]
[doc("Verify the executor's dispatch table is in Op order (kLabels == kNames)")]
check-vm-dispatch-table:
    tools/checks/check_vm_dispatch_table.sh

# `drop` / `iter` / `has_next` / `next` are protocol members only when a
# Function is bound there; anything else under those names is data. A probe
# that asks for the key instead treats data as a member — once, a jump through
# a Long payload in the JIT.
[group("test")]
[doc("Verify no probe asks for a well-known key's presence instead of its protocol member (ratchet)")]
check-protocol-member-door:
    tools/checks/check_protocol_member_door.sh

# `==` has one rule (`__eq__`, then `eq`, then structure) and one function that
# answers it. The structural walk behind it once recursed into itself, so the
# rule stopped at the top level: `a == b` held where `[a] == [b]` did not.
# A Function the runtime calls without the caller's count (a method it looked
# up by name, a callback in a user's array) is held for the call: a method
# that replaces its own slot while it runs was otherwise freed under itself.
[group("test")]
[doc("Verify every raw JitClosure* cast is counted in, so a new borrow is looked at (ratchet)")]
check-borrowed-closure-door:
    tools/checks/check_borrowed_closure_door.sh

# A pin is a root, so a program value a native object keeps for its own life
# under one never dies with its holder: an Http.server whose handler captured
# the server kept both. Such a value is the handle's edge (each_value); a pin
# is only for the Runtime's own values and for holds that always end.
[group("test")]
[doc("Verify every GC pin sits in a function named with the kind of hold it is (ratchet)")]
check-gc-pin-door:
    tools/checks/check_gc_pin_door.sh

# What the process puts away before it ends is an exit hook (base/exit_hooks.h),
# run while every static is alive. Sys.exit ends with _Exit, past any
# std::atexit handler, and elsewhere one runs among the statics' destructors.
[group("test")]
[doc("Verify nothing registers a std::atexit handler (exit hooks instead)")]
check-exit-hook-door:
    tools/checks/check_exit_hook_door.sh

# A root — main, an AOT binary's entry, a thread of culebra code — ends the
# process on an exception that is not culebra's, the same way on every engine
# (base/root_guard.h). One without the guard left that to the engine: the
# executor terminated, the JIT fell off the end of its last cleanup pad.
[group("test")]
[doc("Verify every root runs under run_root and other threads run no program (ratchet)")]
check-root-guard:
    tools/checks/check_root_guard.sh

# A stream read to its end goes through read_rest (base/read_rest.h), sized
# and read in one call where it can seek: istreambuf_iterator reads a byte a
# call, some ten times slower than the OS hands a file over.
[group("test")]
[doc("Verify every stream read to its end goes through read_rest, not a byte a call")]
check-read-rest-door:
    tools/checks/check_read_rest_door.sh

# --record-io is a build tool's depfile: a door that opens a file without
# io_record (base/io_record.h) is a dependency the tool never learns.
[group("test")]
[doc("Verify every function that opens a file by its path records it for --record-io")]
check-io-record-door:
    tools/checks/check_io_record_door.sh

[group("test")]
[doc("Verify no borrowed value is held across a call into program code (clang analysis)")]
check-gc-hazard:
    tools/checks/check_gc_hazard.sh

[group("test")]
[doc("Verify nothing compares by structure what `==` compares by its rule (ratchet)")]
check-value-equal-door:
    tools/checks/check_value_equal_door.sh

# `<` has one rule (`__lt__` / `cmp`, then a Tuple pair by pair, then the
# scalars) and one function that answers it. Its last step once had callers of
# its own, so a `sort_by` key and a `min` element were ordered by the scalars
# alone: `a < b` held where sorting by the same pair raised a TypeError.
[group("test")]
[doc("Verify nothing orders by the scalars what `<` orders by its rule (ratchet)")]
check-value-order-door:
    tools/checks/check_value_order_door.sh

# An Object key keeps every byte, a NUL included, so C++ names one with
# JitKeyName and hands the `const char*` C ABI only a literal.
[group("test")]
[doc("Verify C++ names a C-ABI object key only by a literal (ratchet)")]
check-key-name-door:
    tools/checks/check_key_name_door.sh

# A message rebuilds an Object on the receiving heap, and what the Object is
# beyond its entries lives in JitObject's own flags. A flag the rebuild knew
# nothing of was lost without a sound: typed fields took any value, a meta ran
# its own `drop`. Every flag is carried, restored, or left behind on purpose.
[group("test")]
[doc("Verify every JitObject flag is accounted for where a message rebuilds an Object (ratchet)")]
check-object-facts:
    tools/checks/check_object_facts.sh

# A native closure crosses an isolate only as code plus copies of its
# captures, which is right only when those are values of its own. An iterator
# wrapper's captures point into the heap that built it, and a child that
# rebuilt one read the parent's heap and hung.
[group("test")]
[doc("Verify only the listed constructors mark a native closure portable (ratchet)")]
check-portable-closure-door:
    tools/checks/check_portable_closure_door.sh

# A native method's body used to release its own `self` and arguments, each in
# its own way, and most never released the arguments: every call leaked them.
# One entry holds them now, and the bodies borrow; a closure is built only
# where its code is known.
[group("test")]
[doc("Verify closures are built only in the functions that know their code (ratchet)")]
check-native-entry-door:
    tools/checks/check_native_entry_door.sh

# A runner label like ubuntu-latest moves when GitHub says so; when it moved
# to 26.04 every Linux job failed to link, the release workflow's included.
[group("test")]
[doc("Verify every Linux CI and release job names the same Ubuntu (ratchet)")]
check-runner-pins:
    tools/checks/check_runner_pins.sh

# Every cache the workflows keep goes through .github/actions/cache, which saves
# on master only: a ci/ branch's saves served no other branch and evicted
# master's from the 10 GB quota.
[group("test")]
[doc("Verify every workflow cache restores on any ref and saves on master only")]
check-workflow-caches:
    tools/checks/check_workflow_caches.sh

# A key misspelt in misc/prebuilt_llvm.env is not an error to the fetcher: that
# platform just has no prebuilt, and links the -O0 LLVM it was meant to leave.
[group("test")]
[doc("Verify misc/prebuilt_llvm.env names known platforms with all three fields")]
check-prebuilt-llvm-env:
    tools/checks/check_prebuilt_llvm_env.sh
    tools/checks/check_prebuilt_llvm_env_test.sh >/dev/null

# `just land` tests the worktree it rebased: its submodules have to be where
# the rebased commit points, or the vendor/ tested is not the one that lands.
[group("test")]
[doc("Verify misc/rebase_onto_master.sh leaves a rebased worktree's submodules at its gitlinks")]
check-land-rebase:
    tools/checks/check_land_rebase_test.sh

# `just install` skips the build when the note beside build/culebra names HEAD.
[group("test")]
[doc("Verify misc/built_from.sh notes a commit only for a binary built wholly from it")]
check-built-from:
    tools/checks/check_built_from_test.sh

# The Llama namespace is built against one llama.cpp release, and the wrapper
# that drives it is tagged with the release it was tested against.
[group("test")]
[doc("Verify cmake/llama_cpp.cmake and vendor/cpp-llamalib name the same llama.cpp release")]
check-llama-versions:
    tools/checks/check_llama_versions.sh

# The generator and effects transforms re-parse text they built out of a
# body's source, so only the record of each copy leads an error back to where
# it was written. A copy made as a plain string reports the lowering's column.
[group("test")]
[doc("Verify the lowerings copy user source only through anchored MappedSource (ratchet)")]
check-source-anchor-door:
    tools/checks/check_source_anchor_door.sh

# The embedding chapter names headers a host includes, and `doctest` reads
# ```culebra fences only — so a rename broke those examples with nothing to
# say so. This half only resolves the names, which is the half that a rename
# breaks; compiling them is `check-docs-cpp` below.
[group("test")]
[doc("Verify every #include in a docs C++ example resolves (fast half)")]
check-docs-cpp-includes:
    tools/checks/check_docs_cpp.sh --fast

# The rest of it: every docs example that is a complete program compiles with
# the flags deployment.md tells a reader to type. Each block parses the whole
# header set (2-4 GB), so CI runs it (doctest-ubuntu, docs-cpp-macos) and a
# local run takes the machine lock.
[group("docs")]
[doc("Compile the complete C++ examples in docs with the documented flags")]
check-docs-cpp:
    {{lock_cmd}} tools/checks/check_docs_cpp.sh

# Every committed file a generator produces, checked against its source, plus
# the workflow-coverage ratchet. Cheap enough to gate both test recipes:
# well under a second once the grammar-blob tool and the Audio.Graph bench are
# ccache-warm.
[private]
check-generated: check-grammar-sync check-preambles check-blob check-site-version check-site-playground-sync check-difftest-coverage check-gate-budget check-release-coverage check-spec-examples check-api-coverage check-canon-return-types check-registrar-rooted check-pe-exports-gen check-interrupt-discipline check-thrown-value-discipline check-docs-cpp-includes check-header-naming check-pipefail-readers check-change-scopes check-error-kinds check-search-splitter check-bench-audio-graph check-layering check-codegen-enums check-vm-dispatch-table check-protocol-member-door check-borrowed-closure-door check-gc-pin-door check-exit-hook-door check-root-guard check-read-rest-door check-io-record-door check-value-equal-door check-value-order-door check-key-name-door check-source-anchor-door check-object-facts check-portable-closure-door check-native-entry-door check-runner-pins check-workflow-caches check-llama-versions check-prebuilt-llvm-env check-land-rebase check-built-from

# The slim download (CULEBRA_SLIM: the VM alone, no LLVM, window, 3D, audio,
# Webview or Llama), built as a release is (-O3, LTO). Its own dir: the JIT
# define flips every ccache key, so it shares nothing with `build/`.
[doc("Build the slim driver as released (CULEBRA_SLIM=ON)")]
[group("build")]
build-slim:
    mkdir -p build-slim
    cd build-slim && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_SLIM=ON .. > /dev/null
    cd build-slim && {{lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

[doc("Run the slim driver over the VM corpus and the REPL")]
[group("test")]
test-slim: build-slim
    {{nice_cmd}} misc/test_vm_only.sh ./build-slim/culebra

# The same configuration without LTO: the fast compile gate for the driver's
# CULEBRA_JIT_ENABLED #ifdefs (main.cc is the one TU that has them).
[doc("Compile the slim driver without LTO (the no-LLVM compile gate)")]
[group("build")]
build-no-jit:
    mkdir -p build-no-jit
    cd build-no-jit && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_SLIM=ON -DCULEBRA_LTO=OFF .. > /dev/null
    cd build-no-jit && {{lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

[doc("Run the no-LTO slim driver over the VM corpus and the REPL")]
[group("test")]
test-no-jit: build-no-jit
    {{nice_cmd}} misc/test_vm_only.sh ./build-no-jit/culebra

# Same Release + JIT shape as `just dev`, minus -DNDEBUG, so the tree's asserts
# actually execute. Every other lane is Release, so without this one NO build
# ever runs an assert — rt_slab.h's cross-allocator free guard sat dead while
# exactly that corruption shipped. -O1 keeps rebuilds in inner-loop range; its
# own build-assert/ dir keeps the NDEBUG flag flip out of the other lanes'
# ccache keys, which also means this lane is always ccache-cold on first use.
# CI's linux-assert job runs it on every push.
[group("build")]
build-assert *extra:
    mkdir -p build-assert
    cd build-assert && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON -DCULEBRA_LTO=OFF -DCULEBRA_DEV_NO_RT=ON -DCMAKE_CXX_FLAGS_RELEASE="-O1" {{extra}} .. > /dev/null
    cd build-assert && {{lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

# The Scene render lane's build. Scene follows the Canvas window's default, so
# a plain `just build` carries it too; this spells it ON so a
# CULEBRA_CANVAS_WINDOW_DEFAULT=OFF in the environment cannot silently take it
# away, keeps LTO off (the render probe does not need the release link) and
# the AOT archives (no DEV_NO_RT): misc/aot_axes/probe_scene_aot_link.sh needs
# the force-load. Its own build dir for build-assert's reason — the option is a
# target-wide define, so every TU's command line differs and sharing a dir
# would evict the other lanes' ccache. The `culebra` target alone — this lane
# runs the probes, never ctest.
[doc("Build for the Scene render lane: Scene ON, LTO off, AOT archives kept")]
[group("build")]
build-scene *extra:
    mkdir -p build-scene
    cd build-scene && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON -DCULEBRA_LTO=OFF -DCULEBRA_ENABLE_SCENE=ON {{extra}} .. > /dev/null
    cd build-scene && {{lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

# The dev build with the Llama namespace: llama.cpp is built (once, into the
# deps cache) and linked in. Its own dir for build-scene's reason: the option is
# a target-wide define, so every TU's command line differs from `just dev`'s.
# The `culebra` target alone. The first run downloads the llama.cpp release
# archive and compiles it, a few minutes; later runs find it in the cache.
[doc("Dev build with the Llama namespace on (downloads and builds llama.cpp once)")]
[group("build")]
dev-llama *extra:
    mkdir -p build-dev-llama
    cd build-dev-llama && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON -DCULEBRA_LTO=OFF -DCULEBRA_DEV_NO_RT=ON -DCULEBRA_DEV_O1=ON -DCULEBRA_ENABLE_LLAMA=ON {{extra}} .. > /dev/null
    cd build-dev-llama && {{dev_lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

# Install the Release binary (`just build`) into PREFIX/bin, with sudo only when
# that directory isn't already writable. PREFIX is positional: a system-wide
# install is `just install /usr/local` (on macOS /usr/bin is read-only even for
# root, SIP).
# The AOT runtime archives are embedded in the binary, so it needs nothing else
# to run scripts or to `culebra build`. Only `Dir.embedded` and `culebra wrap` read
# a source checkout — from the path baked in at build time, or $CULEBRA_HOME
# (include/base/source_dir.h) — so keep this tree, or point CULEBRA_HOME at one.
[doc("Install the Release binary into PREFIX/bin (default ~/.local, sudo only if needed).")]
[group("build")]
install PREFIX=install_prefix: _build-unless-current (install-bin 'build/culebra' 'culebra' PREFIX)

# `just build`, unless build/culebra is already this clean tree's HEAD: with
# nothing to compile, an install does not wait for the heavy-lane lock.
[private]
_build-unless-current:
    misc/built_from.sh current || just build

# The Kauai command line (kauai/cli/main.cul), compiled ahead of time into one
# binary. The sound packages are compiled in and it reads no module at run time,
# so what it makes needs no culebra. Only this build reads the source checkout
# (`Dir.embedded` bakes the packages' data in).
[doc("Build the Kauai command line into build/kauai (one binary; running it needs no culebra).")]
[group("build")]
kauai-build: build
    build/culebra build kauai/cli/main.cul -o build/kauai

[doc("Install the Kauai command line into PREFIX/bin (default ~/.local, sudo only if needed).")]
[group("build")]
kauai-install PREFIX=install_prefix: kauai-build (install-bin 'build/kauai' 'kauai' PREFIX)

# Copy the built binary SRC to PREFIX/bin/NAME, with sudo only when that
# directory isn't already writable.
[private]
install-bin SRC NAME PREFIX:
    #!/usr/bin/env bash
    set -euo pipefail
    dest="{{PREFIX}}/bin"
    # Writability of the nearest existing ancestor: PREFIX itself may not exist
    # yet (`PREFIX=~/.local` on a fresh account creates two levels).
    probe="$dest"
    while [[ ! -e "$probe" ]]; do probe="$(dirname "$probe")"; done
    sudo=""
    [[ -w "$probe" ]] || sudo=sudo
    $sudo mkdir -p "$dest"
    # -s: the same ~9 MB of global symbols the release archive drops
    # (misc/package_release.sh), for the same reason.
    $sudo install -m 755 -s {{SRC}} "$dest/{{NAME}}"
    echo "installed -> $dest/{{NAME}}"
    case ":${PATH}:" in *":$dest:"*) ;;
      *) echo "note: $dest is not on your PATH" >&2 ;;
    esac

# Instrumented build for `just coverage`. -O0 and no inlining, so every helper
# in the shared headers keeps a body of its own to be counted; no LTO, and no
# --gc-sections (see CULEBRA_COVERAGE in CMakeLists.txt). Its own build dir, and
# nothing in it is cacheable anyway — the flags are unique to this config.
[group("test")]
coverage-build *extra:
    mkdir -p build-cov
    cd build-cov && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON \
        -DCULEBRA_DEV_NO_RT=ON -DCULEBRA_COVERAGE=ON {{extra}} .. > /dev/null
    cd build-cov && {{lock_cmd}} {{nice_cmd}} make -j{{build_jobs}} culebra

# Which of the surface the two compiled engines share does only the generated
# corpus reach? Runs the durable suites, then the corpus, on the instrumented
# binary and prints the difference function by function (docs/internals/vm.md
# §10.4). Not part of `just test`: a measurement, not a gate.
[doc("Rank the shared-engine functions only the generated corpus reaches")]
[group("test")]
coverage: coverage-build
    tools/coverage/run.sh
    # Written first, then shown: a pipe would swallow the report's exit status.
    tools/coverage/report.py build-cov/profile > build-cov/corpus_only.txt
    @head -12 build-cov/corpus_only.txt
    @echo "coverage: full list in build-cov/corpus_only.txt"

# Build with ASan+UBSan (no-LTO Release) and run what the collector is most
# likely to get wrong on it: the embedding smokes, the vm/jit sweep of every
# test file, and the gc-stress sweep (a collection at every allocation, on
# both lanes). CULEBRA_SLAB_PASSTHROUGH=1 hands every slab block to malloc, so
# ASan sees an object read after it is freed, not only what the object keeps
# from malloc (docs/internals/memory.md). This watches what check-gc-hazard
# cannot read: the executor, and the runtime as JIT code calls it; the JIT's
# own code is not instrumented. Its two parts run one after the other here and
# side by side in CI, as linux-asan's two jobs: the smokes' executable is a
# long build that needs nothing of culebra's.
#
# The conservative stack scanner (scan_range, rt/gc.h) is exempted from ASan
# via no_sanitize("address") and reads the real stack only, so ASan's fake
# stack for use-after-return must stay off: a root kept there would be missed
# and its object freed. A runtime option cannot promise that (it is on by
# default on Linux), so CMakeLists.txt compiles the mode out, and the recipe
# fails if any instrumented function still calls into the fake stack.
# Leaks have gates of their own. Linux raises the main thread's stack (macOS
# links 16 MB): the 1000-frame recursion tests use 6.6 MB uninstrumented, and
# ASan's redzones widen every frame. The smokes run first and both parts run
# before the recipe fails, so a red sweep cannot hide what the smokes found.
# LDFLAGS joins the sanitizer's link flags (CI passes mold).
# Manual poisoning is off: an LLVM ADT a culebra file instantiates (the
# BumpPtrAllocator inside EquivalenceClasses) is compiled with ASan's
# annotations, the linker keeps that copy for the uninstrumented libLLVM too,
# and LLVMContext's own allocations then land on slabs nothing unpoisons.
# culebra poisons nothing itself.
[doc("ASan+UBSan build, then the embedding smokes, the vm/jit sweep and gc-stress on it, with slab passthrough")]
[group("test")]
asan *LDFLAGS:
    #!/usr/bin/env bash
    # An interrupted part exits as a red one does: without this the other starts.
    trap 'exit 130' INT TERM
    fail=0
    just asan-part smokes {{LDFLAGS}} || fail=1
    just asan-part sweeps {{LDFLAGS}} || fail=1
    exit "$fail"

[doc("One part of `just asan`, built and run alone: smokes, or sweeps (vm/jit and gc-stress)")]
[group("test")]
asan-part PART *LDFLAGS:
    @{{lock_cmd}} just _asan "{{PART}}" {{LDFLAGS}}

[private]
_asan PART *LDFLAGS:
    #!/usr/bin/env bash
    set -euo pipefail
    case "{{PART}}" in
        smokes) target=smoke_suite ;;
        sweeps) target=culebra ;;
        *) echo "asan: no part named {{PART}} (smokes, sweeps)" >&2; exit 2 ;;
    esac
    bin=build-asan/$target
    export ASAN_OPTIONS=detect_leaks=0:allow_user_poisoning=0
    export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
    san="-fsanitize=address,undefined"
    mkdir -p build-asan
    ( cd build-asan && cmake -DCMAKE_BUILD_TYPE=Release -DCULEBRA_ENABLE_JIT=ON \
        -DCULEBRA_LTO=OFF -DCULEBRA_DEV_NO_RT=ON \
        -DCMAKE_CXX_FLAGS="$san -fno-omit-frame-pointer" \
        -DCMAKE_EXE_LINKER_FLAGS="$san {{LDFLAGS}}" .. > /dev/null \
      && {{nice_cmd}} make -j{{build_jobs}} "$target" )
    # Without this the recipe goes green while proving nothing.
    for sym in __asan_report_load8 __ubsan_handle_; do
        grep -qa "$sym" "$bin" \
            || { echo "asan: $bin is not instrumented ($sym missing)" >&2; exit 1; }
    done
    # The symbols the binary takes from the runtime, not a grep of its bytes:
    # the LLVM linked in for the JIT carries these names as strings of its own.
    # A runtime linked in statically imports nothing, so it is refused.
    imports=$(nm -u "$bin")
    grep -q __asan_init <<< "$imports" \
        || { echo "asan: $bin links the ASan runtime in, so its imports cannot show the fake stack's calls; link the shared runtime (clang: just asan -shared-libasan)" >&2; exit 1; }
    if grep __asan_stack_malloc_ <<< "$imports" >&2; then
        echo "asan: $bin keeps locals on ASan's fake stack (the calls above), which the stack scan cannot see" >&2
        exit 1
    fi
    echo "asan: $bin imports the ASan runtime and none of its fake stack"
    if [[ "$(uname -s)" == Linux ]]; then ulimit -s 65536; fi
    export CULEBRA_SLAB_PASSTHROUGH=1
    # It asks for sizes no machine has and expects bad_alloc; ASan's operator
    # new reports the allocation and stops instead of throwing.
    export CULEBRA_SWEEP_SKIP=tests/test_size_too_large.cul
    # The usual per-file limits times what ASan costs each sweep: on CI the
    # vm/jit sweep took 2.5x its ci-gc time and gc-stress 5.5x (2026-11-16).
    export CULEBRA_TEST_TIMEOUT="${CULEBRA_TEST_TIMEOUT:-1800}"
    export CULEBRA_JIT_FILE_BUDGET_MS="${CULEBRA_JIT_FILE_BUDGET_MS:-180000}"
    export CULEBRA_GC_STRESS_FILE_BUDGET_MS="${CULEBRA_GC_STRESS_FILE_BUDGET_MS:-720000}"
    jobs="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu)}"
    if [[ "{{PART}}" == smokes ]]; then
        ( cd build-asan && {{nice_cmd}} ctest -R '_smoke$' --no-tests=error \
            --output-on-failure --timeout "$CULEBRA_TEST_TIMEOUT" -j "$jobs" )
    else
        # "full|vm/jit" spans a row's function and label: the every-file sweep alone.
        BIN="./$bin" just _run-tests "only:full|vm/jit run_gc_stress"
    fi
    echo "asan OK ({{PART}}: clean under ASan+UBSan, slab passthrough)"

# Remove every temporary file: the build directories, an instrument's work folder,
# scratch, editor config and caches (all regenerable). What .gitignore leaves out
# that a person put there (local settings, private notes) stays: it is listed, with
# its reason, in tools/checks/clean_keeps.txt, and check_clean_covers_ignored.sh
# fails until each ignored pattern is either removed here or listed there.
[group("build")]
clean:
    rm -rf build*/ raylib_ext_build
    rm -rf Makefile CMakeFiles CMakeCache.txt
    rm -rf .cache-ccache .zed .vscode .vimspector.json misc/*/.zed
    rm -rf tmp scratchpad kauai/sounds/*/work
    rm -rf culebra-wrapped webview-culebra webview-app visits.db examples/webview/visits.db examples/games/retro-run/retro-run
    find . \( -path ./vendor -o -path ./.claude \) -prune -o -type d -name __pycache__ -prune -exec rm -rf {} +
    find . \( -path ./vendor -o -path ./.claude \) -prune -o -type f -name '*.pyc' -exec rm -f {} +

# Regenerate misc/culebra.peg + the Vim/VSCode AUTO-KEYWORDS from include/frontend/parser.h
[group("build")]
sync-grammar:
    misc/sync_grammar.sh

# Verify misc/culebra.peg + the Vim/VSCode AUTO-KEYWORDS are in sync (CI gate)
[group("build")]
check-grammar-sync:
    misc/sync_grammar.sh --check

# Regenerate include/stdlib/preambles.gen.h from src/preambles/*.cul
[group("build")]
gen-preambles:
    misc/gen_preambles.sh

# Verify stdlib_preambles.gen.h is in sync with src/preambles/*.cul (CI gate)
[group("build")]
check-preambles:
    misc/gen_preambles.sh --check

# Run the test suite. BACKEND selects what to run:
#   all     (default) — vm vs JIT diff + AOT vs JIT diff + C++
#                       embedding smoke. Run before every commit.
#   jit               — every tests/*.cul on the LLVM ORC JIT.
#   aot               — every tests/*.cul through `culebra build`,
#                       assert stdout matches `--jit`.
#   embed             — C++ ctest (mt_smoke, mi_smoke, define_smoke).
#   wrap              — `culebra wrap` end-to-end (rebuilds the tree).
# The single-backend modes are for focused debugging.
[doc("Full gate (no-LTO gate build). BACKEND=all|fast|jit|aot|embed|isolate|wrap (default: all). JOBS=N controls parallelism (default: CPU cores). CULEBRA_TEST_SKIP_HEAVY=1 skips difftest + gc-stress + AOT and sweeps the JIT lane over the op cover (set on the slow macOS CI runner); CULEBRA_TEST_WRAP=1 adds the wrap lane (CI runs it as its own lane instead).")]
[group("test")]
test BACKEND='all': check-generated build-gate
    @BIN=./build-gate/culebra {{lock_cmd}} just _run-tests {{BACKEND}}

# The tier below test-dev: the source and IR ratchets plus the whole assertion
# corpus on the executor, and nothing that compiles the corpus through
# LLVM. Cheap enough to run on every save, and it answers the question most
# edits raise — did I break what the tree already asserts. `just test-dev` is
# the gate for landing, `just test` for pushing.
[doc("Edit-by-edit checks vs build-dev/: source + IR ratchets and the assertion corpus")]
[group("test")]
check: dev
    @BIN=./build-dev/culebra just _run-tests check

# The phases a change is about, by name, while it is being written: each word
# selects the gate table's rows whose function or label contains it (`just
# phase scope` runs the scope agreement, `just phase vm_cases sweep` three
# rows). `just land` still runs the whole landing gate.
[doc("Run the gate phases whose name contains one of WORDS, vs build-dev/")]
[group("test")]
phase +WORDS: dev
    @BIN=./build-dev/culebra just _run-tests "only:{{WORDS}}"

# Fast inner-loop tests against the no-LTO build-dev/ binary (`just dev`).
# The landing gate: `just land` runs it and nothing else before fast-forwarding
# master, so it carries the phases whose absence has let a break through — the
# CLI half of ctest (twice) and the -O0 / faststart codegen axis (three times)
# — while the axes that sweep the whole corpus a second time under a GC or
# refcount setting run in `just test` and CI.
# check-generated runs ahead of the build: `just land` runs this recipe as its
# only gate before fast-forwarding master, so a stale generated file would
# otherwise reach master with only CI left to notice. The quick-guide index is
# generated too, but its check parses the reference with culebra itself, so it
# runs after the build instead of inside check-generated (0.7s; a stale index
# reached master without it).
[doc("Fast inner-loop tests vs build-dev/ (no LTO). BACKEND=fast|jit|isolate (default: fast).")]
[group("test")]
test-dev BACKEND='fast': check-generated dev
    @BIN=./build-dev/culebra just _check-quick-guide
    @BIN=./build-dev/culebra just _doctest
    @BIN=./build-dev/culebra CULEBRA_TEST_SKIP_HEAVY=1 just _run-tests {{BACKEND}}

# The same sweep as test-dev against the assert-enabled binary (`just
# build-assert`). Not part of `just test`; Ubuntu CI runs it as linux-assert.
[doc("Tests vs an assert-enabled build (no NDEBUG). BACKEND=fast|jit|isolate (default: fast).")]
[group("test")]
test-assert BACKEND='fast': build-assert
    @BIN=./build-assert/culebra CULEBRA_TEST_SKIP_HEAVY=1 just _run-tests {{BACKEND}}

# Land BRANCH onto local master: rebase, rebuild + test-dev, then fast-forward
# merge (misc/land.sh), retrying the rebase if master moves again before the
# merge lands. Runs under its own machine-wide lock — a different lock file
# than build/build-gate/test's, so landing one branch doesn't queue behind
# someone else's unrelated gate, and the lock path lives under the shared .git
# dir rather than TMPDIR so every session's `just land` contends for the same
# file regardless of its own TMPDIR.
[doc("Land BRANCH onto local master: rebase + test-dev + ff-only merge, retried if master moves mid-test")]
[group("land")]
land BRANCH:
    {{lock_cmd}} --lock "$(git rev-parse --git-common-dir)/culebra-land.lock" \
        --wait-msg "waiting: another culebra session is landing onto master…" \
        misc/land.sh {{BRANCH}}

[private]
_run-tests BACKEND:
    #!/usr/bin/env bash
    set -euo pipefail
    shopt -s nullglob

    # Parallelism for per-file test loops. Default = physical cores;
    # tests are CPU-bound (culebra startup + JIT compile), so this
    # scales near-linearly. Set JOBS=1 to recover the old serial
    # behavior when debugging.
    JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)}"

    # Portable per-invocation timeout. A stalled CI runner (GitHub's scarce
    # macOS VMs occasionally freeze a process mid-test) should fail the phase
    # fast — naming the offending file — instead of hanging the job for 30 min
    # until it's force-cancelled. `cul` wraps every culebra invocation; ctest
    # carries its own --timeout, and the difftest batch is wrapped at its phase.
    # macOS lacks `timeout`; CI brew-installs coreutils for `gtimeout`. If
    # neither exists (a bare local run) we fall through with no limit so dev
    # never breaks on a missing dep.
    TIMEOUT_BIN=""
    if command -v timeout >/dev/null 2>&1; then TIMEOUT_BIN=timeout
    elif command -v gtimeout >/dev/null 2>&1; then TIMEOUT_BIN=gtimeout; fi
    CULEBRA_TEST_TIMEOUT="${CULEBRA_TEST_TIMEOUT:-300}"
    # Which culebra to test. Defaults to the full LTO `just build` output;
    # `test-dev` overrides it to the no-LTO build-dev/ binary for fast inner
    # loops. AOT/embed phases derive their paths from BIN's build dir.
    BIN="${BIN:-./build/culebra}"
    cul() { {{nice_cmd}} ${TIMEOUT_BIN:+$TIMEOUT_BIN "$CULEBRA_TEST_TIMEOUT"} "$BIN" "$@"; }
    export -f cul
    export BIN TIMEOUT_BIN CULEBRA_TEST_TIMEOUT

    # The call area's rule (include/jit/call_area_rule.h) on every program a
    # phase lowers, as lowered and as optimized, whichever phase and engine
    # lowers it (the sweeps, gc-stress, the codegen axis, AOT, embed, the
    # examples); a breach aborts the run that hit it. A release binary checks
    # only when the variable is set, so the gate proves it took: a binary that
    # lost the checker, or a gate that lost this export, stops here.
    export CULEBRA_JIT_CHECK_CALL_AREA=1
    bash tools/checks/check_call_area_live.sh "$BIN"

    # The test files a caller leaves out of the vm/jit and gc-stress sweeps
    # (CULEBRA_SWEEP_SKIP, space-separated paths), for a build the file cannot
    # run on: `just asan` names one, with its reason.
    unskipped() {
        local f
        while read -r f; do
            if [[ " ${CULEBRA_SWEEP_SKIP:-} " == *" $f "* ]]; then
                echo "skipped (CULEBRA_SWEEP_SKIP): $f" >&2
            else
                printf '%s\n' "$f"
            fi
        done
    }

    # Per-recipe scratch dir for parallel job artifacts (per-file
    # stdout/stderr, .fail markers). Cleaned on exit.
    job_dir="${TMPDIR:-/tmp}/culebra-test-$$"
    rm -rf "$job_dir" && mkdir -p "$job_dir"
    trap 'rm -rf "$job_dir"' EXIT

    # One JIT object cache for the run. The phases that put a file through
    # --jit more than once — the vm/jit sweep and then gc-stress's two legs,
    # vm_cases' three GC modes — compile it once and link that object after:
    # the collector's settings change how the code runs, not what it is, and
    # tests/jit_cache_test.sh holds a hit to the run a cold start gives. 87%
    # of gc-stress's CPU was the same two compiles over again.
    #
    # The cache is kept from run to run, beside ccache's and shared by every
    # worktree (misc/gate_jit_cache.sh decides where), so the next run, of
    # this build or a later one, compiles only what changed.
    source misc/gate_jit_cache.sh "$job_dir/jit-cache"
    cul_cached() { CULEBRA_JIT_CACHE="$jit_cache" cul "$@"; }
    export -f cul_cached
    export jit_cache

    # Print stderr for every .fail marker in a job dir; 1 if any exist.
    # Independent of what the items were, so every parallel phase uses it.
    collect_failures() {
        local d="$1" label="$2" fail name
        local fails=("$d"/*.fail)
        (( ${#fails[@]} > 0 )) || return 0
        echo "test $label FAIL: ${#fails[@]} item(s):" >&2
        for fail in "${fails[@]}"; do
            name=$(basename "$fail" .fail)
            echo "--- $name ---" >&2
            [[ -s "$d/$name.err" ]] && cat "$d/$name.err" >&2
        done
        return 1
    }

    # Replay per-file stdout in tests/*.cul order so output is stable
    # regardless of completion order, then report failures.
    collect_results() {
        local d="$1" label="$2"
        for f in tests/*.cul; do
            name=$(basename "$f" .cul)
            [[ -s "$d/$name.out" ]] && cat "$d/$name.out"
        done
        collect_failures "$d" "$label"
    }

    run_jit() {
        local d="$job_dir/jit"
        mkdir -p "$d"
        printf '%s\n' tests/*.cul | xargs -n1 -P "$JOBS" -I '{}' bash -c '
            f="$1"; d="$2"
            name=$(basename "$f" .cul)
            if ! cul --jit "$f" > "$d/$name.out" 2> "$d/$name.err"; then
                touch "$d/$name.fail"
            fi
        ' _ '{}' "$d"
        collect_results "$d" "jit"
    }

    # The files this lane sweeps. SCOPE=full is the corpus; SCOPE=shape is the
    # op cover (tools/checks/jit_shape_set.txt) plus whatever test files the
    # branch touches, which is what the landing gate runs, and CI's macOS job
    # in place of the full sweep it skips as heavy: the corpus costs 610
    # CPU seconds on the --jit leg against 17 on the --vm leg — LLVM, not
    # execution — and the cover buys 147 of the 151 ops back for 71 of those
    # 610. The full sweep runs in `just test` and in CI's ci-gc on every
    # push, so a shape the cover misses is caught there rather than never.
    diff_vm_jit_files() {
        [[ "${1:-full}" == shape ]] || { printf '%s\n' tests/*.cul; return; }
        grep '^tests/' tools/checks/jit_shape_set.txt
        # Anything the branch changed, committed or not: the file you are
        # working on is the one the cover has no way to know about. A file the
        # branch deleted is not there to run (--diff-filter=d). Each probe is
        # optional — outside a repository, or on a checkout with no master,
        # the cover alone is still a valid lane.
        local base
        git diff --name-only --diff-filter=d HEAD -- tests 2>/dev/null || true
        if base=$(git merge-base HEAD master 2>/dev/null); then
            git diff --name-only --diff-filter=d "$base" -- tests 2>/dev/null || true
        fi
        git ls-files --others --exclude-standard -- tests 2>/dev/null || true
    }

    run_diff_vm_jit() {
        local d="$job_dir/diff" scope="${1:-full}" files
        mkdir -p "$d"
        files=$(diff_vm_jit_files "$scope" | grep -E '^tests/[^/]+\.cul$' | sort -u | unskipped)
        [[ -n "$files" ]] || { echo "test (vm vs jit): no file selected" >&2; exit 1; }
        printf '%s\n' $files | xargs -n1 -P "$JOBS" -I '{}' bash -c '
            f="$1"; d="$2"
            name=$(basename "$f" .cul)
            # The executor is the reference lane (the default engine; the
            # tree-walker oracle seat retired in B7-c — behavior intent is
            # answered by suite assertions and the release-diff gate). A nonzero exit is a failure in its own right: reading
            # only stdout let an uncaught throw — and a SEGV — pass as
            # "equal" whenever the file printed nothing.
            out_vm=$(cul --vm "$f" 2> "$d/$name.vm.err"); rc_vm=$?
            if [[ "$rc_vm" -ne 0 ]]; then
                { echo "--vm failed for $f (rc=$rc_vm):"; \
                  cat "$d/$name.vm.err"; } > "$d/$name.err"
                touch "$d/$name.fail"; exit 0
            fi
            # Timed separately from the vm run above: --jit compile time is
            # what check_jit_file_budget below ratchets, and folding the vm
            # run in would blur a slow file into the same number as a slow
            # backend mismatch. CPU time (user+sys), not wall: the file runs
            # inside the JOBS-way sweep, and its wall there is whatever else
            # the machine is doing — a gate in a second session doubles it.
            { TIMEFORMAT="%U %S"; time out_jit=$(cul_cached --jit "$f" 2> "$d/$name.jit.err"); } 2> "$d/$name.jitcpu"; rc_jit=$?
            if [[ "$rc_jit" -ne 0 ]]; then
                { echo "--jit failed for $f (rc=$rc_jit):"; \
                  cat "$d/$name.jit.err"; } > "$d/$name.err"
                touch "$d/$name.fail"; exit 0
            fi
            if [[ "$out_vm" != "$out_jit" ]]; then
                {
                    echo "--vm and --jit outputs differ for $f:"
                    diff <(printf "%s" "$out_vm") <(printf "%s" "$out_jit") || true
                } > "$d/$name.err"
                touch "$d/$name.fail"
                exit 0
            fi
        ' _ '{}' "$d"
        if ! collect_results "$d" "(vm vs jit)"; then
            echo "test (vm vs jit) FAIL" >&2
            exit 1
        fi
        printf 'test (vm vs jit) OK (%s scope, %s files)\n' "$scope" \
            "$(printf '%s\n' $files | wc -l | tr -d ' ')"
        check_jit_file_budget "$d"
    }

    # The subset the shape scope sweeps is only worth trusting while it still
    # covers every op the executor implements.
    run_jit_shape_set() {
        {{nice_cmd}} bash tools/checks/check_jit_shape_set.sh "$BIN" || exit 1
    }

    # A `# doctest: skip` is justified by the block not running, or by the
    # reason it gives. Nothing else — a skip over a block that runs is an
    # example nobody executes, which is how a documented form that had stopped
    # working stayed documented twice.
    run_doctest_skips() {
        {{nice_cmd}} bash tools/checks/check_doctest_skips.sh "$BIN" || exit 1
    }

    # The sweep's wall clock is bounded by its slowest single file (they run
    # in parallel), and that slowest file is always a `--jit` compile — LLVM's
    # optimization cost grows superlinearly (~N^1.9) with a flat script's
    # single-function size, so ordinary incremental growth compounds into a
    # sudden outlier rather than a gradual one (see the test_iter/test_effects
    # split of 2026-07-31 and the test_tensor split of 2026-09-02, then their
    # own regrowth past the same line five and two weeks later). No prior
    # commit made either file slow on its own; each crossed a threshold that
    # nothing was watching.
    #
    # This times the file inside the same JOBS-way parallel run the sweep
    # always uses, deliberately — that contention is real (measured 2.5-3x
    # over an idle run on this box) and is what a regressed file actually
    # costs the gate. It reads the compile's CPU time, not its wall: with the
    # sweep alone on the machine the two agree (every job is on a core the
    # whole time, and the 2.5-3x is SMT and turbo, which CPU time counts too
    # — a file that idles at 12.5 s measures 45 s either way), but a gate
    # running in a second worktree doubles the wall and leaves the CPU time
    # where it was — that was the 2026-09-10 failure, a 61 s wall on a file
    # that had not changed since August. CULEBRA_JIT_FILE_BUDGET_MS overrides
    # the ceiling; the default sits above every file's measured time on this
    # machine (worst observed 45s) with headroom for slower/noisier CI
    # runners, while a return to the 2026-07/09 incidents (which idle at
    # 35-64s, i.e. well over 100s under this same contention) still trips it.
    check_jit_file_budget() {
        check_cpu_budget "$1" jitcpu "${CULEBRA_JIT_FILE_BUDGET_MS:-60000}" "(vm vs jit)" \
            "tests/*.cul --jit compile CPU time" \
            "split the file at section boundaries (see tests/test_tensor_ops.cul's header for the pattern); a flat script compiles as one JIT function, whose optimization cost grows superlinearly with size."
    }

    # Fail on any timing over budget_ms among the TIMEFORMAT="%U %S" files a
    # sweep left as <dir>/<name>[.<lane>].<ext>, each reported as
    # tests/<name>.cul (<lane>).
    check_cpu_budget() {
        local d="$1" ext="$2" budget_ms="$3" label="$4" what="$5" hint="$6"
        local f stem shown u s ms over=()
        for f in "$d"/*."$ext"; do
            [[ -e "$f" ]] || continue
            stem=${f##*/}
            stem=${stem%."$ext"}
            shown="tests/${stem%%.*}.cul"
            [[ "$stem" == *.* ]] && shown+=" (${stem#*.})"
            # bash's TIMEFORMAT "%U %S": seconds with three decimals each.
            # Anything else means the line never arrived intact — seen twice on
            # 2026-09-12, once under a load of 84 and once under 5, cause not
            # yet found. Parsing it regardless turned the gate into a bash
            # arithmetic error ("10#: invalid integer constant") that said
            # nothing about which file or what was in it, and took the whole
            # run down with it. Say what was there and carry on: a timing
            # that cannot be read is a measurement lost, not a budget broken,
            # and the next occurrence leaves evidence.
            read -r u s < "$f" || true
            if [[ ! "$u" =~ ^[0-9]+\.[0-9]{3}$ || ! "$s" =~ ^[0-9]+\.[0-9]{3}$ ]]; then
                echo "test $label WARN: unreadable timing for $shown, not measured against the budget" >&2
                echo "  $f held: $(head -c 200 "$f" | tr '\n' '|')" >&2
                continue
            fi
            ms=$(( 10#${u%.*} * 1000 + 10#${u#*.} + 10#${s%.*} * 1000 + 10#${s#*.} ))
            (( ms > budget_ms )) && over+=("$ms $shown")
        done
        (( ${#over[@]} == 0 )) && return 0
        echo "test $label FAIL: $what exceeds ${budget_ms}ms:" >&2
        printf '%s\n' "${over[@]}" | sort -rn | while read -r ms shown; do
            echo "  ${ms}ms  $shown" >&2
        done
        echo "$hint" >&2
        exit 1
    }

    # Guard the non-default JIT codegen paths (--jit -O0 = unoptimized IR over
    # the default optimizing backend, --jit-faststart = neither optimizer)
    # against the malformed-Value class of bug that O2 silently legalizes but
    # those paths abort or miscompile on (see
    # tests/test_forin_codegen.cul). Behavior must equal --vm on every
    # backend. Cheap: a handful of codegen-sensitive files, not the corpus.
    # The file list lives in tools/checks/codegen_sensitive.txt, which the JIT
    # shape set seeds itself from too — one list, so a shape the codegen lanes
    # were given cannot go missing from the landing gate's sweep.
    codegen_files="$(grep -v "^#" tools/checks/codegen_sensitive.txt | grep . | tr "\n" " ")"
    run_codegen_backends() {
        local d="$job_dir/codegen"
        mkdir -p "$d"
        for flags in "--jit -O0" "--jit-faststart"; do
            printf "%s $flags\n" $codegen_files
        done | xargs -P "$JOBS" -I '{}' bash -c '
            f=${1%% *}; flags=${1#* }; d="$2"
            name=$(basename "$f" .cul).${flags// /}
            # Both sides capture stderr. Comparing a stderr-inclusive run
            # against a stderr-free one makes anything the wrapper writes there
            # (nice reporting it cannot setpriority, say) read as a codegen
            # mismatch on every file; and stderr is half of what lane
            # symmetry is about, so it belongs in the comparison anyway.
            ref=$(cul --vm "$f" 2>&1) || {
                echo "--vm failed: $f" > "$d/$name.err"; touch "$d/$name.fail"; exit 0
            }
            got=$(cul_cached $flags "$f" 2>&1) || {
                echo "FAIL ($flags aborted): $f" > "$d/$name.err"
                touch "$d/$name.fail"; exit 0
            }
            if [[ "$got" != "$ref" ]]; then
                {
                    echo "FAIL ($flags != --vm): $f"
                    diff <(printf "%s" "$ref") <(printf "%s" "$got") || true
                } > "$d/$name.err"
                touch "$d/$name.fail"
            fi
        ' _ '{}' "$d"
        collect_failures "$d" "(codegen backends)" || exit 1
        echo "test (codegen backends: -O0, fast) OK"
    }

    run_aot_hygiene() {
        local out_dir="${TMPDIR:-/tmp}/culebra-aot-test"
        rm -rf "$out_dir" && mkdir -p "$out_dir"
        local d="$job_dir/aot"
        mkdir -p "$d"
        # `culebra build` bakes Dir.embedded with its own LLVM, so it needs no
        # source checkout: a released binary, whose build path is on another
        # machine, has none. A missing one must not stop the build. The binary
        # runs from a folder with no dir_fixture beside it, so what it reads is
        # the baked table (the sampled sweep may leave the file out).
        if ! CULEBRA_HOME=/nonexistent-culebra-home \
                cul build tests/test_dir.cul -o "$out_dir/home_check" \
                > "$d/home.err" 2>&1; then
            echo "test aot FAIL: Dir.embedded build needed a checkout" >&2
            cat "$d/home.err" >&2; exit 1
        fi
        if ! ( cd "$out_dir" && ./home_check ) > "$d/home.out" 2>&1; then
            echo "test aot FAIL: the baked Dir.embedded tables, run elsewhere" >&2
            cat "$d/home.out" >&2; exit 1
        fi
        # Every build garbage-collects the runtime-archive cache. It may only
        # delete the fingerprint directories it wrote itself: an earlier version
        # pruned the cache dir's PARENT, so `CULEBRA_CACHE=/tmp/x` swept /tmp.
        # Both roots below hold more entries than the collector keeps, so a
        # regression deletes something here instead of going unnoticed.
        local cdir="$out_dir/cache-safety"
        mkdir -p "$cdir"/sib_{1,2,3,4,5} "$cdir"/root/{deps,notes,a,b,c}
        printf 'IO.inspect(1)\n' > "$cdir/p.cul"
        if ! CULEBRA_CACHE="$cdir/root" cul build "$cdir/p.cul" -o "$cdir/p" \
                > "$d/cache.err" 2>&1; then
            echo "test aot FAIL: build with CULEBRA_CACHE set" >&2
            cat "$d/cache.err" >&2; exit 1
        fi
        for keep in "$cdir"/sib_* "$cdir"/root/{deps,notes,a,b,c}; do
            [[ -d "$keep" ]] && continue
            echo "test aot FAIL: cache prune deleted $keep" >&2; exit 1
        done
        # A build leaves nothing in the temp dir: neither the scratch object nor
        # (with Dir.embedded) the assets' object, which used to accumulate
        # one per invocation. A failed link is the same
        # contract — that path used to keep the object too. A private TMPDIR
        # makes anything left over visible.
        local sdir="$out_dir/scratch"
        mkdir -p "$sdir/tmp"
        if ! ( export TMPDIR="$sdir/tmp"
               cul build tests/test_embed_static.cul -o "$sdir/embed" ) \
                > "$d/scratch.err" 2>&1; then
            echo "test aot FAIL: build with a private TMPDIR" >&2
            cat "$d/scratch.err" >&2; exit 1
        fi
        left=$(ls -A "$sdir/tmp")
        [[ -z "$left" ]] || {
            echo "test aot FAIL: build left scratch in TMPDIR: $left" >&2; exit 1; }
        printf 'IO.inspect(1)\n' > "$sdir/p.cul"
        if ( export TMPDIR="$sdir/tmp"
             cul build "$sdir/p.cul" -o "$sdir/no/such/dir/p" ) > /dev/null 2>&1; then
            echo "test aot FAIL: build into a missing directory succeeded" >&2; exit 1
        fi
        left=$(ls -A "$sdir/tmp")
        [[ -z "$left" ]] || {
            echo "test aot FAIL: failed build left scratch in TMPDIR: $left" >&2; exit 1; }
        # The one axis whose link no tests/*.cul can reach (it skips itself on a
        # driver built without Webview, which is what the sweep below cannot do).
        {{nice_cmd}} bash misc/aot_axes/probe_webview_aot_link.sh "$BIN" "$out_dir/webview" \
            || exit 1
        echo "aot hygiene OK (no checkout, cache prune, TMPDIR, webview link)"
    }

    # The corpus sweep: every test file built, linked, run, and held to its
    # `--vm` output. SCOPE=full is every file; SCOPE=sample is every tenth,
    # which is what the local gate runs — the sweep has no language-level
    # detection on its record (the equality it asserts is the one the symmetry
    # phase already asserts through --jit), while its own risk is the link, and
    # one link per axis is enough to see a broken one. CI's aot lane runs the
    # full sweep on every push, and the sample is cheap enough to run on the
    # macOS gate, which skipped AOT entirely and is the one place a macOS-only
    # link break can show.
    run_aot_sweep() {
        local scope="${1:-full}"
        local out_dir="${TMPDIR:-/tmp}/culebra-aot-test"
        mkdir -p "$out_dir"
        local d="$job_dir/aot"
        mkdir -p "$d"
        local files=(tests/*.cul)
        if [[ "$scope" == sample ]]; then
            local sampled=() i=0
            for f in "${files[@]}"; do
                (( i++ % 10 == 0 )) && sampled+=("$f")
            done
            files=("${sampled[@]}")
        fi
        printf '%s\n' "${files[@]}" | xargs -n1 -P "$JOBS" -I '{}' bash -c '
            f="$1"; d="$2"; out_dir="$3"
            name=$(basename "$f" .cul)
            bin="$out_dir/$name"
            # The build users get, but for a file that reads `e.trace`.
            flags=(); grep -q "\.trace\b" "$f" && flags=(--error-trace)
            if ! cul build ${flags[@]+"${flags[@]}"} "$f" -o "$bin" 2> "$d/$name.build.err"; then
                {
                    echo "build failed: $f"
                    cat "$d/$name.build.err"
                } > "$d/$name.err"
                touch "$d/$name.fail"
                exit 0
            fi
            out_aot=$(${TIMEOUT_BIN:+$TIMEOUT_BIN "$CULEBRA_TEST_TIMEOUT"} "$bin")
            # --vm: the reference lane the symmetry phase holds --jit to.
            out_vm=$(cul --vm "$f")
            if [[ "$out_aot" != "$out_vm" ]]; then
                {
                    echo "AOT and --vm outputs differ for $f:"
                    diff <(printf "%s" "$out_aot") <(printf "%s" "$out_vm") || true
                } > "$d/$name.err"
                touch "$d/$name.fail"
            fi
        ' _ '{}' "$d" "$out_dir"
        if ! collect_results "$d" "aot"; then
            echo "test aot FAIL" >&2
            exit 1
        fi
        echo "aot sweep OK: AOT binaries match --vm"
    }

    # The AOT checks with their own detection record: the feature axes that
    # vanish without a link error, the paths a fragment must not bake in (the
    # failure only a downloaded binary sees), the baked preamble, and the one
    # place an AOT binary is handed arguments. Cheap, and none of them is
    # implied by the sweep, so every tier that can link runs them.
    run_aot_axes() {
        # A check that dies on a shell error can still exit 0: macOS's bash 3.2
        # did, and the feature axes ran nothing there for two months. So each
        # must also print its closing OK line.
        closes_ok() {  # closes_ok <OK line prefix> <command...>
            local out
            out=$("${@:2}") || exit 1
            printf '%s\n' "$out"
            grep -q "^$1 OK" <<< "$out" || {
                echo "$1 ended without its OK line: it stopped partway" >&2
                exit 1
            }
        }
        # The sweep above runs every binary with no arguments, so this is the
        # one place an AOT build is asked what it does with some.
        closes_ok sys_argv_test {{nice_cmd}} bash tests/sys_argv_test.sh "$BIN" --aot
        closes_ok sys_exit_test {{nice_cmd}} bash tests/sys_exit_test.sh "$BIN" --aot
        # How a binary ends on an exception that is not culebra's.
        closes_ok uncaught_foreign_test {{nice_cmd}} bash tests/uncaught_foreign_test.sh "$BIN" --aot
        # What a binary tells Sys.on_uncaught's function.
        closes_ok on_uncaught_test {{nice_cmd}} bash tests/on_uncaught_test.sh "$BIN" --aot
        # A child's "inherit" streams in a binary, as the executor and JIT
        # lanes of the same script see them.
        closes_ok proc_stdio_test {{nice_cmd}} bash tests/proc_stdio_test.sh "$BIN" --aot
        # A binary that becomes another program, and restarts itself.
        closes_ok proc_exec_test {{nice_cmd}} bash tests/proc_exec_test.sh "$BIN" --aot
        # The Kauai command line as an AOT binary (about a minute to build: the
        # instruments' recordings are embedded), against kauai/tools/play.cul.
        {{nice_cmd}} bash tests/kauai_cli_test.sh "$BIN" --aot || exit 1
        # The self-contained axes are silent when lost (no link error, no
        # ldd); tools/checks/check_aot_feature_axes.sh reads the linked outputs.
        closes_ok aot-feature-axes {{nice_cmd}} bash tools/checks/check_aot_feature_axes.sh "$(dirname "$BIN")"
        # Every AOT test above links inside a build tree, where the paths a
        # fragment could bake in happen to exist. This one asserts none is
        # there to begin with — the failure only a downloaded binary sees.
        closes_ok aot-link-portability {{nice_cmd}} bash tools/checks/check_aot_link_portability.sh "$(dirname "$BIN")"
        # Losing the baked stdlib preamble is silent too (the lanes splice
        # the source again, two seconds slower per module); read it off the
        # emitted IR and the linked outputs.
        closes_ok baked-preamble {{nice_cmd}} bash tools/checks/check_baked_preamble.sh "$(dirname "$BIN")"
        echo "aot axes OK (arguments, feature axes, link portability, baked preamble)"
    }

    run_embed() {
        # -j: the ctest targets are independent processes, so run them in
        # parallel like the per-file phases. The suite's wall-clock is otherwise
        # the serial sum, dominated by the two slowest scripts (signal_test,
        # fmt_test) — parallelism hides everything behind the longest single test.
        # --timeout: bound each test so a stalled CI runner (GitHub's scarce
        # macOS VMs occasionally freeze a process) fails fast instead of hanging
        # the job for hours. 300 s is ~8x the slowest legit test (signal_test).
        (cd "$(dirname "$BIN")" && {{nice_cmd}} ctest --output-on-failure --timeout 300 -j "$JOBS")
    }

    # The Core-IR front ends in examples/languages/, each against the oracle
    # for its language: mini-js against `node`, mini-culebra against culebra
    # itself, mini-go against a frozen `go run`, mini-lua against `lua`. What
    # a mismatch mostly finds is a front end's own bug, and the front ends are
    # culebra code that runs the same on every OS, so this is heavy: one
    # Linux shard runs it, and the landing gate runs run_languages_smoke.
    # PL/0 is not here because pl0_codegen_test runs it on every engine.
    # An arm whose oracle is not installed is skipped rather than failing.
    run_languages() {
        # The arms in parallel, not one after another: each alone
        # under-fills the box, and the whole phase then costs about what its
        # longest arm does.
        local arms=(mini-culebra mini-go mini-csharp)
        # An arm whose oracle is a separate program is skipped where that
        # program is absent, rather than failing the lane.
        local need a oracle
        for need in mini-js:node mini-lua:lua; do
            a=${need%:*}; oracle=${need#*:}
            if command -v "$oracle" >/dev/null 2>&1; then
                arms+=("$a")
            else
                echo "SKIP $a (no $oracle)"
            fi
        done
        # The budget goes by sample count, not by arm: mini-culebra has 49
        # samples and pl0 has 8, so an equal split leaves the long arm short
        # of cores while the short ones finish and idle. Splitting it this
        # way is what keeps the phase at the cost of its longest arm rather
        # than growing every time a front end is added.
        local total=0 n counts=()
        for a in "${arms[@]}"; do
            n=$(misc/check_language_samples.sh "$a" --count)
            counts+=("$n"); total=$(( total + n ))
        done
        local pids=() i=0 per rc=0
        for a in "${arms[@]}"; do
            per=$(( JOBS * counts[i] / total )); (( per > 0 )) || per=1
            CULEBRA="$BIN" JOBS="$per" misc/check_language_samples.sh "$a" &
            pids+=($!); i=$(( i + 1 ))
        done
        for p in "${pids[@]}"; do wait "$p" || rc=1; done
        return $rc
    }

    # What the landing gate keeps of the above: that CodeGen still carries a
    # whole front end. PL/0 end to end, and mini-culebra, the largest CodeGen
    # consumer, over a sample each for closures, generators, classes and
    # throw; most of a mini-culebra sample's second is the front end's own
    # start, so a few say what all 49 would.
    run_languages_smoke() {
        CULEBRA="$BIN" misc/check_language_samples.sh pl0 &
        local p1=$!
        CULEBRA="$BIN" misc/check_language_samples.sh mini-culebra \
            closures2.cul generators.cul classes.cul errors.cul &
        local p2=$! rc=0
        wait "$p1" || rc=1
        wait "$p2" || rc=1
        return $rc
    }

    # Exercises `culebra test`-only ambient bindings (matchers, DI,
    # @parametrize). The subdir layout keeps these out of the
    # `tests/*.cul` glob that the vm/jit sweep uses.
    run_culebra_test_self() {
        # The unit runner on its own suites, both reporters. The runner's
        # `test` / `parametrize` are one culebra source
        # (src/preambles/test_ambient.cul); the cross-engine comparison this
        # phase used to make retired with the tree-walker's oracle duty
        # (B7-c), so what remains is the runner's structural contract: the
        # human reporter exits 0/1 as the suite dictates, and the JSON
        # reporter's records are checked below. The throw suite fails by
        # design, which is why the status is captured rather than required
        # to be zero.
        local vm_out vm_rc
        local self_json="" throw_json=""
        for suite in culebra_test_self culebra_test_throw_self; do
            for rep in "" "--reporter json"; do
                # `|| rc=$?`, not a bare assignment: `set -e` would abort on
                # the throw suite, which fails by design.
                vm_rc=0
                vm_out=$(cul test --vm $rep "tests/$suite/" 2>&1) || vm_rc=$?
                case "$suite" in
                    culebra_test_self)
                        if [[ "$vm_rc" != 0 ]]; then
                            echo "culebra test: self suite failed (rc $vm_rc)" >&2
                            printf '%s\n' "$vm_out" | tail -20 >&2
                            exit 1
                        fi
                        # a passing run ends with the counts alone
                        if [[ "$vm_out" == *$'\nfailures:\n'* ]]; then
                            echo "culebra test: a passing run listed failures:" >&2
                            printf '%s\n' "$vm_out" | tail -5 >&2
                            exit 1
                        fi ;;
                    *)
                        if [[ "$vm_rc" == 0 ]]; then
                            echo "culebra test: throw suite unexpectedly passed" >&2
                            exit 1
                        fi ;;
                esac
                [[ -n "$rep" ]] || continue
                case "$suite" in
                    culebra_test_self) self_json=$vm_out ;;
                    *) throw_json=$vm_out ;;
                esac
            done
        done
        # Sanity-check the JSON reporter: final line is a run_end with
        # failed=0 and errored_files=0.
        local last=${self_json##*$'\n'}
        case "$last" in
            *'"event":"run_end"'*'"failed":0'*'"errored_files":0'*) ;;
            *) echo "json reporter: bad run_end line: $last" >&2; exit 1 ;;
        esac
        # The runner must catch a raw user `throw {...}` from inside a
        # test body and surface it as a structured test_fail (kind and
        # message lifted from the thrown Object) rather than crashing.
        case "$throw_json" in
            *'"event":"test_fail"'*'"kind":"RawThrowKind"'*'"event":"run_end"'*) ;;
            *) echo "runner did not catch raw user throw:" >&2;
               echo "$throw_json" >&2; exit 1 ;;
        esac
        # ...and the run goes on with an empty carrier: the next test's catch
        # binds its own error.
        case "$throw_json" in
            *'"event":"test_pass","name":"later_catch_gets_its_own_error"'*) ;;
            *) echo "a raw user throw leaked into the next test's catch:" >&2;
               echo "$throw_json" >&2; exit 1 ;;
        esac
        # `--doc --jobs n` splits the block list across n child processes; the
        # report has to come back identical to the serial one, same order and
        # all. The fixture is one small file, and `just test` has no other
        # doctest phase (`just doctest` is its own step), so assert it here.
        # `|| rc=$?`, not a bare assignment: `set -e` would abort here with the
        # fixture's own output still captured and never shown.
        local doc_one doc_par doc_rc=0
        doc_one=$(cul test --doc --vm tests/doctest 2>&1) || doc_rc=$?
        doc_par=$(cul test --doc --vm --jobs 4 tests/doctest 2>&1) || doc_rc=$?
        if [[ "$doc_rc" != 0 ]]; then
            echo "culebra test --doc: the fixture itself failed (rc $doc_rc)" >&2
            printf '%s\n' "$doc_one" "$doc_par" | tail -20 >&2
            exit 1
        fi
        if [[ "$doc_one" != "$doc_par" ]]; then
            echo "culebra test --doc: --jobs 4 disagrees with the serial run" >&2
            diff <(printf '%s\n' "$doc_one") <(printf '%s\n' "$doc_par") >&2
            exit 1
        fi
        # Without --doc, `--jobs n` runs a child per test file. Both reporters
        # come back as the serial run's, exit status and the throw suite's
        # failure included, and JSON closes with one run_end over every file.
        # A run that finds one file is a child too, not a serial run in disguise.
        local args unit_one unit_par one_rc par_rc
        for args in "tests/culebra_test_self tests/culebra_test_throw_self" \
                    "--reporter json tests/culebra_test_self tests/culebra_test_throw_self" \
                    "tests/culebra_test_throw_self"; do
            one_rc=0 par_rc=0
            unit_one=$(cul test --vm $args 2>&1) || one_rc=$?
            unit_par=$(cul test --vm --jobs 4 $args 2>&1) || par_rc=$?
            if [[ "$one_rc" != 1 || "$par_rc" != 1 || "$unit_one" != "$unit_par" ]]; then
                echo "culebra test --jobs 4 $args: disagrees with the serial run (rc $one_rc, $par_rc)" >&2
                diff <(printf '%s\n' "$unit_one") <(printf '%s\n' "$unit_par") >&2
                exit 1
            fi
            [[ "$args" == --reporter* ]] || continue
            if [[ $(grep -c '"event":"run_end"' <<< "$unit_par") != 1 ||
                  "$unit_par" != *'"files":6,"errored_files":0,'* ]]; then
                echo "culebra test --jobs 4: want one run_end over 6 files:" >&2
                printf '%s\n' "$unit_par" | tail -5 >&2
                exit 1
            fi
        done
        # A child that dies is an errored file with a file_error record, and the
        # run still closes. A serial run would die with it: no serial twin.
        par_rc=0
        unit_par=$(cul test --vm --jobs 4 --reporter json tests/culebra_test_crash \
                   tests/culebra_test_throw_self 2>&1) || par_rc=$?
        if [[ "$par_rc" != 1 ||
              "$unit_par" != *'test_kills_itself.cul","kind":"child_failed"'* ||
              "$unit_par" != *'"files":1,"errored_files":1,'* ]]; then
            echo "culebra test --jobs 4: a killed child was not an errored file (rc $par_rc)" >&2
            printf '%s\n' "$unit_par" | tail -5 >&2
            exit 1
        fi
        # A failed run ends with its failures again, a test's file and name or
        # an errored file's kind, before the counts: the end is where a long
        # run is read. Two children, so the list keeps the files' order too.
        unit_par=$(cul test --vm --jobs 4 tests/culebra_test_crash \
                   tests/culebra_test_throw_self 2>&1) || true
        # (the runner names each file by its absolute path; it is spelled into
        # what is wanted, not cut out of the output: macOS's bash 3.2 ends the
        # pattern of "${out//"$PWD/"/}" at the slash inside the quotes)
        local want=$'failures:\n'
        want+="  $PWD/tests/culebra_test_crash/test_kills_itself.cul: child_failed"$'\n'
        want+="  $PWD/tests/culebra_test_throw_self/test_raw_throw.cul: raw_throw_escapes_to_runner"$'\n'
        want+='1 passed, 1 failed, 1 file(s) errored'
        if [[ "$unit_par" != *$'\n'"$want" ]]; then
            echo "culebra test --jobs 4: the run does not end with its failures:" >&2
            printf '%s\n' "$unit_par" | tail -5 >&2
            exit 1
        fi
    }

    # The same `tests/*.cul` the sweep above runs as scripts, through the unit
    # runner, which compiles each as a session unit: a different scope, a
    # different rule for a bare write, and the only lane where a closure sent
    # to another thread has to carry its file's names. None of that is visible
    # to the script lane — a shared session leaked one file's `mut range = 5`
    # into every file after it, and a worker thread resolved names it had no
    # session for. No skip list: a file that cannot run here is a bug. The
    # file count is asserted too, since these files register no `test(...)`,
    # so a runner that quietly ran nothing would exit 0 all the same.
    #
    # `sliced` is the edit loop's form: the same files on the same lane,
    # twenty to a process and the processes side by side. One process spends
    # 6 CPU seconds on the corpus and 27 on the clock, because three files
    # wait rather than compute — test_fs_watch closes 400 inotify instances at
    # 16 ms of kernel time each, test_http_server and test_proc sit out their
    # timeouts — and one after another is the only way a single session can
    # take them. What a slice cannot see is one file's leak into a file
    # outside its twenty; the whole sweep, in the landing gate and above,
    # still does.
    run_unit_runner_sweep() {
        local -a files=(tests/*.cul)
        local per=${#files[@]}
        [[ "${1:-whole}" == sliced ]] && per=20
        sweep_units "tests/*.cul" "$job_dir/unit-${1:-whole}" "$per" "${files[@]}"
    }

    # `culebra test --vm` over <file...>, <per> to a process and the processes
    # side by side. The files ran are counted too, since a runner that quietly
    # ran nothing would exit 0 all the same.
    sweep_units() {  # sweep_units <what> <out dir> <per> <file...>
        local what="$1" d="$2" per="$3" want got=0 f n
        shift 3
        want=$#
        mkdir -p "$d"
        # stdin from /dev/null, as the xargs phases get it: test_io_streams
        # reads a non-terminal stdin to EOF, and a pipe nobody closes (an
        # editor's or agent's shell) held the sweep until its timeout.
        printf '%s\n' "$@" | xargs -n "$per" -P "$JOBS" bash -c '
            d="$1"; shift
            out="$d/$(printf "%s" "${1%.cul}" | tr / _)"
            cul test --vm --reporter json "$@" > "$out.out" 2>&1 < /dev/null \
                || echo "$?" > "$out.fail"
        ' _ "$d"
        for f in "$d"/*.fail; do
            echo "culebra test: the $what sweep failed (rc $(cat "$f"))" >&2
            grep -E '"event":"(file_error|test_fail)"' "${f%.fail}.out" | tail -20 >&2 || true
            tail -3 "${f%.fail}.out" >&2
            exit 1
        done
        for f in "$d"/*.out; do
            n=$(tail -1 "$f" | sed -n 's/.*"files":\([0-9]*\),"errored_files":0.*/\1/p')
            got=$(( got + ${n:-0} ))
        done
        [[ "$got" == "$want" ]] || {
            echo "culebra test: the $what sweep ran the wrong file count (want $want, ran $got)" >&2
            exit 1
        }
    }

    # The suites under examples/ (and kauai/'s instruments since): 30 files and
    # 328 assertions that no gate ran.
    # The vm2gol-v2 suite had not run since the unit runner moved to the VM —
    # `culebra test` was rejecting every file with an `import` — and nothing
    # said so, because examples/ was wired into no gate at all (996a1957).
    # These files are held to the optional-namespace rule as well
    # (check_tests_optional_ns.sh), since they run on every lane.
    # One file to a process: kauai/'s tools and instruments made the suites
    # 50 seconds end to end, and side by side they take as long as the
    # slowest one (kauai/engine/test_engine.cul, 7 seconds).
    run_examples_sweep() {
        local -a files=()
        local f
        while IFS= read -r f; do files+=("$f"); done < <(find examples kauai -name 'test_*.cul' | sort)
        sweep_units "examples/ and kauai/" "$job_dir/examples" 1 "${files[@]}"
        echo "examples sweep OK (${#files[@]} suites)"
    }

    # Isolate tests live in a subdir kept out of the `tests/*.cul` vm-vs-JIT
    # diff glob. Every file runs under both engines: Isolate.spawn,
    # Channel, and Parallel are symmetric across backends now, including the
    # files named without a `_jit` suffix (the surface that was interp-only
    # once — the runtime mut-capture SendError and the `limit:` kwarg).
    # The `overcap-*` modes force the isolate cap to 1 so every spawned producer
    # takes the over-cap path, which must still run on a real thread —
    # inline-over-cap deadlocks a streaming producer (it fills a bounded channel
    # with no consumer yet), the intermittent macOS-CI hang on the 3-core runner.
    # Capped at 4 lanes, not $JOBS: these spawn real OS threads per case and the
    # guard is about scheduler pressure, so 20 lanes add flake risk for ~1 s.
    run_isolate() {
        local d="$job_dir/isolate"
        mkdir -p "$d"
        {
            printf 'jit %s\n' tests/isolate/*.cul
            printf 'vm %s\n' tests/isolate/*.cul
            printf 'overcap-jit %s\n' tests/isolate/test_spawn_overcap*.cul
            printf 'overcap-vm %s\n' tests/isolate/test_spawn_overcap*.cul
        } | xargs -P "$(( JOBS < 4 ? JOBS : 4 ))" -I '{}' bash -c '
            mode=${1%% *}; f=${1#* }; d="$2"
            name=$(basename "$f" .cul).$mode
            case "$mode" in
                jit|overcap-jit) flag=--jit ;;
                *)               flag=--vm ;;
            esac
            [[ $mode == overcap-* ]] && export CULEBRA_ISOLATE_LIMIT=1
            cul $flag "$f" > /dev/null 2> "$d/$name.err" || {
                echo "test isolate FAIL (or timed out) [$mode]: $f" >> "$d/$name.err"
                touch "$d/$name.fail"
            }
        ' _ '{}' "$d"
        collect_failures "$d" "isolate" || exit 1
        echo "test isolate OK (jit + VM executor)"
    }

    # Differential corpus: generate the template-combinator programs and
    # diff --vm vs --jit byte-for-byte (tools/difftest). Complements the
    # per-file run_diff_vm_jit above with systematic seam coverage.
    # run.sh exits non-zero on any divergence, which aborts `test`.
    # `culebra wrap` end-to-end: extended binary from the examples/wrap
    # declaration, vm==jit==AOT on the wrapped class. Rebuilds the
    # tree into ~/.cache/culebra-wrap (ccache-incremental when available)
    # — the toolchain-sensitive Phase 4 lane, exercised on both CI OSes
    # unless SKIP_HEAVY (the slow macOS runner skips it like the other
    # heavy phases).
    run_wrap_test() {
      ${TIMEOUT_BIN:+$TIMEOUT_BIN 1800} tests/wrap_test.sh "$BIN" || exit 1
    }
    run_difftest() {
        # A whole generated batch, not a single invocation, so it gets
        # its own generous wall-clock bound (well above the honest runtime) —
        # only a genuine hang trips it.
        ${TIMEOUT_BIN:+$TIMEOUT_BIN 1800} tools/difftest/run.sh "$BIN"
    }
    # The same corpus on the refcount lane: every collection refcount-seeded
    # and each record carrying rc_objects, so an engine holding one reference
    # more or less on a value diverges byte-wise. GC.stat()'s collection
    # rests on the two engines' refcounts agreeing; this is the gate for it.
    run_difftest_refs() {
        DIFFTEST_GC_REFS=1 ${TIMEOUT_BIN:+$TIMEOUT_BIN 1800} tools/difftest/run.sh "$BIN"
    }
    # The release-diff comparator's own smoke test. The gate it serves runs on
    # master pushes only and prints OK when nothing changed, so a comparator
    # that stopped comparing would look exactly like a quiet release.
    run_release_diff_selftest() {
        tools/difftest/release_diff_selftest.sh || exit 1
    }
    # vm_cases (tools/bench/vm_cases): the curated bytecode-VM corpus, both
    # compiled lanes against the frozen expected outputs, then the same sweep with
    # collect-on-every-allocation. The corpus holds only programs inside the
    # VM slice, so a VmError here is an output mismatch — a slice regression
    # fails the gate instead of skipping. Quiet on success (the scripts print
    # one OK line per case × lane); full output is replayed on failure.
    # AXES=gc adds the two GC axes (compare.sh reads STRESS / REFS). The full
    # gate alone runs it: both of its catches came from the GC axes, and the
    # landing gate's vm/jit symmetry already holds the two lanes to each
    # other. The aot axis builds each case with `culebra build` and holds the
    # binary to the same expectation: the AOT sweep compares stdout only, and
    # every tests/*.cul exits 0, so this is where an AOT binary's uncaught-error
    # line and exit code are read.
    run_vm_cases() {
        local axes="${1:-gc}" out mode lane="" modes=("")
        case "$axes" in
            gc) modes=("" "STRESS=1" "REFS=1 STRESS=1") ;;
            aot) lane=--aot ;;
        esac
        for mode in "${modes[@]}"; do
            out="$(env CULEBRA_JIT_CACHE="$jit_cache" $mode ${TIMEOUT_BIN:+$TIMEOUT_BIN 300} tools/bench/vm_cases/compare.sh "$BIN" $lane 2>&1)" \
                || { printf '%s\n' "$out"; exit 1; }
        done
        case "$axes" in
            gc) echo "vm_cases OK (both lanes == frozen expected, + GC_STRESS, + GC_REFS GC_STRESS)" ;;
            aot) echo "vm_cases OK (AOT binaries == frozen expected, stderr and exit code)" ;;
        esac
    }

    # The ctest entries that drive the built binary through a shell script.
    # They need no test executable, so the dev tree — where `just dev` builds
    # the driver alone — can run them, and the landing gate can carry the
    # class of failure that twice reached master while `just test-dev` had no
    # ctest at all (jit_error_pos_test, search_model_test). Membership is read
    # off ctest's own listing rather than kept as a list here, so a new CLI
    # test joins by existing; the three language front ends are left out
    # because run_languages_smoke stands for them in this tier and their
    # ctest entries (the faststart and AOT legs) cost most of the suite.
    run_embed_cli() {
        local dir names
        dir="$(dirname "$BIN")"
        names=$(ctest --test-dir "$dir" --show-only=json-v1 \
            | python3 tools/checks/ctest_shell_driven.py \
            | grep -vE '^(pl0_codegen|mini_culebra|mini_js)_test$') || exit 1
        [[ -n "$names" ]] || { echo "ctest (cli): no shell-driven test found" >&2; exit 1; }
        {{nice_cmd}} ctest --test-dir "$dir" --output-on-failure --timeout 300 \
            -j "$JOBS" -R "^($(printf '%s' "$names" | paste -sd '|' -))\$" || exit 1
    }
    # Leak-fuzz: rerun the same corpus under CULEBRA_GC_NEVER and fail on any
    # JIT RC leak not already in tools/difftest/leak_baseline.txt. A regression
    # gate for the ownership work — catches a new carve-out leak the moment a
    # codegen change introduces one, which the backstop would otherwise mask.
    run_leak_fuzz() {
        ${TIMEOUT_BIN:+$TIMEOUT_BIN 1800} tools/difftest/leak.sh "$BIN"
    }
    # GAP5 detector smoke test (cheap): the loud inflated-RC audit
    # (CULEBRA_GC_LEAK_ABORT=1) must fire with a birth site on a real acyclic
    # leak and stay quiet on clean code and benign cycles. Guards the detector
    # itself, distinct from the growth-based corpus gate above.
    run_leak_abort() {
        LEAKFUZZ_WORK="$job_dir/leakabort" tools/difftest/leak_abort.sh "$BIN"
    }
    # Suite-wide GAP5 gate: run the WHOLE corpus under the loud inflated-RC audit
    # and fail on any acyclic RC leak not in tools/difftest/leak_abort_allow.txt.
    # This is the throw-path-aware complement to run_leak_fuzz: the growth gate's
    # `_p` drops any case that throws, so it never measures throw-path leaks; the
    # audit here runs every case (result discarded) and fires whether or not the
    # thunk threw. Heavy (per-case fallback on aborting chunks), so SKIP_HEAVY.
    run_leak_abort_suite() {
        ${TIMEOUT_BIN:+$TIMEOUT_BIN 1800} \
            env LEAKFUZZ_WORK="$job_dir/leakabort-suite" \
            tools/difftest/leak_abort_suite.sh "$BIN"
    }

    # Run every test file with collect-on-every-allocation (CULEBRA_GC_STRESS=1)
    # and assert none crash. Two sweeps. The JIT under the conservative
    # collector: the phase that would have caught the namespace/HOF dispatch
    # use-after-frees, where a transient GC value held only in a
    # std::vector/map buffer (unscanned by the conservative collector) is swept
    # mid-construction; a normal run collects far too rarely to hit the window.
    # Then both lanes with every collection refcount-seeded (CULEBRA_GC_REFS=1):
    # GC.stat()'s collection trusts the refcounts to be exact, and a collect at
    # every allocation is what makes an under-counted reference free a live
    # object here rather than in a user's program.
    #
    # The two --jit legs run the object the vm/jit sweep compiled, through the
    # run's JIT cache (see jit_cache above), which is why that sweep shares a
    # CI shard with this phase. Without it ahead — `just phase gc-stress` —
    # the first leg compiles and the second links.
    #
    # Each run is a task of its own, so the phase's wall time comes close to
    # its CPU time over $JOBS: a file's three runs in one task, dealt out in
    # name order, left its heaviest file running alone at the end
    # (test_synth_voices, the last 42 of 209 s: the runs' CPU on build-dev
    # dealt to 4 jobs as on CI, 2026-11-13). Every file's conservative --jit
    # run is dealt first, and its refs-vm and refs-jit runs after them all,
    # so the refs-jit run links the object its conservative run compiled.
    #
    # A file whose leading comment says `# gc-stress: skip — <why>` stays out
    # of this sweep and runs on every other lane. It is for a file that repeats
    # what the rest of the corpus already does under the collector, at a cost
    # the timeout cannot hold when every allocation collects the whole heap.
    # The why is required, and a marker below the header, where a reader of
    # the file's top would miss it, fails the phase rather than skip quietly.
    #
    # Each run is held to a CPU budget, as check_jit_file_budget holds a
    # compile, so a file growing toward the timeout fails by name first. A
    # case that keeps what it allocates grows quadratically here: one in
    # test_http_server.cul took 276 s of the file's 282 (2026-10-02). The
    # default is 2.7x the slowest run then, 44 s CPU (test_deep_values.cul on
    # refs-vm, release build, 20 jobs); CULEBRA_GC_STRESS_FILE_BUDGET_MS
    # overrides it.
    run_gc_stress() {
        local d="$job_dir/gcstress" f mark files=() skipped=0 bad=()
        mkdir -p "$d"
        for f in $(printf '%s\n' tests/*.cul | unskipped); do
            mark=$(awk '!/^#/ { body = 1 } /^# gc-stress:/ { print (body ? "below the header" : $0); exit }' "$f")
            case "$mark" in
              '') files+=("$f") ;;
              '# gc-stress: skip — '?*) skipped=$((skipped + 1)) ;;
              *) bad+=("$f: $mark") ;;
            esac
        done
        if (( ${#bad[@]} > 0 )); then
            echo "test (gc-stress) FAIL: a marker is not \`# gc-stress: skip — <why>\` in the file's leading comment:" >&2
            printf '  %s\n' "${bad[@]}" >&2
            exit 1
        fi
        # Only crash/no-crash matters here (correctness is covered by the
        # vm-vs-JIT diff), so discard stdout and keep stderr for triage.
        {
            for f in "${files[@]}"; do printf '%s jit\n' "$f"; done
            for f in "${files[@]}"; do printf '%s refs-vm\n%s refs-jit\n' "$f" "$f"; done
        } | xargs -n2 -P "$JOBS" bash -c '
            d="$1"; f="$2"; run="$3"
            out="$d/$(basename "$f" .cul).$run"
            export CULEBRA_GC_STRESS=1
            if [[ "$run" == refs-* ]]; then export CULEBRA_GC_REFS=1; fi
            TIMEFORMAT="%U %S"
            { time cul_cached --"${run#refs-}" "$f" > /dev/null 2> "$out.err"; } 2> "$out.gccpu" || touch "$out.fail"
        ' _ "$d"
        collect_failures "$d" "(gc-stress)" || exit 1
        check_cpu_budget "$d" gccpu "${CULEBRA_GC_STRESS_FILE_BUDGET_MS:-120000}" "(gc-stress)" \
            "a tests/*.cul run's CPU time under a collection at every allocation" \
            "every collection walks the live heap, so a file that keeps what it allocates costs the square of it: drop what the test does not need to keep (what a section makes, in a block \`{ ... }\` of its own, is let go at its end; see tests/test_synth_voices.cul), or, if the file only repeats paths others take, give it a \`# gc-stress: skip — <why>\` header."
        echo "test (gc-stress) OK (jit conservative; vm + jit refcount-seeded; $skipped skipped by their header)"
    }

    # RC-leak gate: run the leak battery (tools/analysis). Each pattern runs
    # once under the quiescent-point inflated-RC audit (CULEBRA_GC_LEAK_ABORT),
    # which names any object whose refcount exceeds the references the heap
    # holds to it — a codegen path that leaked a release. The conservative
    # backstop hides such leaks at runtime, so without this gate an RC leak
    # ships silently; here it fails the build. This is the Level-2 safety net
    # for the ownership flip: releases that can't be structurally guaranteed by
    # the Owned handle (loop bodies) are still caught if they regress. N is
    # kept modest — one leaked object is enough for the audit.
    run_leak_battery() {
        if CULEBRA="$BIN" N=5000 bash tools/analysis/gc_leak_check.sh; then
            echo "test (rc-leak battery) OK"
        else
            echo "test (rc-leak battery) FAIL: an RC leak regressed" >&2
            exit 1
        fi
    }

    # RC-discipline ratchet (GAP3/GAP4-lite): source-level ceilings on the
    # hand-placed retain/release forms, so migration debt can only shrink and
    # a new bare RC op fails the gate.
    run_rc_discipline() { bash tools/checks/check_rc_discipline.sh; }
    # Long-width ratchet: a language value that passes through a C++ `long`
    # is 32-bit on Windows, and Linux cannot see it (there long IS int64_t).
    run_long_width() { bash tools/checks/check_long_width.sh; }

    # Iterator wiring ratchet: terminals drive through JitIterDrive (which
    # owns dispose-on-every-exit) and lazy combinators forward their
    # upstream(s) to the wrapper factory (tools/checks/check_iter_wiring.sh).
    run_iter_wiring() { bash tools/checks/check_iter_wiring.sh; }

    # CULEBRA_RT_KEEP scope ratchet: the macro exists only to keep
    # culebra_runtime_* ABI helpers alive for the JIT's by-name symbol
    # resolution: an internal helper that drifts onto it by copy-paste gets
    # nothing from it and rides an optimizer-dependent path on Windows
    # (tools/checks/check_rt_keep_scope.sh).
    run_rt_keep_scope() { bash tools/checks/check_rt_keep_scope.sh; }

    # A StringView is a String, so a native tests both tags and reads the
    # bytes of either through _culebra_str_view / require_sv: refusing the
    # view after the binder's check, or reading a payload as `const char*`,
    # is refused in include/stdlib/ and include/interop/
    # (tools/checks/check_string_read_door.sh).
    run_string_read_door() { bash tools/checks/check_string_read_door.sh; }

    # The tests/*.cul sweep runs on every lane, so a file in it may only name
    # namespaces every build carries — not Scene/Webview/Desktop, which a CMake
    # option takes away and the display-less lanes build without. Source-only:
    # it reads the sweep, not a binary, so a local run catches what otherwise
    # only shows up on the lanes that lack the axis.
    run_optional_ns() { bash tools/checks/check_tests_optional_ns.sh; }

    # A test in the sweep that uses audio closes the device itself, so a
    # direct run checks what the gate does. Source-only.
    run_tests_audio_off() { bash tools/checks/check_tests_audio_off.sh; }

    # `just clean` removes every temporary file: each pattern of .gitignore is
    # either named in the clean recipe or kept on purpose, with its reason, in
    # tools/checks/clean_keeps.txt, so a new kind of temporary file (an
    # instrument's work folder, once) is not left behind. Source-only.
    run_clean_covers_ignored() { bash tools/checks/check_clean_covers_ignored.sh; }

    # Runtime-archive ownership: a dynamically-initialized namespace-scope
    # thread_local — and any symbol the core archive defines strongly — must
    # come from one archive, never both. mingw's ld rejects the duplicate and
    # the Windows AOT link fails, while ELF and Mach-O fold it silently
    # (tools/checks/check_rt_archive_tls.sh). Needs the built archives, so this is a
    # gate-only phase (`test-dev` has none).
    run_rt_archive_tls() {
        bash tools/checks/check_rt_archive_tls.sh "$(dirname "$BIN")"
    }

    # The other half of that ownership: the core archive may not NAME a gated
    # backend either (Metal, BLAS, OpenSSL, sqlite3, zlib). The link line only
    # carries the framework when the AST scan says the feature is used, so such
    # a reference breaks the AOT link of programs that never touch the feature
    # (tools/checks/check_rt_archive_backend_free.sh). One dead-strip link of
    # the archive alone, compiling none of culebra's own sources, so it is fast
    # enough to keep out of the AOT lane -- which is what the macOS runner
    # skips, and macOS is where it bites. Gate-only (`test-dev` has no archives).
    run_rt_archive_backend_free() {
        bash tools/checks/check_rt_archive_backend_free.sh "$(dirname "$BIN")"
    }

    # The driver is what the in-process JIT resolves `culebra_runtime_*` from
    # (dlsym over the process), so every helper codegen names has to survive
    # the driver's own dead-strip (tools/checks/check_jit_host_symbols.sh). Reads the
    # linked binary and nothing else, so it runs off `build-dev` too — which
    # matters because the platform this breaks on is macOS, and the miss reads
    # as every JIT test crashing at once.
    run_jit_host_symbols() { bash tools/checks/check_jit_host_symbols.sh "$BIN"; }

    # The executor builds its <stdlib> module from the ASTs the build baked;
    # losing them is silent (it parses again), and a stale one compiles what
    # the source no longer says (tools/checks/check_baked_ast.sh).
    run_baked_ast() { bash tools/checks/check_baked_ast.sh "$BIN"; }

    # A preamble that does not compile (a name shadowing an outer one) stops
    # the build at the end of its 4 to 5 minutes; `culebra lint` says so from
    # the source at once (tools/checks/check_preamble_lint.sh).
    run_preamble_lint() { bash tools/checks/check_preamble_lint.sh "$BIN"; }

    # The macOS driver loads nothing but what macOS ships: with a Homebrew
    # dylib among its load commands it starts only where Homebrew has that
    # dylib, and every machine that builds this does
    # (misc/verify_standalone_macho.sh). Reads the linked binary alone; skips
    # off macOS.
    run_standalone_macho() { bash misc/verify_standalone_macho.sh "$BIN"; }

    # EH balance: every cleanup landingpad's __cxa_begin_catch is closed by an
    # __cxa_end_catch — the re-raising ones on the rethrow's own unwind edge.
    # An unclosed handler strands the exception object (~184 B per caught
    # throw), which no value-level leak gate can see. Also the unwind's shape:
    # the regions of one frame chain by branches, never by a re-raise into the
    # frame itself. Reads emitted IR, so it runs off the binary alone
    # (tools/checks/check_eh_balance.sh).
    run_eh_balance() { bash tools/checks/check_eh_balance.sh "$BIN"; }

    # Entry-block alloca discipline: a scratch slot emitted into an ordinary
    # block is a dynamic stack bump the frame never gives back, so a loop
    # containing it eventually overflows the stack (two shipped crashes came
    # from exactly that — tools/checks/check_alloca_discipline.sh). Reads emitted IR
    # for both lanes, so it runs off the binary alone.
    run_alloca_discipline() {
        bash tools/checks/check_alloca_discipline.sh "$BIN"
    }

    # Float-carry gate: a loop-carried Float must travel as a double phi, not
    # an i64 one read back through a bitcast. JIT::PromoteFloatPhis does the
    # retyping and nothing else notices when it stops (no error, the loop is
    # just a third slower — tools/checks/check_float_carry.sh). Reads emitted
    # IR, so it runs off the binary alone.
    run_float_carry() { bash tools/checks/check_float_carry.sh "$BIN"; }

    # Early if-conversion gate: JIT::tune_backend turns the AArch64 pass
    # off, and nothing in the IR shows whether it still does — an LLVM that
    # renamed the option would leave the lookup empty and the loop slower
    # (tools/checks/check_early_ifcvt.sh). Reads the JIT's object via
    # CULEBRA_JIT_CACHE + objdump; skips out loud on a non-AArch64 host.
    run_early_ifcvt() { bash tools/checks/check_early_ifcvt.sh "$BIN"; }

    # Parameter-tag gate: a declared primitive parameter type reaches the
    # emitted code, so a built-in call on that name resolves to one receiver
    # arm instead of the switch its method name shares across types
    # (tools/checks/check_param_tag_fold.sh). Reads emitted IR, and carries
    # its own unannotated control so it cannot pass by measuring nothing.
    run_param_tag() { bash tools/checks/check_param_tag_fold.sh "$BIN"; }

    # Arith-run gate: operators on Floats from fields, arrays or untyped
    # parameters run as bare doubles inside the guarded copy the lowering
    # makes of the stretch (Lowering::arith_runs). Losing it is only slower
    # (about 2.5x on such arithmetic), which nothing else would notice
    # (tools/checks/check_arith_runs.sh). Reads emitted IR, and carries a
    # control the copy cannot reach.
    run_arith_runs() { bash tools/checks/check_arith_runs.sh "$BIN"; }

    # Counted-range gate: `for i in range(...)` on the built-in compiles to
    # the counter `for i in a..b` walks, opening no iterator. Losing it is
    # only slower (~0.6 us a loop start), which nothing else would notice
    # (tools/checks/check_counted_range.sh). Reads emitted IR, and carries a
    # control that must still open the protocol.
    run_counted_range() { bash tools/checks/check_counted_range.sh "$BIN"; }

    # Parameter-name gate: every stdlib function binds keywords under the
    # names the reference docs print, so each documented `Ns.fn(...)` row is
    # compared with the binary's own `fn.params`
    # (tools/checks/check_param_names.sh).
    run_param_names() { bash tools/checks/check_param_names.sh "$BIN"; }

    # Lowering-diff gate: generator and effect bodies are lowered source to
    # source, so the same statement is run in a fn, a generator body and an
    # effect body, and what each prints or raises (with its position) must
    # agree, but for the forms listed as known to differ
    # (tools/checks/lowering_diff.py, lowering_diff_allow.txt). Source-to-
    # source lowering on the executor, the same on every OS: heavy.
    run_lowering_diff() {
        JOBS="$JOBS" {{nice_cmd}} python3 tools/checks/lowering_diff.py "$BIN"
    }

    # Generator probes held to frozen outputs (tests/gen_frames): `probes`
    # runs them on both engines, `full` under the collector's axes and
    # through `culebra build` (tools/checks/gen_frames_probes.sh). The
    # corpus files that yield are every other phase's.
    run_gen_frames() {
        JOBS="$JOBS" {{nice_cmd}} bash tools/checks/gen_frames_probes.sh "$BIN" "$1" || exit 1
    }

    # The compiler resolves every name as resolve.h (the scope rules' one
    # statement) does: the corpus and a generated grid of scope shapes,
    # compiled with the check on, against a list of the known differences
    # (tools/checks/scope_agreement.py, include/frontend/scope_check.h).
    # Compile only, the same on every OS: heavy.
    run_scope_agreement() {
        JOBS="$JOBS" {{nice_cmd}} python3 tools/checks/scope_agreement.py "$BIN"
    }

    # Webview dynamic-load gate (Linux): the engine is dlopen'd at window
    # creation, so neither the driver nor an AOT binary may carry it in
    # DT_NEEDED or export the forwarders (tools/checks/check_webview_dynload.sh).
    # Reads the linked output and links an AOT binary, so gate-only too.
    run_webview_dynload() {
        bash tools/checks/check_webview_dynload.sh "$(dirname "$BIN")"
    }

    # Announce each phase with the running elapsed time, so a slow/stalled CI
    # run shows where it is (otherwise the silent phases — difftest, the
    # interp/jit sweep — emit nothing until they finish).
    phase() { echo ">>> [${SECONDS}s] $1"; }

    # ---------------------------------------------------------------------
    # The gate table: one row per phase, and the only place a lane's contents
    # are written down. Every lane below is a filter over it, so a new phase
    # joins the local gates and the CI shards by declaring where it belongs
    # instead of by being pasted into two hand-kept lists — which is how the
    # codegen, GC and AOT axes came to be missing from `fast` while the
    # refcount axis was in it, and how CULEBRA_TEST_SKIP_HEAVY came to be a
    # no-op for every lane but `all`.
    #
    #   fn    | the shell function that runs it
    #   label | what phase() announces
    #   needs | static (checkout only) | binary | tree (a CMake build tree)
    #   tiers | local entry points: dev = test-dev/test-assert/land, test = the full gate
    #   ci    | CI shards that run it; every `test` row must name at least one
    #   gate  | -  always | heavy  skipped by CULEBRA_TEST_SKIP_HEAVY | wrap  only
    #         | with CULEBRA_TEST_WRAP | local  a local-only variant whose full
    #         | version runs in a CI shard (the sampled AOT sweep, the CLI
    #         | half of ctest), exempt from the rule that a full-gate phase
    #         | must reach CI | reduced  a heavy row's cheaper form: the full
    #         | gate runs it only where CULEBRA_TEST_SKIP_HEAVY skipped that
    #         | row, and the same rule exempts it
    #   cost  | measured wall seconds, single run, 8-core M1 Pro, warm build-gate
    #
    # Order is execution order: cheap first, then the corpus sweeps, AOT last
    # (slowest and most env-sensitive, so a failure there cannot mask a
    # matcher regression).
    gate_rows=(
      "run_release_diff_selftest|release-diff selftest (the comparator's own smoke)|static|check,dev,test|buildtree|-|0"
      "run_rc_discipline|rc-discipline (bare retain/release ratchet)|static|check,dev,test|buildtree|-|0"
      "run_long_width|long width (language values are int64_t, not long)|static|check,dev,test|buildtree|-|0"
      "run_iter_wiring|iter wiring (JitIterDrive + upstream forwarding ratchet)|static|check,dev,test|buildtree|-|0"
      "run_rt_keep_scope|rt-keep scope (CULEBRA_RT_KEEP is culebra_runtime_*-only)|static|check,dev,test|buildtree|-|0"
      "run_string_read_door|string-read door (a native takes and reads a String in either representation)|static|check,dev,test|buildtree|-|0"
      "run_optional_ns|optional ns (the tests/*.cul sweep names no optional namespace)|static|check,dev,test|buildtree|-|0"
      "run_tests_audio_off|tests audio off (a tests/*.cul that uses audio closes the device itself)|static|check,dev,test|buildtree|-|0"
      "run_clean_covers_ignored|clean covers ignored (each .gitignore pattern is cleaned or kept on purpose)|static|check,dev,test|buildtree|-|0"
      "run_jit_host_symbols|jit host symbols (driver defines what codegen names)|binary|dev,test|light|-|0"
      "run_preamble_lint|preamble lint (a preamble compiles: no shadowed name, no static error)|binary|check,dev,test|light|-|0"
      "run_baked_ast|baked AST (every baked stdlib AST matches its parse)|binary|check,dev,test|light|-|1"
      "run_standalone_macho|standalone macho (the macOS driver loads only system libraries)|binary|dev,test|light|-|0"
      "run_eh_balance|eh balance (begin_catch closed, regions chained)|binary|dev,test|light|-|2"
      "run_alloca_discipline|alloca discipline (scratch slots stay entry-block)|binary|dev,test|light|-|0"
      "run_float_carry|float carry (loop-carried Floats stay double phis)|binary|dev,test|light|-|0"
      "run_param_tag|param tag (a declared parameter type reaches the code)|binary|dev,test|light|-|0"
      "run_arith_runs|arith runs (operators on untyped Floats fold to doubles)|binary|dev,test|light|-|0"
      "run_counted_range|counted range (for i in range(...) walks a counter)|binary|dev,test|light|-|0"
      "run_param_names|param names (stdlib functions bind their documented names)|binary|dev,test|light|-|1"
      "run_early_ifcvt|early ifcvt (a carried Float's if arm stays a branch)|binary|dev,test|light|-|1"
      "run_rt_archive_tls|rt-archive TLS ownership (core vs force-loaded features)|tree|test|buildtree|-|0"
      "run_rt_archive_backend_free|rt-archive backend-free (core names no gated backend)|tree|test|buildtree|-|1"
      "run_webview_dynload|webview dynload (engine stays behind dlopen)|tree|test|buildtree|-|0"
      "run_jit_shape_set|jit shape set (the subset still covers every op)|binary|check,dev,test|light|-|3"
      "run_doctest_skips|doctest skips (a skip is justified, or says why)|binary|check,dev,test|light|-|3"
      "run_diff_vm_jit shape|vm/jit symmetry (the op cover + what the branch touched)|binary|dev,test|-|reduced|15"
      "run_diff_vm_jit full|vm/jit symmetry (every test file)|binary|test|gc|heavy|116"
      "run_vm_cases gc|vm_cases (frozen expected, + the two GC axes)|binary|test|light|-|47"
      "run_codegen_backends|codegen backends (-O0, fast vs --vm)|binary|dev,test|light|-|24"
      "run_gen_frames probes|generator frames (probes == frozen on both engines)|binary|dev,test|light|-|12"
      "run_gen_frames full|generator frames (the probes under the GC axes, and built)|binary|test|gc|heavy|42"
      "run_scope_agreement|scope agreement (the compiler resolves names as resolve.h does)|binary|test|light|heavy|15"
      "run_lowering_diff|lowering diff (a statement in a fn, a generator and an effect body)|binary|test|light|heavy|65"
      "run_difftest|difftest (generated corpus)|binary|test|diff|heavy|143"
      "run_difftest_refs|difftest (refcount lane)|binary||leak|-|146"
      "run_leak_fuzz|leak-fuzz (corpus RC-leak regression)|binary||diff|-|146"
      "run_leak_abort|leak-abort (GAP5 loud detector smoke)|binary|test|light|-|1"
      "run_leak_abort_suite|leak-abort-suite (corpus inflated-RC, throw-paths)|binary|test|leak|heavy|139"
      "run_gc_stress|gc-stress (collect every alloc; jit conservative, vm + jit refcount-seeded)|binary|test|gc|heavy|89"
      "run_leak_battery|rc-leak battery (quiescent audit per pattern)|binary|test|gc|heavy|31"
      "run_embed_cli|ctest (CLI entries, binary only)|tree|dev|-|local|20"
      "run_embed|ctest (embedding smokes)|tree|test|buildtree|-|60"
      "run_languages_smoke|languages smoke (pl0, a few mini-culebra samples)|binary|dev|-|-|2"
      "run_languages|languages (front ends vs their oracles)|binary|test|light|heavy|13"
      "run_culebra_test_self|culebra-test self|binary|check,dev,test|light|-|0"
      "run_unit_runner_sweep sliced|culebra-test sweep (tests/*.cul as session units, twenty to a process)|binary|check|-|-|8"
      "run_unit_runner_sweep|culebra-test sweep (tests/*.cul as session units)|binary|dev,test|light|-|11"
      "run_examples_sweep|examples sweep (the suites under examples/ and kauai/)|binary|check,dev,test|light|-|8"
      "run_isolate|isolate (jit + VM)|binary|dev,test|light|-|5"
      "run_aot_hygiene|AOT hygiene (no checkout, cache prune, TMPDIR, webview link)|binary|test|aot|-|6"
      "run_aot_sweep sample|AOT (== vm, every tenth file)|binary|test|-|local|25"
      "run_aot_sweep full|AOT (== vm, every file)|binary||aot|-|154"
      "run_vm_cases aot|AOT vm_cases (frozen expected, stderr and exit code)|binary|test|aot|-|14"
      "run_aot_axes|AOT axes (arguments, feature axes, link portability, baked preamble)|binary|test|aot|-|20"
      "run_wrap_test|wrap (extended binary, 3 backends)|tree|test|wrap|wrap|0"
    )

    # What the table must say about itself. These are the invariants the
    # comments used to ask a reader to maintain: a phase that reaches no CI
    # shard is a phase CI silently stopped running, and a build-tree phase in
    # a binary-only shard fails on the downloaded artifact rather than here.
    gate_table_selftest() {
        local row fn label needs tiers ci gate cost bad=0 cmd
        for row in "${gate_rows[@]}"; do
            IFS='|' read -r fn label needs tiers ci gate cost <<< "$row"
            [[ -n "$fn" ]] || continue
            read -r -a cmd <<< "$fn"
            declare -F "${cmd[0]}" > /dev/null \
                || { echo "gate table: no such phase function: ${cmd[0]}" >&2; bad=1; }
            [[ ",$tiers," != *",test,"* || -n "${ci#-}" || "$gate" == local || "$gate" == reduced ]] \
                || { echo "gate table: $fn is in the full gate but no CI shard" >&2; bad=1; }
            if [[ "$needs" == tree && ",$ci," == *",light,"* ]]; then
                echo "gate table: $fn needs a build tree but rides the binary-only ci-light shard" >&2
                bad=1
            fi
        done
        (( bad == 0 )) || exit 2
    }

    # Run one lane: every row selected by a tier key (dev|test) or a CI shard
    # name, in table order. An empty selection is a typo, not a quiet pass —
    # three ratchets in this tree once ran green while measuring nothing.
    # The rows are iterated as an array rather than read from a pipe: a phase
    # that reads stdin would otherwise swallow the rest of the table and the
    # lane would end early, quietly, having run a prefix of itself. (It did —
    # `just check` ran eight of eleven phases and said nothing.)
    run_lane() {
        local sel="$1" row fn label needs tiers ci gate cost n=0 ran=0 cmd budget=0 start=$SECONDS
        gate_table_selftest
        for row in "${gate_rows[@]}"; do
            IFS='|' read -r fn label needs tiers ci gate cost <<< "$row"
            [[ -n "$fn" ]] || continue
            case "$sel" in
              check|dev|test) [[ ",$tiers," == *",$sel,"* ]] || continue ;;
              *)        [[ ",$ci," == *",$sel,"* ]] || continue ;;
            esac
            case "$gate" in
              heavy) [[ -z "${CULEBRA_TEST_SKIP_HEAVY:-}" ]] || continue ;;
              reduced) [[ "$sel" != test || -n "${CULEBRA_TEST_SKIP_HEAVY:-}" ]] || continue ;;
              wrap)  [[ -n "${CULEBRA_TEST_WRAP:-}" || "$sel" == wrap ]] || continue ;;
            esac
            n=$((n + 1))
            # CULEBRA_GATE_DRYRUN prints the lane instead of running it: what a
            # retiering changed, and the budget a lane is expected to cost.
            if [[ -n "${CULEBRA_GATE_DRYRUN:-}" ]]; then
                printf '%s\t%ss\t%s\n' "$fn" "$cost" "$label"
                continue
            fi
            budget=$((budget + cost))
            read -r -a cmd <<< "$fn"
            # stdin from /dev/null, as the sweeps inside the phases already take
            # it: a phase that reads a terminal's stdin waits on the person who
            # started the gate, and one that reads a pipe nobody closes waits
            # forever.
            phase "$label"; "${cmd[@]}" < /dev/null
            ran=$((ran + 1))
        done
        (( n > 0 )) || { echo "gate table: lane '$sel' selected no phase" >&2; exit 2; }
        # Selected and ran have to be the same number. They were not once, and
        # the lane said nothing: the loop read its rows from a pipe and a phase
        # that read stdin consumed the rest of them.
        if [[ -z "${CULEBRA_GATE_DRYRUN:-}" ]] && (( ran != n )); then
            echo "gate table: lane '$sel' selected $n phases and ran $ran" >&2
            exit 2
        fi
        # Reported, not gated: wall-clock on a loaded machine runs 1.5-2x the
        # same lane's uncontended time, so this says whether the lane still
        # costs what the table claims without failing anyone's build over the
        # other session's ccache. The population behind the claim is what
        # check-gate-budget holds.
        [[ -n "${CULEBRA_GATE_DRYRUN:-}" ]] \
            || echo "lane $sel: $n phases, $((SECONDS - start))s against a ${budget}s budget"
    }
    # Run the rows a word names (`just phase`): each word has to be part of
    # some row's function or label, and a row runs once however many name it.
    # No tier, shard or heavy filter applies — naming a row is asking for it.
    run_named() {
        local row fn label rest word hit cmd start=$SECONDS
        local -a picked=()
        gate_table_selftest
        for word in "$@"; do
            hit=0
            for row in "${gate_rows[@]}"; do
                IFS='|' read -r fn label rest <<< "$row"
                [[ "$fn|$label" == *"$word"* ]] || continue
                hit=1
                [[ " ${picked[*]-} " == *" ${fn// /:} "* ]] || picked+=("${fn// /:}")
            done
            (( hit )) || { echo "gate table: no phase matches '$word'" >&2; exit 2; }
        done
        for row in "${gate_rows[@]}"; do
            IFS='|' read -r fn label rest <<< "$row"
            [[ " ${picked[*]} " == *" ${fn// /:} "* ]] || continue
            read -r -a cmd <<< "$fn"
            phase "$label"; "${cmd[@]}" < /dev/null
        done
        echo "phases: ${#picked[@]} ran in $((SECONDS - start))s"
    }
    backend="{{BACKEND}}"
    case "$backend" in
      only:*)
        read -r -a words <<< "${backend#only:}"
        run_named "${words[@]}"
        phase "done"; echo "test OK (${backend#only:})"
        ;;
      # Order: cheap tests first, then AOT (slowest + most env-sensitive,
      # so a failure there shouldn't mask matcher regressions).
      # CULEBRA_TEST_SKIP_HEAVY skips the platform-independent heavy phases
      # (the generated difftest and its refcount lane, the gc-stress sweep, the
      # per-test AOT links, and the compiler-only checks: lowering diff, scope
      # agreement). CI sets it on the slow macOS runner — those run on
      # Linux CI and in local dev. It also takes the vm/jit sweep down to the
      # op cover (the `reduced` row), which is not platform-independent: an
      # arm64-only break in a file outside the cover goes unseen on a push.
      # The wrap row is opt-in rather than skip-by-flag: wrap rebuilds the
      # whole tree, which doubled this gate, and only a wrap/CMake/AOT change
      # can break it. Ubuntu CI runs it as its own lane (`_run-tests wrap`);
      # locally use `just test wrap` or CULEBRA_TEST_WRAP=1.
      all)
        run_lane test
        phase "done"; echo "test OK"
        ;;
      # Inner-loop core: the vm==JIT correctness invariant plus the two
      # cheap symmetric suites. No difftest/AOT/embed, so it runs against the
      # no-LTO build-dev/ binary too (see `test-dev`). This is the green-light
      # check after a single edit; `all` is the pre-commit gate.
      # The edit-by-edit tier: the source and IR ratchets, and the whole
      # assertion corpus on the executor. Everything in it is cheap
      # enough to run on every save, and between them they answer "did I break
      # what this tree already says" — 8,539 assertions for 11 seconds.
      check)
        run_lane check
        phase "done"; echo "test OK (check)"
        ;;
      # Inner-loop core, and the only gate `just land` puts in front of master.
      # Runs against the no-LTO build-dev/ binary (see `test-dev`).
      fast)
        run_lane dev
        phase "done"; echo "test OK (fast)"
        ;;
      # Single-phase modes for focused debugging. aot and wrap are CI shard
      # names too, so they route through the table like the shards below.
      jit)    run_jit ;;
      embed)  run_embed ;;
      isolate) run_isolate ;;
      languages) run_languages ;;
      # CI shards: ci.yml splits the full gate across parallel Ubuntu jobs —
      # the build job runs ci-buildtree against its build tree, and the lane
      # matrix runs ci-light/ci-diff/ci-leak/ci-gc/aot/wrap against the downloaded
      # binary. The `ci` column of the table decides membership, and
      # gate_table_selftest fails a full-gate phase that reaches no shard, so
      # the union can no longer drift away from the gate by hand.
      # ci-buildtree is where the build-tree phases (runtime archives, driver
      # objects, ctest executables) and the source-only ratchets meet.
      aot|wrap|ci-buildtree|ci-light|ci-diff|ci-leak|ci-gc)
        run_lane "${backend#ci-}"
        phase "done"; echo "test OK ({{BACKEND}})"
        ;;
      *) echo "test: unknown backend '{{BACKEND}}' (expected: all|check|fast|jit|aot|embed|isolate|languages|wrap|ci-buildtree|ci-light|ci-diff|ci-leak|ci-gc)" >&2; exit 2 ;;
    esac

# Run the doctest examples in the public docs on both engines. Both en
# and ja are run — their code blocks are mostly shared but a few string
# literals are localized, so ja needs its own pass. Not part of `just test` —
# run it when docs change. The self-test fixture under tests/doctest/ guards
# the runner itself. LANE=vm|jit|all (default all); every block is an example
# a reader will run, so both engines have to agree on what it prints. The dev
# binary runs them in seconds and under 2 GB; CI runs them again on a release
# binary (doctest-ubuntu), with the C++ examples (`check-docs-cpp`).
[doc("Run ` ```culebra ` doctest blocks in docs/ (VM + JIT)")]
[group("test")]
doctest LANE="all": dev
    @BIN=./build-dev/culebra just _doctest {{LANE}}

# The lanes alone, against $BIN. Split out so CI can run them against a
# downloaded binary without the prerequisite above building a tree of its
# own — the same BIN= seam `_run-tests` uses.
[private]
_doctest LANE="all":
    #!/usr/bin/env bash
    set -euo pipefail
    BIN="${BIN:-./build/culebra}"
    # The call area's rule on every block the JIT lane lowers, as `_run-tests`
    # checks it on the rest of the gate's programs.
    export CULEBRA_JIT_CHECK_CALL_AREA=1
    bash tools/checks/check_call_area_live.sh "$BIN"
    # One process per core: the JIT lane compiles an LLVM module per block, so
    # serially it is minutes against seconds for the other lane. The runner
    # keeps the report in source order whatever the shards finish in.
    JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)}"
    # The JIT lane compiles about 880 modules; the gate's shared object cache
    # turns that into links on every run after the first (misc/gate_jit_cache.sh).
    fallback="${TMPDIR:-/tmp}/culebra-doctest-jit.$$"
    trap 'rm -rf "$fallback"' EXIT
    source misc/gate_jit_cache.sh "$fallback"
    export CULEBRA_JIT_CACHE="$jit_cache"
    run_lane() {
      local label="$1"; shift
      echo ">>> doctest ($label)"
      # The summary is the last line and the per-block FAIL lines go to stdout
      # with it, so keep only the summary on success and print everything on
      # failure — tailing unconditionally drops the whole report.
      local out
      if out=$({{nice_cmd}} "$BIN" test --doc --jobs "$JOBS" "$@" tests/doctest docs); then
        printf '%s\n' "$out" | tail -1
      else
        printf '%s\n' "$out"
        return 1
      fi
    }
    case "{{LANE}}" in
      vm)     run_lane vm --vm ;;
      jit)    run_lane jit --jit ;;
      all)    run_lane vm --vm; run_lane jit --jit ;;
      *) echo "doctest: unknown lane '{{LANE}}' (expected: vm|jit|all)" >&2; exit 2 ;;
    esac

# Rewrite the signature index inside docs/quick-guide.md and
# docs/quick-guide.ja.md from language.md and stdlib.md, so the context pack
# never becomes a second copy of the reference that can drift. The same pass
# writes tools/checks/api_surface.txt — the whole documented surface, which
# check-api-coverage measures against, since the pack itself lists only the
# namespaces it carries inline. `check-quick-guide` is the CI gate for both.
[doc("Regenerate the signature index in docs/quick-guide.md (en+ja)")]
[group("docs")]
gen-quick-guide: dev
    ./build-dev/culebra --vm misc/gen_quick_guide.cul

[doc("Fail if the quick-guide index or tools/checks/api_surface.txt is stale")]
[group("docs")]
check-quick-guide: dev
    @BIN=./build-dev/culebra just _check-quick-guide

# The check alone, against $BIN — for the callers that already have a binary
# (test-dev's build-dev/, CI's downloaded artifact) and must not trigger the
# `dev` prerequisite above.
[private]
_check-quick-guide:
    @"${BIN:-./build/culebra}" --vm misc/gen_quick_guide.cul --check

# Differential test: generate the template-combinator corpus (tools/difftest)
# and assert --vm == --jit byte-for-byte over every case. Enumerates
# the full current divergence population in one run; exits non-zero on any
# asymmetry. AOT is covered transitively (`just test` asserts aot == jit).
[doc("Differential test over the generated corpus (--vm vs --jit)")]
[group("test")]
difftest: build
    tools/difftest/run.sh ./build/culebra

# Release-to-release differential: the same corpus under a previous release's
# binary and under this build, each on its own default engine, with every
# behavioural change named in tools/difftest/release_diff_allow.txt. CI runs
# this on every master push against the latest published binary; locally it
# takes the baseline as an argument, e.g.
#   just release-diff /tmp/culebra-v0.2.0/culebra
# (a release binary is built on ubuntu-latest and needs its glibc, so on an
# older distro build the tag instead — the script only wants an executable).
[doc("Diff this build against a previous release over the generated corpus")]
[group("test")]
release-diff BASELINE: build
    tools/difftest/release_diff.sh {{BASELINE}} ./build/culebra

# Leak-fuzz gate: reuse the difftest corpus (each case is a re-runnable thunk)
# as an RC-leak oracle — run every case under CULEBRA_GC_NEVER (backstop off)
# and flag cases whose live-object growth exceeds each lane's baseline. Fails
# on any NEW leak vs tools/difftest/leak_baseline.txt (a regression gate; the
# JIT still has a known carve-out leak set the ownership work is closing).
# Regenerate the baseline with `just leak-fuzz-update` after fixing leaks.
[doc("Leak-fuzz gate: new JIT RC leaks vs baseline (tools/difftest/leak.sh)")]
[group("test")]
leak-fuzz: build
    tools/difftest/leak.sh ./build/culebra

# GAP5 loud leak detector. Run a script under CULEBRA_GC_LEAK_ABORT=1: at the
# teardown quiescent point the JIT audits for inflated-RC leaks and, if any
# survive, aborts with each leaked object's allocation birth site (backtrace).
# Best paired with CULEBRA_GC_NEVER=1 so the backstop doesn't reclaim the
# residue first. Use this to localize a leak the corpus gate (leak-fuzz)
# reports. With no FILE, runs the 3-case detector smoke test.
#
# Any build gives the same verdict: the audit marks the live set from the
# precise roots, never the machine stack.
[doc("Run a script under the GAP5 loud inflated-RC leak detector (birth-site abort)")]
[group("test")]
leak-abort FILE='': dev
    #!/usr/bin/env bash
    if [ -z '{{FILE}}' ]; then
        tools/difftest/leak_abort.sh ./build-dev/culebra
    else
        CULEBRA_GC_NEVER=1 CULEBRA_GC_LEAK_ABORT=1 ./build-dev/culebra --jit '{{FILE}}'
    fi

[doc("Regenerate the leak-fuzz baseline (tools/difftest/leak_baseline.txt)")]
[group("test")]
leak-fuzz-update: build
    tools/difftest/leak.sh ./build/culebra --update-baseline

# Suite-wide GAP5 gate: run the whole difftest corpus under the loud inflated-RC
# audit (CULEBRA_GC_LEAK_ABORT=1) and fail on any acyclic RC leak whose case
# label is not in tools/difftest/leak_abort_allow.txt. Unlike leak-fuzz (growth-
# based, skips throwing cases), this measures the throw-path leaks too.
[doc("Suite-wide GAP5 gate: corpus inflated-RC leaks vs allowlist (throw-paths)")]
[group("test")]
leak-abort-suite: build-gate
    tools/difftest/leak_abort_suite.sh ./build-gate/culebra

[doc("Regenerate the leak-abort allowlist (tools/difftest/leak_abort_allow.txt)")]
[group("test")]
leak-abort-suite-update: build-gate
    tools/difftest/leak_abort_suite.sh ./build-gate/culebra --update-allowlist

# Microbenchmark regression check: every tests/perf/*.cul on the VM
# and the JIT, asserts speedup meets the per-bench `# perf: min_speedup N`
# directive declared in the file header. Not part of `just test`
# because runtimes are noisy and machine-dependent.
[doc("Microbench regression check (per-bench thresholds in tests/perf/*.cul)")]
[group("test")]
perf: build
    ./tests/perf/run.sh

# Primitive-cost table in absolute ns/op (call forms, property access,
# allocation, type annotations) on both engines. No thresholds and nothing
# fails: it is a before/after instrument for runtime optimization work, where
# `just perf`'s VM/JIT *ratio* cannot see a change that speeds up both lanes
# (and goes red when it speeds up one more than the other).
[doc("Primitive-cost table in ns/op on both engines (report, not a gate)")]
[group("bench")]
bench-ops iterations="1000000": build
    @echo "=== VM executor ==="
    ./build/culebra --vm tools/bench/ops.cul {{iterations}}
    @echo ""
    @echo "=== JIT ==="
    ./build/culebra --jit tools/bench/ops.cul {{iterations}}

# One physics step written four ways that do the same arithmetic (the
# checksums are printed, and must agree), to price what a 2D vector class
# costs against hand-written scalars. The gap between the scalar floor and
# the operator form is what an unboxed representation has to close; the
# no-allocation row splits it into the half the representation takes and the
# half an inliner takes. Report, not a gate.
[doc("Vector-class vs scalar physics loop in ns/step on both engines (report, not a gate)")]
[group("bench")]
bench-vector-loop steps="1000000": build
    @echo "=== VM executor ==="
    ./build/culebra --vm tools/bench/vector_loop.cul {{steps}}
    @echo ""
    @echo "=== JIT ==="
    ./build/culebra --jit tools/bench/vector_loop.cul {{steps}}

# The same five small programs on both engines and on seven other language
# runtimes, in milliseconds. `just perf` measures the VM against the JIT,
# which cannot say whether either is fast in absolute terms; this says it in
# a unit a reader already has a feel for. Two tables: "wall" (one run, start
# to exit) and "compute" (startup and JIT compile differenced out of a run
# at a larger size). A runtime that is not installed is reported as "-".
# Report, not a gate.
[doc("Five programs on both engines vs. other language runtimes (report, not a gate)")]
[group("bench")]
bench-langs reps="3": build
    ./tools/bench/langs/run.sh --reps {{reps}}

# Tensor against PyTorch on this machine: a GPT training step, single ops,
# and a transformer block forward, in alternating rounds with the ratio
# per row. Rows without torch installed report Culebra alone.
[doc("Tensor vs. PyTorch: GPT training step, single ops, transformer block (report, not a gate)")]
[group("bench")]
bench-tensor device="gpu" rounds="5": build
    ./benchmarks/tensor/run.sh --device {{device}} --rounds {{rounds}}

# Audio.Graph's engine alone (include/stdlib/audio.h), built in seconds
# without culebra: run it before the dev build when audio.h changes. With a
# ref, this checkout against that one, per graph: whether the samples are the
# same, and ns a sample now over then (against HEAD itself it shows the noise
# floor). tools/bench/audio_graph/bench.cc says what it reads.
[doc("Audio.Graph's engine: samples and ns a sample per graph, or against a ref (report, not a gate)")]
[group("bench")]
bench-audio-graph ref="":
    tools/bench/audio_graph/run.sh {{ref}}

# Smoke: run microgpt 5 training steps (no inference) on both compiled
# lanes to catch regressions in the value-ownership / special-method
# dispatch paths that the unit tests don't exercise at scale.
[doc("Run microgpt 5 training steps on both compiled lanes (large-scale smoke)")]
[group("bench")]
smoke-microgpt: build fetch-names
    ./build/culebra --vm benchmarks/microgpt/microgpt.cul 5 0 > /dev/null
    ./build/culebra --jit benchmarks/microgpt/microgpt.cul 5 0 > /dev/null
    @echo "smoke-microgpt OK: 5 steps completed on both compiled lanes"

# Opens a real window, so it is out of `just test` (and out of tests/*.cul,
# which that sweeps) — but the window backend is the one thing CI cannot fully
# answer, so it needs a command to run by hand. Same script the CI jobs call.
[doc("Drive the Webview event loop on both backends (opens a window)")]
[group("test")]
smoke-webview: build
    misc/aot_axes/probe_webview_window.sh ./build/culebra

# Download Karpathy's names dataset for benchmarks/microgpt.
[group("bench")]
fetch-names:
    #!/usr/bin/env bash
    set -euo pipefail
    path=benchmarks/microgpt/names.txt
    if [[ -s "$path" ]]; then
      echo "$path already present ($(wc -l < "$path") lines)"
      exit 0
    fi
    mkdir -p benchmarks/microgpt
    url='https://raw.githubusercontent.com/karpathy/makemore/988aa59/names.txt'
    echo "fetching $url"
    curl -fsSL "$url" -o "$path"
    echo "saved $path ($(wc -l < "$path") lines)"

# Download MNIST IDX files for benchmarks/mnist.
[group("bench")]
fetch-mnist:
    #!/usr/bin/env bash
    set -euo pipefail
    out=benchmarks/mnist/data
    mkdir -p "$out"
    primary='https://storage.googleapis.com/cvdf-datasets/mnist'
    fallback='https://ossci-datasets.s3.amazonaws.com/mnist'
    for f in train-images-idx3-ubyte.gz train-labels-idx1-ubyte.gz \
             t10k-images-idx3-ubyte.gz  t10k-labels-idx1-ubyte.gz; do
      if [[ -s "$out/$f" ]]; then
        echo "$out/$f already present"
        continue
      fi
      echo "fetching $f"
      curl -fsSL "$primary/$f" -o "$out/$f" \
        || curl -fsSL "$fallback/$f" -o "$out/$f"
    done
    echo "MNIST data ready in $out"

# The book's own train splits (TinyStories 2.2 GB, OpenWebText 11.9 GB) are
# deliberately not fetched -- see that package's README for why they cannot
# run here.
# Download the ~325 MB of corpora examples/deep-learning/deep-learning-from-scratch-6 uses.
[group("bench")]
fetch-llm-data:
    #!/usr/bin/env bash
    set -euo pipefail
    out=examples/deep-learning/deep-learning-from-scratch-6/data
    mkdir -p "$out"
    upstream='https://raw.githubusercontent.com/oreilly-japan/deep-learning-from-scratch-6/main'
    hub='https://huggingface.co/datasets/koki0702/zero-llm-data/resolve/main'
    fetch() {
      if [[ -s "$out/$2" ]]; then
        echo "$out/$2 already present"
        return
      fi
      echo "fetching $2"
      curl -fsSL "$1" -o "$out/$2"
    }
    fetch "$upstream/codebot/tiny_codes.txt"          tiny_codes.txt
    fetch "$upstream/codebot/tiny_codes.bin"          tiny_codes.bin
    fetch "$upstream/codebot/tiny_codes_sft.json"     tiny_codes_sft.json
    fetch "$upstream/storybot/tiny_stories_dpo.json"  tiny_stories_dpo.json
    fetch "$hub/storybot/tiny_stories_valid.txt"      tiny_stories_valid.txt
    fetch "$hub/webbot/owt_valid.txt"                 owt_valid.txt
    echo "LLM corpora ready in $out"

# Check vendor/* submodules for upstream updates (dry-run by default).
# Pass `--run` to actually check out the latest commit for outdated ones
# (working tree only — review + rebuild + test before committing).
[group("vendor")]
vendor-update *extra:
    ./tools/vendor_update.sh {{extra}}

# Build the browser playground (wasm via emscripten, no LLVM — the bytecode
# VM's executor is its engine) into site/playground/. Artifacts are committed —
# .github/workflows/pages.yml uploads site/ to Pages as-is, so this is the only
# place they are produced.
# Needs emsdk (default ~/Projects/emsdk, override with EMSDK_DIR).
[group("site")]
[doc("Build the browser playground (wasm) into site/playground/")]
site-build:
    ./playground/build.sh

# The third-party front end (CodeMirror, xterm) as one bundle each under
# playground/vendor/, from the versions pinned in its package.json. Needs
# node and npm. Outputs are committed, like the wasm; rerun after changing a
# pin, then `just site-build` (or copy-frontend.sh) to carry them to site/.
# The build is reproducible, so running this on an unchanged tree leaves no
# diff — which is also how to check that the committed bundle is what the
# pins say. `just vendor-update` is what reports a release newer than a pin.
[group("site")]
[doc("Bundle the playground's vendored libraries into playground/vendor/")]
site-vendor:
    ./playground/vendor.sh

# Run the committed wasm and hold it to the native executor. Separate from
# site-build because it checks the artifact that ships rather than the one just
# produced — the CI job runs it on every push, where no emsdk exists and the
# committed .wasm is all there is. Every case runs twice in one instance, which
# is the page's own shape and the only one that sees state a run leaves behind.
[group("site")]
[doc("Check the committed playground wasm against native --vm")]
check-playground bin="./build/culebra":
    node tools/playground/smoke.mjs {{bin}}
    node tools/playground/studio_test.mjs {{bin}}
    node tools/playground/mixer_test.mjs
    node tools/playground/midi_test.mjs
    node tools/playground/page_test.mjs
    node tools/playground/share_link_test.mjs
    node tools/playground/project_test.mjs

# build.sh's copy step, replayed without emsdk: the frontend files it cps,
# the version it stamps into index.html, and the examples it mirrors, each
# against the committed copy under site/playground/. The wasm is out of its
# scope on purpose — a stale engine is a rebuild decision, not a forgotten
# copy. Part of check-generated, so an edit to playground/ that did not run
# `just site-build` cannot land.
[group("site")]
[doc("Verify site/playground/ is what build.sh would copy from playground/")]
check-site-playground-sync:
    tools/checks/check_site_playground_sync.sh

[group("site")]
[doc("Serve site/ locally (run `just site-build` first if the playground needs rebuilding)")]
site-serve port="8000":
    #!/usr/bin/env bash
    set -euo pipefail
    # Static files come out the same from either build, so take the one this
    # tree has: a topic worktree has `just dev`'s, the main tree `just build`'s.
    for bin in ./build-dev/culebra ./build/culebra; do
      if [ -x "$bin" ]; then exec "$bin" serve -p {{port}} -d site; fi
    done
    echo "site-serve: no culebra here -- run \`just dev\` or \`just build\` first" >&2
    exit 1

# The committed pages under site/ are what GitHub Pages serves, and both name
# the version: the Playground's is stamped by build.sh from include/culebra.h,
# the landing page's is hand-written (it has no build step). Either way a bump
# can land with a served page still naming the old version and nothing else
# would notice — the wasm is unaffected, so no build breaks. This compares them
# directly and needs no toolchain (CI gate).
[group("site")]
[doc("Verify the served pages name the current version")]
check-site-version:
    #!/usr/bin/env bash
    set -euo pipefail
    want=$(sed -n 's/^#define CULEBRA_VERSION "\([^"]*\)"/\1/p' include/culebra.h)
    [ -n "$want" ] || { echo "no CULEBRA_VERSION in include/culebra.h" >&2; exit 1; }
    fail=0
    check() {  # $1 = file, $2 = sed script yielding its version, $3 = how to fix
        local got; got=$(sed -n "$2" "$1")
        [ "$want" = "$got" ] && return
        echo "$1 says v${got:-<none>}, but include/culebra.h says v$want" >&2
        echo "  $3" >&2
        fail=1
    }
    check site/playground/index.html \
          's|.*<title>culebra Playground v\([^<]*\)</title>.*|\1|p' \
          'run `just site-build` and commit site/playground/index.html'
    check site/index.html \
          's|.*<span class="ver">v\([^<]*\)</span>.*|\1|p' \
          'run `just sync-site-version`'
    [ "$fail" = 0 ] || exit 1
    echo "site version OK (v$want)"

# check-site-version's twin, for the page it can only complain about: the
# Playground's version arrives with `just site-build`, but the landing page has
# no build step, so without this a bump means hand-editing a string the gate
# then catches after the fact. Needs no toolchain either, so a release can run
# it anywhere.
[group("site")]
[doc("Rewrite the version site/index.html names from include/culebra.h")]
sync-site-version:
    #!/usr/bin/env bash
    set -euo pipefail
    want=$(sed -n 's/^#define CULEBRA_VERSION "\([^"]*\)"/\1/p' include/culebra.h)
    [ -n "$want" ] || { echo "no CULEBRA_VERSION in include/culebra.h" >&2; exit 1; }
    # Not `sed -i`: its in-place syntax differs between BSD and GNU, the same
    # reason playground/build.sh stamps through a temporary file.
    sed 's|<span class="ver">v[^<]*</span>|<span class="ver">v'"$want"'</span>|' \
        site/index.html >site/index.html.tmp
    mv site/index.html.tmp site/index.html
    grep -q "<span class=\"ver\">v$want</span>" site/index.html ||
      { echo "site/index.html has no <span class=\"ver\"> to stamp" >&2; exit 1; }
    echo "site/index.html names v$want"

# The Core-IR front ends in examples/languages/ against their oracles
# (PL/0's own interpreter, `node`, culebra itself, a frozen `go run`, `lua`).
# Part of `just test` and of every other lane; this recipe is the standalone
# way in, against the build-dev/ binary. An arm whose oracle is not installed
# is skipped.
[group("test")]
[doc("Run the examples/languages front ends against their oracles")]
check-languages: dev
    @BIN=./build-dev/culebra just _run-tests languages
