# Deployment: Binaries, Embedding, Wrapping

Three ways to get Culebra code running beyond a plain `culebra` run:
a standalone AOT binary (`culebra build`), an embedded VM/JIT
inside a C++ host, and an extended `culebra` binary that exposes your
own C++ classes as builtins (`culebra wrap`). They share one runtime
archive layout, described once in [§4](#4-shared-runtime-archive-layout)
and cross-referenced from each chapter.

Contents
--------

1. [Standalone binary build (`culebra build`)](#1-standalone-binary-build-culebra-build)
2. [Embedding Culebra in a C++ host](#2-embedding-culebra-in-a-c-host)
3. [Wrapping C++ libraries (`culebra wrap`)](#3-wrapping-c-libraries-culebra-wrap)
4. [Shared runtime archive layout](#4-shared-runtime-archive-layout)

The development subcommands — `test`, `lint`, `fmt` and `dap` — are the
subject of [`tooling.md`](tooling.md) instead.

## 1. Standalone binary build (`culebra build`)

`culebra build` compiles a `.cul` source into a standalone executable
via LLVM AOT codegen + system `cc` for the link step. No LLVM runtime
is embedded in the produced binary — the dependency surface is just
`libc++` / `libSystem` (macOS) or `libstdc++` / `libc` (Linux), plus
`Accelerate` / BLAS when the program references `Tensor`.

```sh
culebra build path/to/program.cul -o ./program
./program [args...]
```

The default invocation targets the host platform.

### Host requirements

Running a script needs nothing beside the `culebra` binary, and neither
does `--jit` — the LLVM that compiles the code is inside it. `culebra
build` is the one subcommand that reaches outside: the codegen is
in-process, but a link needs the platform's object-file plumbing, which
a machine that has never built anything does not have. `build` checks
before compiling anything, and on a terminal offers to install what is
missing rather than only naming it.

| Host | What the link step needs | How to get it |
|---|---|---|
| macOS | Xcode Command Line Tools — the `cc` shim in `/usr/bin` is not it, and the SDK stubs it brings are what a Mach-O links `libSystem` against | `culebra toolchain install` (starts Apple's installer), or `xcode-select --install` |
| Linux | `cc`, libstdc++ and the C runtime startup files | `sudo apt install g++` (Debian/Ubuntu), `sudo dnf install gcc-c++` (Fedora) |
| Windows | the mingw CRT objects and static libraries — **no compiler and no linker** | `culebra toolchain install` (~8 MB) |

Nothing else: the archives an AOT link needs, third-party statics
included, come out of the `culebra` binary itself ([§4](#4-shared-runtime-archive-layout)).
The one library still linked from the system is zlib, which a program
using `Http`, `Compress` or `to_png` reaches through `-lz` — already
present on macOS and in the Windows kit, but on Linux the linker's
`libz.so` symlink lives in the dev package (`sudo apt install
zlib1g-dev`, `sudo dnf install zlib-devel`).

Linux is the one host culebra will not install for: a C++ toolchain
there belongs to the distribution's package manager and needs root, and
running `sudo` on a user's behalf is not something a compiler should do.
`culebra toolchain install` prints the one command for the distro and
stops.

### `culebra toolchain`

```sh
culebra toolchain status                  # what is here, and whether a link can happen
culebra toolchain install                 # get what is missing
culebra toolchain install --from <zip>    # a kit built locally, instead of the release's
culebra toolchain uninstall               # remove what culebra installed
```

On Windows, `install` fetches the kit published with the release whose
version this binary reports, checks it against the digest published
beside it, and unpacks it into

```
%LOCALAPPDATA%\culebra\toolchain\<version>\
```

Nothing is elevated, no `PATH` is edited and no registry key is written;
`uninstall` is a removal of that directory, and deleting it by hand does
the same thing. Kits are per-version because the kit's libstdc++ has to
be the one this binary's embedded runtime archives were compiled against
— `install` refuses a kit whose manifest names a different version, and
upgrading culebra means installing the kit that came with it.

Elsewhere `install` is a thin thing: on macOS it starts Apple's Command
Line Tools installer (a GUI flow this process cannot wait on, so it
hands over and asks you to re-run the build), and on Linux it prints the
package command. `uninstall` there reports that culebra installed
nothing to remove.

### Why Windows needs no compiler

Windows ships no toolchain at all, and what an AOT link is missing there
is a linker, not a compiler: `culebra build` emits its own object
in-process. So the linker is inside the binary — culebra links lld into
itself, on top of the LLVM it already carries for the JIT — and what the
kit supplies is only the mingw half of a link: the CRT objects,
libstdc++/libgcc, and the Win32 import libraries.

Sharing that LLVM is what makes it cheap, and the alternatives were
measured rather than assumed. MSYS2's `ld.lld.exe` is 5.7 MB of program
linked against a 147 MB `libLLVM` DLL, so a kit shipping it measured
55 MB compressed. A standalone lld built against the same static
archives needs no DLL, but shares nothing with the binary beside it and
came out at 41 MB compressed. Linking lld into `culebra` costs the
download 23 MB — more than the 4 MB of lld archives, because lld's COFF
driver references every LLVM backend and so drags them all in — and
leaves the kit at 8 MB. Whoever runs `culebra build` therefore fetches
about 60 MB in total rather than 84 MB, at the price of 23 MB to
everyone who never runs it.

The kit is packed at release time out of the same MSYS2 UCRT64 tree that
compiled the runtime archives inside the binary
(`misc/windows_toolchain/pack_windows_toolchain.sh`), which is what makes their libstdc++
match by construction rather than by a version comparison someone has to
get right. It records the linker command line that toolchain's C++
driver would build (`link-recipe.txt`), and culebra splices its own
objects and feature libraries into the middle of it — so the link
culebra performs is the one the driver would have performed, without
the driver.

UCRT64 rather than another MSYS2 environment: the same libstdc++ ABI
(UCRT64's clang sits on GCC's libstdc++; CLANG64's is libc++, a
different ABI) and the same C runtime. lld rather than GNU ld because
only lld dead-strips a PE the way the ELF and Mach-O linkers do — GNU ld
keeps every function's unwind record, and each record keeps its
function, so `--gc-sections` would leave the whole runtime archive in
every program.

Building Culebra itself from source on Windows is a different matter and
does want the full MSYS2 toolchain; [`CONTRIBUTING.md`](../CONTRIBUTING.md)
covers that.

### Options

| Flag | Description |
|---|---|
| `-o <path>` | Output executable path (required). |
| `-O<level>` | Optimization level 0–3 (default 2). |
| `--emit-llvm` | Also write the program's LLVM IR (for debugging). |
| `--keep-symbols` | Keep the symbol table in the output, for debugging (see [Symbol stripping](#symbol-stripping) below). |
| `--error-trace` | List the calls that led to an error, in its report and in `e.trace` (see [Error traces](#error-traces) below). |
| `--licenses <file>` | Also write the licenses of the third-party code the output carries (see [Licenses](#licenses) below). |
| `--no-tls` | Link `Http` without OpenSSL. ~3.9 MB smaller; `https://` and `wss://` then raise `HttpError` (see [Building Http without TLS](#building-http-without-tls) below). |
| `--llama-cpu` | Link `Llama` without its GPU backend: about 42 MB smaller, models run on the CPU only (see [Binaries that run a model](#binaries-that-run-a-model) below). |
| `--icon <file.ico>` | The executable's icon, which its window takes too. Windows only; no effect elsewhere (a macOS app's icon is its bundle's). |
| `--no-console` | Open no console window when the program is started by a double click (see [A window without a console](#a-window-without-a-console) below). Windows only; no effect elsewhere. |
| `--with <ns,...>` | Also link these stdlib namespaces, as if the program named them: for a source it runs with [`Isolate.spawn_source`](stdlib.md#isolatespawn_sourcesource-args-name--source---handle), which can name only what the binary carries (`--with Synth,Audio`). |
| `--target=<triple>` | Cross-compile for the given LLVM triple. |
| `--sysroot=<path>` | Forwarded to `cc` as `--sysroot=`. |
| `--rt-lib=<path>` | Override the runtime archive path (required for cross-compile). |

### Licenses

A built program carries Culebra's runtime and the libraries of the
namespaces it uses, and most of their licenses ask for their notice to be
handed on with a binary. `--licenses` writes those of this program alone
to a file to put beside it (not with `--target` or `--rt-lib`, whose
archive it does not know):

```sh
culebra build game.cul -o game --licenses game-licenses.txt
```

`culebra licenses` prints those of everything in the `culebra` binary
itself, LLVM included. Neither knows what the program brings of its own
(fonts, images, a library added with `culebra wrap` or `--rt-lib`).
Libraries in the public domain, or under terms that ask for no notice, are
not listed.

### A window without a console

A Windows executable that `culebra build` makes is a console program, so a
double click in Explorer opens a console window beside the program's own.
`--no-console` stops that and changes nothing else: started from PowerShell or
`cmd`, the program still writes there and the shell still waits for it and
reads its exit status.

Windows 11 24H2 and later open no console at all (the executable's manifest
asks for it). On an older Windows the program leaves the console as it starts,
so one may show for a moment. Started this way its output goes nowhere, an
uncaught error's report included: a program that must tell its user something
shows it in its window, and one that keeps a log can have the report with
[`Sys.on_uncaught`](stdlib.md#syson_uncaughtf-function---nil).

### Environment overrides

| Variable | Effect |
|---|---|
| `CULEBRA_VERBOSE=1` | Print the object path and full link command. |
| `TMPDIR` | Directory for the intermediate object file (default `/tmp`). |

### Tensor-free and Http-free binaries

Each feature axis force-loads independently (mechanism: [§4](#4-shared-runtime-archive-layout)),
so a program using neither `Tensor` nor `Http` links only the base
archive. Dropping OpenSSL alone is worth ~4.7 MB (a non-Http binary is
~0.3 MB vs ~5.1 MB for an Http one, since OpenSSL is statically
linked). The same gating covers two self-hosted subsystems that link
no external library but carry their own code. The first is the regex
engine (`Regex`, including `re'...'` literals). That axis costs
~0.9 MB — cpp-regexlib plus the namespace's own group, measured as
~0.55 MB of code and ~0.24 MB of tables. It
still needs the weak/strong split even though nothing external is at
stake, because a `__builtin_cpu_supports` runtime-dispatch check inside
it makes the compiler emit a start-up CPUID constructor for whatever
translation unit compiles the engine — leaving that unconditional would
put the constructor in every binary, not just its own code.

The second is Tensor's elementwise kernels, and they are on the axis
for a reason the backend choke does not cover. `culebra::
tensor_eval_node` gates BLAS and Metal, but cpp-tensorlib's
`map_binary` instantiations are pure C++, so nothing external kept them
out — and the generic arithmetic helper reaches them whenever either
operand could be a `Tensor`, which is every binary that does
arithmetic at all. `culebra::tensor_binop` and
`culebra::tensor_inplace_binop` (the lazy `+` and the in-place `+=`
paths) therefore take the same weak/strong split, which is worth
~115 KB — a quarter of a hello.

`culebra::tensor_backward` takes it for a third reason, and that one
is not about size at all. cpp-tensorlib routes allocation and graph
evaluation through hooks the tensor archive installs, so a translation
unit that only builds graphs names no backend — but the kernels it
runs eagerly reach for the device directly, and a VJP asks for one
(`array::xent_bwd`, the fused loss's pullback). Nothing in a
Tensor-free binary can call that: it holds no `Tensor` value to call
it with. A linker does not ask. `-framework Metal` reaches the link
line only when the AST scan reports `Tensor`, and the scan is not what
puts the reference there — the lowering maps the method *names*
`clone`, `backward` and `detach` to these runtime helpers, so a class
of your own with a method so named emits a Tensor arm for it, and
`culebra build` on that program failed on macOS with an undefined
`_MTLCreateSystemDefaultDevice`. (`array::clone()`'s device copy was
the same hole one layer down, and is a runtime hook now rather than a
choke: tl calls `clone` from inside `reshape` and `logsumexp`, where
nothing on culebra's side of the boundary could have gated it.)
`tools/checks/check_rt_archive_backend_free.sh` holds the line, by
forcing every runtime helper live in a dead-strip link of the base
archive on its own and reading what is left undefined.

`Proc`'s fork/exec layer, the PNG/TTF decoders behind
`Canvas.Sprite.from_png` / `Canvas.Font`, and `PEG` (cpp-peglib) link
nothing external either but need no choke of their own: they compile
as plain code reached only through their namespace's dispatch table,
so a program that never names them never links them (mechanism:
[§4](#4-shared-runtime-archive-layout)). For `PEG` that takes one more
step: GCC's SLP vectorizer stores a pair of function pointers from a
16-byte constant and keeps every such constant of a translation unit in
one pool that `-fdata-sections` does not split, so one reachable store
would keep peglib's vtables and actions in every binary. The base
archive is compiled without SLP vectorization (no measured cost on the
AOT benchmarks), and a binary that never names `PEG` carries no peglib
symbol (`nm -C --defined-only` on a `--keep-symbols` build).

Verify with `otool -L` (macOS) / `ldd` (Linux):

```sh
$ culebra build my-program.cul -o /tmp/my-program     # no Tensor use
$ otool -L /tmp/my-program
/tmp/my-program:
        /usr/lib/libc++.1.dylib
        /System/Library/Frameworks/CoreServices.framework/.../CoreServices
        /usr/lib/libSystem.B.dylib
        /System/Library/Frameworks/CoreFoundation.framework/.../CoreFoundation
```

A Tensor user keeps the full archive plus the framework:

```sh
$ otool -L /tmp/microgpt_tensor
/tmp/microgpt_tensor:
        /usr/lib/libc++.1.dylib
        /System/Library/Frameworks/Accelerate.framework/.../Accelerate
        /usr/lib/libSystem.B.dylib
```

### Binaries that run a model

`Llama` (a language model run in the process, see
[`Llama`](stdlib.md#44-llama)) is one more axis. The full downloads have it;
a source build has it only when configured with `-DCULEBRA_ENABLE_LLAMA=ON`.
Such a driver carries the four llama.cpp static libraries, and a program that names `Llama`
links them. A program that does not name it carries none of it, and
`ldd` shows the same libraries as for a `print("hello")` binary
(libc, libm, libgcc_s and libstdc++; llama.cpp is built without OpenMP, so
there is no libgomp). Measured on Linux x86-64 as CI builds it, CPU only, for
a program that calls `Llama.load`:

| Program | Size |
|---|---|
| `print("hello")` | 0.34 MB |
| names `Llama` | 6.47 MB (+6.13 MB) |
| names `LLM` | 7.72 MB (+7.38 MB) |
| names `Llama` and calls `LLM.local` | 13.62 MB |
| the same with `--no-tls` | 8.89 MB |

`LLM` is written over `Http`, so naming it pulls OpenSSL in as well; that is
what `--no-tls` takes out (see below), and a program that only runs a local
model may use it. The model file is not part of the binary: the program is
given its path.

The driver can also run a model on a GPU through Vulkan
(`-DCULEBRA_LLAMA_VULKAN`, on where the Vulkan headers, `glslc` and the SPIR-V
headers are found). The Vulkan loader is opened when the first model is loaded
rather than linked, so `ldd` does not list it, and a binary with the backend
starts, and runs models on the CPU, on a machine without a GPU driver. On
macOS the backend is Metal (`-DCULEBRA_LLAMA_METAL`, on by default), which the
system provides; it links the Metal frameworks, as the window does. What a
machine needs for the GPU is in
[`model.device()`](stdlib.md#modeldevice---object).

A program built by such a driver gets the backend too, since a model is slow
without a GPU: the program above that names `Llama` is 48.9 MB instead of
6.5 MB. `--llama-cpu` builds the CPU-only one. Measured in the Linux release
configuration (`-O3`, LTO):

| Driver | Size | Start-up (`print("hello")`) |
|---|---|---|
| without Llama | 111.9 MB | 5.6 ms |
| with Llama (CPU) | 122.0 MB | 5.9 ms |
| with Llama and the Vulkan backend | 177.9 MB | 6.2 ms |

A program that does not name `Llama` is the same size from all three.

### Building Http without TLS

OpenSSL is 82% of what `Http` adds to a binary, and a program that only
ever speaks `http://` pays all of it. `--no-tls` links the other half of
the Http axis — cpp-httplib built without TLS — and appends no OpenSSL
archive:

```sh
$ culebra build fetch.cul -o fetch            # 5.07 MB
$ culebra build fetch.cul -o fetch --no-tls   # 1.22 MB
```

Measured on macOS arm64 for a one-line `Http.get`. The 3.9 MB is
2.1 MB of code, 1.6 MB of tables and 0.2 MB of strings; the tables are
why compressing them instead would not work, since precomputed elliptic
curve points are incompressible (deflate takes that section to 87%).

The scan cannot decide this on its own. Which archive an axis needs is
read off the names a program mentions, and `Http.get(url)` does not say
whether `url` is `https://` — that is a run-time value, and a program
that builds one from a config file would compile fine and fail in the
field. So the choice is yours to make at build time, and a binary built
this way refuses a TLS URL rather than falling back to plaintext:

```
HttpError: this binary was built with --no-tls, so https URLs are
not supported: https://example.com/
  at 1:9
```

`wss://` refuses the same way. Everything else is unchanged: `http://`,
`ws://`, the server, and the transparent gzip decode all still work, and
zlib is still linked.

Apart from the trace of an error, which a binary lists only when built with
`--error-trace` (see [Error traces](#error-traces)), this is the one place
where an AOT binary is allowed to diverge from the other two lanes: the VM
and `--jit` always have TLS, since they run
inside a `culebra` that carries OpenSSL either way. The divergence is
confined to a flag you passed, it is loud rather than silent, and the
default is unchanged — build without `--no-tls` and all three lanes
agree as they always did.

### Symbol stripping

Nothing in the output reads its own symbol table — the runtime resolves
no symbol by name — so the build removes it in two steps. The link
discards the local symbols (`-Wl,-x`, understood by ld64, GNU ld and
lld alike: the embedded runtime archive carries thousands of
`GCC_except_table*`, template and string instantiations), then the
platform's `strip` tool removes the global symbol table the linker
leaves behind, the same step the release packaging applies to
`culebra` itself. Together they take a `print("hello")` binary from
0.41 MB to 0.34 MB on Linux x86-64; the dynamic symbols the loader needs survive
both. Pass `--keep-symbols` to skip both for debugging. Cross-compiled
outputs (`--target`) stop after the link step, since the host's
`strip` does not read a foreign object format; a `strip` missing from
`PATH` is likewise not an error.

### Error traces

By default a built binary reports an uncaught error by its message and
position, `Kind: message` and `  at LINE:COL` under it, and a caught one's
`e.trace` is `nil`. The line, column and message are the same either way.

`--error-trace` adds the calls that led to it, in the report and in
`e.trace`, as `culebra` and `culebra --jit` give them but for the line of
source, which a binary does not carry
([language.md §15](language.md#15-error-handling)):

```sh
culebra build app.cul -o app --error-trace
```

The calls are read from a table the binary then carries, which grows with
the program's compiled code: 8 KB for a `print("a")`, about 1 MB for the
`kauai` command (Linux x86-64). A program that reads `e.trace` and may be
built without the flag has to take `nil` for it (`e.trace ?? []`).

### Cross-compilation

`--target=<triple>` selects the LLVM target. Common triples:

- `x86_64-unknown-linux-gnu`
- `aarch64-unknown-linux-gnu`
- `x86_64-apple-macosx`

Cross-compile requires the user to provide:

1. A **sysroot** for the target (target's C++ headers, `libc`, CRT
   files). Pass via `--sysroot=<path>`.
2. A **runtime archive built for the target**. Pass via
   `--rt-lib=<path>`. The host's `libculebra_rt.a` won't work because
   its object files match the host triple.

To build the runtime for a target, point CMake at the target's
toolchain (the same source tree as the host build, but configured
against the target's sysroot and `cc`).

Current limitations: the runtime is not bundled for any cross target —
the user produces it via their own CMake / toolchain (see the example
below) — and `--target=<triple>` with `Tensor` is rejected, since BLAS
link flags are host-specific and would mis-link the target binary.
Drop `Tensor` references or wait for a future phase.

#### Example (Linux x86_64 from macOS host)

```sh
# 1. Build the runtime for the target (one-time per target).
#    Requires a Linux sysroot at $LINUX_SYSROOT and a cross `cc`.
cmake -B build-linux-x86_64 \
      -DCMAKE_C_COMPILER=clang \
      -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_C_FLAGS="--target=x86_64-unknown-linux-gnu --sysroot=$LINUX_SYSROOT" \
      -DCMAKE_CXX_FLAGS="--target=x86_64-unknown-linux-gnu --sysroot=$LINUX_SYSROOT" \
      -DCULEBRA_ENABLE_JIT=ON
# The base archive is Tensor-free already (weak stubs), and cross builds
# reject Tensor (see limitations above), so build the base archive.
cmake --build build-linux-x86_64 --target culebra_rt

# 2. Cross-compile the program.
culebra build my-program.cul \
  --target=x86_64-unknown-linux-gnu \
  --sysroot=$LINUX_SYSROOT \
  --rt-lib=$PWD/build-linux-x86_64/libculebra_rt.a \
  -o ./my-program-linux

# 3. Verify (on a Linux host or via emulation).
file ./my-program-linux
# ELF 64-bit LSB executable, x86-64, ...
```

## 2. Embedding Culebra in a C++ host

A host builds culebra into itself from a checkout: the headers, plus a
few C files compiled beside them (the correctly rounded functions `Math`
computes with, [below](#building-your-host-program)). Link LLVM if you
want the JIT, and you can drive the bytecode VM or the JIT from C++.

### Minimal example

```cpp
#include <culebra.h>

int main() {
  culebra::Runtime rt;
  culebra::RuntimeScope scope(rt);
  culebra::vm::Embed embed;   // stdlib installed, traits registered

  culebra::vm::Value val;
  std::vector<std::string> msgs;
  embed.run_source("<inline>", "1 + 2", val, msgs);
  // val.to_long() == 3
}
```

`<culebra.h>` is the whole include: the parser, the stdlib bindings, the
module loader, `CULEBRA_VERSION`, the session below, and — under
`CULEBRA_JIT_ENABLED` — the JIT entries. The session itself lives in
`<vm/embed.h>`, which a host can include on its own where that matters.

The two lines before `Embed` are optional. Left out, the first use of the
engine creates a **thread-local default Runtime** and everything below
works unchanged — which is why the README's example is three lines
shorter. Write them when you want something the default cannot give you:
more than one independent engine on one thread
([below](#running-multiple-scripts-on-one-thread)), or a stdlib the host
has cut down for this engine only
([below](#per-runtime-extension-hooks)). A host that wants neither can
forget `Runtime` exists until it starts a second thread
([Threading](#threading)).

`run_source` reports a failure as text, the same line the CLI prints.
A host with no console to print it to takes the other entry, where the
value is the return and a failure is the exception `call` already raises:

```cpp
auto n = embed.eval("1 + 2").as<int64_t>();   // 3
```

`eval` throws `culebra::CulebraError` — kind, message and position
intact — for a parse failure (kind `SyntaxError`) and for anything the
run raises. An uncaught script `throw` arrives as kind `RuntimeError`
carrying the `uncaught: ...` line every lane prints for one, because the
engine flattens the thrown object at its boundary.

`vm::Embed` is a session: each run sees the top-level bindings every
earlier run made, and the host reads them back afterwards
(`embed.global("x")`) or calls into them (`embed.call`, below). Use one
`Embed` per independent engine instance. `run_source` copies its source
(the parse's AST views into that copy, and the session owns it as long
as the programs that reference it); `run(ast, source, ...)` is the
lower-level entry when the host parsed the input itself — pass the
buffer the AST's tokens view into.

To run a whole program the way the CLI does — imports resolved, stdlib
preamble spliced — load it and hand the module list over:

```cpp
culebra::ModuleLoader loader;
auto modules = loader.load_program(path, entry_source, msgs);
culebra::splice_stdlib_preamble(modules);
culebra::vm::Value val;
embed.run(modules, val, msgs);
```

For the LLVM lane, call `culebra::install_jit_stdlib()` once at startup
and use `culebra::JIT::run(ast)`. `<culebra.h>` declares both; `JIT::run`
is the one behind `CULEBRA_JIT_ENABLED` (an `Embed` installs the stdlib
itself, with or without the JIT). Both splice the stdlib preamble for an
input that does not carry one, so a single AST reaches the stdlib modules
and built-in traits it names.

### Building your host program

There is no install step and no library to build: a host compiles against
a culebra checkout. The headers reach into the vendored libraries, so
those directories are on the include path too, the stdlib reaches
zlib and (on macOS) three system frameworks whether or not the script
does, and a few C files are compiled into the host. `culebra embed-flags`
prints that whole set, from the binary that will run the scripts:

```sh
cc -O2 -ffp-contract=off -w -c $(culebra embed-flags --sources)
c++ $(culebra embed-flags --cflags) host.cpp *.o \
    $(culebra embed-flags --libs) -o host
```

`--sources` names the culebra `.c` / `.cc` files the host compiles. It
always names the CORE-MATH files (`src/runtime/core_math/`, each one of
`vendor/core-math`'s, MIT, with what a platform lacks made up for): the correctly
rounded `log`, `exp` and trigonometry that `Math` and a `Float` `**`
compute with in every engine
([stdlib §1](stdlib.md#math-correctly-rounded)), so a host's results are
the CLI's to the bit. They are C, compiled with FMA contraction off
(`-ffp-contract=off`, as CORE-MATH asks: GCC's default contracts some
expressions and not others). A host that leaves them out stops at the
link, with `cr_sin` and the rest undefined; nothing falls back to the
platform's math library.

It takes a feature per flag — `--http`, `--tls`, `--sqlite`, `--codegen`,
`--jit` — and `--sources` adds the files that configuration asks for:

```sh
flags="--http --tls --sqlite"
cc -O2 -ffp-contract=off -w -c $(culebra embed-flags --sources $flags)
c++ $(culebra embed-flags --cflags $flags) $(pkg-config --cflags openssl) \
    host.cpp *.o \
    $(culebra embed-flags --libs $flags) $(pkg-config --libs openssl) -o host
```

What `--sources` names is compiled by its own language's driver — the
SQLite amalgamation is C, and a C++ compiler rejects it on its first
`new` used as a name.

OpenSSL and LLVM stay the host's own: their prefix is a choice culebra
does not make, so `--tls` and `--jit` set culebra's side and leave
`pkg-config` / `llvm-config` to name theirs. For the JIT that is
`-I "$(llvm-config --includedir)"` beside `--cflags`, not
`--cxxflags`, which would put its own `-std=c++17 -fno-exceptions` on
top of culebra's.

The flags point at a checkout — the tree the binary was built from, or
`$CULEBRA_HOME`. A downloaded binary has neither until you clone the
sources for its version, and says so rather than printing paths from the
machine it was built on.

The rest of this section writes the same set out on this page, for a
reader who wants to see it or a build system that would rather not shell
out — with the caveat that a written page has one platform's link line
and the command has the host's. The VM lane needs no LLVM at all:

```sh
cc -O2 -ffp-contract=off -w -c culebra/src/runtime/core_math/*.c
c++ -std=c++23 \
    -I culebra/include \
    -I culebra/vendor/cpp-peglib \
    -I culebra/vendor/cpp-unicodelib \
    -I culebra/vendor/cpp-tensorlib/include \
    -I culebra/vendor/stb \
    -I culebra/vendor/cpp-regexlib \
    -I culebra/vendor/cpp-fstlib \
    -I culebra/vendor/cpp-searchlib/include \
    -isystem culebra/vendor/cpp-searchlib/third_party \
    host.cpp *.o -lz -o host
```

Every entry is load-bearing: the build stops in `font_ttf.h` without
`vendor/stb`, in `regex.h` without `vendor/cpp-regexlib`, in `fst.h`
without `vendor/cpp-fstlib`, in `search.h` without
`vendor/cpp-searchlib/include`, and in `searchlib_segment.h` (the Japanese
segmenter behind `Search.segmenter`) without
`vendor/cpp-searchlib/third_party`, because the stdlib reaches all five
unconditionally. `-lz` is the zlib an AOT link needs
for the same reason ([§1](#host-requirements)) — `Compress` and the PNG
writer refer to it whether or not the script does. The `*.o` are the
CORE-MATH objects the first line compiles, which every host links.

On macOS the link also names the system frameworks the stdlib reaches
unconditionally: `CoreServices` for `FS.watch` (FSEvents), and
`Accelerate` and `Metal` for the `Tensor` backends:

```sh
c++ -std=c++23 ...the -I list above... \
    host.cpp *.o -lz -framework CoreServices -framework Accelerate \
    -framework Metal -o host
```

The LLVM lane — `JIT::run`, `JIT::build_object` — adds the define that
turns those headers on, plus LLVM:

```sh
c++ -std=c++23 -DCULEBRA_JIT_ENABLED \
    -I "$(llvm-config --includedir)" \
    ...the -I list above... \
    host.cpp *.o $(llvm-config --ldflags --libs --system-libs) -lz -o host
```

It has to be LLVM 20 or newer — the floor `CMakeLists.txt` enforces for
culebra's own build. On a machine carrying several, a bare `llvm-config`
is whichever one is first on `PATH`, which is not necessarily that one:
name the version's own binary (`llvm-config-20`, or the one under the
prefix you built culebra against) rather than trusting the plain name.

Without `-DCULEBRA_JIT_ENABLED`, `jit.h` and `jit/lowering.h` preprocess
to nothing: `culebra.h` still compiles, the VM still runs, and no part of
the host refers to LLVM. It is the same switch a no-JIT build of culebra
itself uses.

`Http` and `SQLite` stay out unless `CULEBRA_HTTP_ENABLED` /
`CULEBRA_SQLITE_ENABLED` are defined — the names CMake sets for a
`culebra` build. Undefined, those two names are simply absent from both
lanes. Every TU that includes the culebra headers has to see the same
defines.

`Http` is header-only (`vendor/cpp-httplib`). For https it takes
OpenSSL from the system; without `CPPHTTPLIB_OPENSSL_SUPPORT` it still
serves and fetches plain http, and an https URL raises `HttpError`:

```sh
c++ -std=c++23 ...the -I list above... \
    -DCULEBRA_HTTP_ENABLED \
    -DCPPHTTPLIB_OPENSSL_SUPPORT $(pkg-config --cflags openssl) \
    -I culebra/vendor/cpp-httplib \
    host.cpp *.o $(pkg-config --libs openssl) -lz -o host
# macOS also needs: -framework CoreFoundation -framework Security
```

`SQLite` compiles the vendored amalgamation into the host.
`src/runtime/culebra_sqlite3.c` is that amalgamation with the options
`culebra` itself is built with (foreign keys on by default, FTS5,
R-Tree, ...), so the host's SQLite behaves the same as the CLI's rather
than as whichever system library the link would otherwise find. Compile
it once as C:

```sh
cc -O2 -w -c culebra/src/runtime/culebra_sqlite3.c -o culebra_sqlite3.o
c++ -std=c++23 ...the -I list above... \
    -DCULEBRA_SQLITE_ENABLED -I culebra/vendor/sqlite \
    host.cpp *.o -lz -o host
```

`CodeGen` is registered by the driver, not by the headers, because its
wrap registrar is a static initializer (`src/runtime/culebra_rt_codegen.cc`
says why). A host that wants it adds the binding TU-side, compiles
cpp-vmlib's runtime contract with it, and puts `vendor/cpp-vmlib` on the
include path. Include the binding before `culebra.h`: on macOS the
CoreServices header `FS.watch` needs makes `nil` a macro, and cpp-vmlib
names a local that.

```cpp
#include <stdlib/codegen_binding.h>  // before culebra.h
#include <culebra.h>

namespace {
const bool codegen_registered = culebra::register_codegen_binding();
}
```

```sh
c++ -std=c++23 ...the -I list above... -I culebra/vendor/cpp-vmlib \
    host.cpp culebra/src/runtime/codegen_rt.cc *.o -lz -o host
```

What is left is what needs a window system or a build of its own:
`Scene`, `Webview` and `Desktop` are not there (a `NameError`, as in a
`culebra` built without them), and `Canvas` draws offscreen only —
`Canvas.window_available()` is absent. They come with `culebra wrap`
([§3](#3-wrapping-c-libraries-culebra-wrap)), which rebuilds the driver
around your code, not with the headers.

What the script sees as `Sys.argv` is a process-wide holder. Fill it
once at startup:

```cpp
culebra::sys_argv() = {"--verbose", "input.txt"};
```

### Threading

The runtime is single-threaded *per Runtime*. To use Culebra from
multiple host threads, give each thread its own work:

```cpp
std::thread([&]{
  culebra::Runtime rt;
  culebra::RuntimeScope scope(rt);
  culebra::vm::Embed embed;
  // ... independent of the main thread ...
}).detach();
```

Per-thread state (GC, exception carriers, PRNG, defer stack, shape
registry) lives in a thread-local default `Runtime` that's lazily
created on first use. Different threads see fully isolated state.

The PEG parser is also thread-local; concurrent `parse()` calls in
different threads are safe.

### Running multiple scripts on one thread

`culebra::Runtime` owns one VM context. Create explicit Runtimes when
you need more than one on the same thread (plugin isolation, sandboxed
DSLs, per-document state):

```cpp
culebra::Runtime rt_a, rt_b;

{
  culebra::RuntimeScope scope(rt_a);
  // ... compile / run inside rt_a's context ...
}
{
  culebra::RuntimeScope scope(rt_b);
  // ... separate state, separate GC, separate exception carriers ...
}
```

`RuntimeScope` is RAII: on destruction it restores the previous active
Runtime. Re-entering `rt_a` later picks up exactly where it left off.

Values created in one Runtime should not be passed to another. The GC
trackers, shape registries, and exception carriers belong to whichever
Runtime hosted the value's allocation.

### Per-Runtime extension hooks

`culebra::install_extension()` (and the convenience wrapper
`culebra::install_jit_stdlib()`) targets the currently-active Runtime.
That makes it possible to expose different host APIs to different
Runtimes:

```cpp
culebra::Runtime trusted, sandbox;

{
  culebra::RuntimeScope s(trusted);
  culebra::install_jit_stdlib();      // full stdlib (IO, Sys, Math, ...)
}
{
  culebra::RuntimeScope s(sandbox);
  install_jit_stdlib_restricted();    // your own subset
}

// Each Runtime resolves Math/IO/Sys against its own hook set.
```

With no `RuntimeScope` active, `install_jit_stdlib()` writes to a
process-wide default that every Runtime falls back to when its own
override is unset — that's the legacy single-VM and multi-thread
embedding path.

### Reading and writing script values

`vm::Value` is the handle the host holds a script value through. Reading
it comes in two strengths. The `to_*` family is lenient — a mismatched
value reads as `0` / `false` / `""`, so a host that has already checked
the shape pays nothing — while `as<T>()` raises the `TypeError` the
script's own accessors raise for that mismatch:

```cpp
auto port = cfg["port"].as<int64_t>();   // TypeError if it isn't a Long
auto n    = cfg["port"].to_long();       // 0 if it isn't a Long
cfg["port"].type_name();                 // "Long" — what type_of says
```

Objects and Arrays read as containers, with the script's own semantics:
a missing Object key is a `KeyError`, an index past the end an
`IndexError`, and a receiver that is neither a `TypeError`.

```cpp
Value cfg = embed.global("config");

cfg.size();                    // entry count (Array/Tuple: length)
cfg.has("port");               // the lookup question, class methods included
cfg["db"]["host"].as<std::string>();
cfg["hosts"][0].as<std::string>();
cfg["hosts"][-1];              // negative counts from the end
cfg.at(key);                   // any hashable key — a Long, a Tuple, ...

for (const auto& h : cfg["hosts"]) connect(h.as<std::string>());
for (const auto& [k, v] : cfg["limits"].items())
  set_limit(k.as<std::string>(), v.as<int64_t>());
```

An Object or an Array is a reference, so what `operator[]` hands back is
the script's own value, not a copy: writing through it writes into the
parent, however deep.

```cpp
cfg.set("port", 8080);               // cfg[k] = v
cfg["db"].set("host", "localhost");  // ... two levels down
cfg["db"]["opts"].set("tls", true);  // ... three
cfg["hosts"].push("b.example");      // Array append
cfg["hosts"].set(int64_t{0}, "a2.example");
```

The value argument converts from every type `Value`'s constructors take
(plus `std::vector`, `std::map<std::string, T>` and `std::optional`), so
a scalar needs no cast. Scalars, on the other hand, are values: a `Long`
read out of an Object is a copy, and writing to it changes nothing —
address the Object that holds it, as above.

The script's own rules hold for a host write. A property the script
declared without `mut` raises `ImmutableError`, and an index past the
end of an Array raises `IndexError` rather than growing it (`push` is
how an Array grows).

To build a value for the script rather than reach into one it made:

```cpp
auto opts = Value::object({{"port", 8080},
                           {"tags", Value::array({"x", "y"})}});
embed.call("connect", opts);
```

The entries a builder makes are mutable — `{mut k: v}`, not `{k: v}` —
since what the host builds is the host's own data.

A `Value` keeps what it holds alive for as long as the host holds it,
wherever that is: a local, a member of one of the host's own objects, an
element of a `std::vector`. Hold it, and let it go, under the Runtime it
came from.

### Calling script functions from C++

After a run, any top-level `fn` or `let f = fn ...` lands in the
session. Call it from C++ via `Embed::call`:

```cpp
// Script: fn update(x, y) { x + y * 2 }
std::vector<culebra::vm::Value> args;
args.emplace_back(int64_t{1});
args.emplace_back(int64_t{2});
auto v = embed.call("update", std::move(args));
// v.to_long() == 5
```

`call` binds positional args to positional params. `vm::Value` args are
consumed by the call (pass a fresh vector); the result comes back
owned by the returned handle.

Arguments the host spells inline need no vector, and convert the way a
`set` value does:

```cpp
auto v = embed.call("update", 1, 2);          // v.as<int64_t>() == 5
embed.call("connect", "api", opts);           // Value args pass through
```

### Handling script errors

Failures inside script code surface as `culebra::CulebraError`
(declared in `<base/shared.h>`), a `std::runtime_error` subclass carrying
the structured fields exposed to script `try`/`catch`:

```cpp
class CulebraError : public std::runtime_error {
public:
  std::string kind;   // e.g. "TypeError", "ArityError", user-thrown kind
  long line = 0, col = 0;
};
```

Catch it around `Embed::call`, `culebra::JIT::run`, or any path that
drives user code (`Embed::run*` reports through `msgs` instead, the
same text the CLI prints):

```cpp
try {
  std::vector<culebra::vm::Value> args;
  args.emplace_back(int64_t{1});
  args.emplace_back(std::string_view("oops"));
  embed.call("update", std::move(args));
} catch (const culebra::CulebraError& e) {
  std::println(stderr, "{}: {} at {}:{}",
               e.kind, e.what(), e.line, e.col);
} catch (const std::exception& e) {
  // Anything not raised by culebra itself (host bug, std failure)
  std::println(stderr, "host: {}", e.what());
}
```

Inside script code the same value appears as the `e` bound by
`catch e { ... }` with properties `e.kind` / `e.message` / `e.line` /
`e.col` — see [§15 of the language spec](language.md) for the user-side
shape and the standard kinds (`TypeError`, `ArityError`, `IOError`,
`ValueError`, `NameError`, `IndexError`, `KeyError`, `AssertionError`,
`InternalError`).

A script `throw expr` reaching `Embed::call` is converted for the host:
the thrown object's `kind`/`message` become the `CulebraError`'s fields
(anything else arrives as an uncaught `throw` prints it), so the
"catch CulebraError" contract covers user throws too. The same holds for a
`Value` read or write that runs a class's `__index__` or `__setindex__`.
`items()` and `display()` run none of the script's code.

### Interrupts are not errors

A Ctrl+C, or an isolate's cancel, is not a failure of the script — it is a
request to stop — so it is **not** a `CulebraError`:

```cpp
class Interrupted {          // derives from nothing, not even std::exception
public:
  const char* what() const noexcept;   // "interrupted" / "isolate cancelled"
};
```

Neither handler above can catch one. That is deliberate: a handler written
to report script errors would otherwise turn a press into a diagnostic and
carry on running, and the flag is one-shot, so nothing would stop. Only the
component that hosts the loop answers for an interrupt, by naming the type:

```cpp
try {
  embed.call("update", std::move(args));
} catch (const culebra::Interrupted&) {
  // stop this run — do not report it as a failure
  return;
} catch (const culebra::CulebraError& e) {
  ...
}
```

An embedder that never wants Ctrl+C to stop anything simply installs no
handler for it (`culebra::install_sigint_handler()` is opt-in, CLI-only).
Script code is unaffected: `catch e` still binds an error object with
`e.kind == "Interrupted"` and may resume, and the press is consumed when
that throw happens, so a caught interrupt does not fire twice.

The process's locale is the host's too. A script's paths are UTF-8, and on
Windows the C runtime reads a path in the ANSI code page unless the locale
says UTF-8, so a name outside ASCII (`é.txt`) is created and looked up under
another name. The CLI and an AOT binary call
`culebra::install_utf8_locale()` at startup (Windows 10 1803 and later; a
no-op elsewhere); a host that runs scripts touching such paths calls it too.

So is the way the process ends. A script's `Sys.exit` ends the host: it
puts away what the scripts left open (the terminal's raw mode, a window, an
audio device), flushes the standard streams and calls `std::_Exit`, so the
host's own `atexit` handlers and static destructors do not run, and another
thread still running a script is not torn down under. A host that ends the
process itself calls `culebra::run_exit_hooks()` first, as the CLI does at
the end of `main`.

### Defining host functions

`Embed::define` registers a C++ callable as a script-visible function.
Argument types and return type are deduced from the callable's
signature.

```cpp
embed.define("log", [](std::string msg) {
  std::cout << msg << "\n";
}, {"msg"});

embed.define("host_add",
             [](int64_t a, int64_t b) { return a + b; }, {"a", "b"});
```

**The parameter names are optional, and they only name the argument in
the error.** Binding is positional either way. C++23 cannot see what a
lambda called its parameters — neither `std::source_location` nor
`__PRETTY_FUNCTION__` carries them, because a parameter's name is not
part of the function's type — so a name the host does not write is one
nothing can recover, and the message falls back to the position:

```
host_add() argument 'a': expected a Long     // defined with {"a", "b"}
host_add() argument '_arg0': expected a Long // defined without them
```

Pass the ones a caller would recognize; leave them off where the
position says everything (`host_neg(x)`). Naming some and not others
works too — `{"", "b"}` names only the second. (Where names are *not*
optional is `culebra wrap` ([§3](#3-wrapping-c-libraries-culebra-wrap)):
a wrapped method binds keyword arguments by them, so there they carry
meaning rather than diagnostics.)

Supported argument and return types: `int64_t`, `long`, `long long`,
`int`,
`double`, `float`, `bool`, `std::string`, `std::string_view`, and
`culebra::vm::Value` (passthrough) — plus `std::vector<T>` (an Array),
`std::map<std::string, T>` (an Object) and `std::optional<T>` (`nil`
when empty) over any of them, nested:

```cpp
embed.define("total", [](std::vector<int64_t> xs) -> int64_t {
  return std::accumulate(xs.begin(), xs.end(), int64_t{0});
}, {"xs"});

embed.define("resolve", [](std::string host) -> std::optional<std::string> {
  return lookup(host);          // an empty optional reaches the script as nil
}, {"host"});
```

A lambda's captures are how a host function reaches host state. The
registry holds the callable for the life of the process, so what a
capture refers to has to outlive every script that can call the
function — capture by value, or by reference to something the host owns
for at least that long.

A container argument converts element by element, so a bad element
raises the `TypeError` that element would have raised on its own. The
same conversions read back out of a `Value`
(`v.as<std::vector<std::string>>()`). A mistyped argument raises a
catchable `TypeError` at the call site rather than inside the
callable; a wrong argument count raises `ArityError`. Binding is
positional (host functions take no keyword arguments); for a richer
surface — methods, handles, keyword binding — declare a class through
`culebra wrap` (§3), which serves every lane including AOT.

### Bundling the AOT pathway from your own embedder

For most embedders `libculebra_rt.a` is irrelevant — including the
headers (and compiling the C files above) is the supported path, and running scripts in-process needs
no archive at all. It matters in exactly one case: your embedder wants
to *emit standalone binaries*, driving `culebra::JIT::build_object`
the way `culebra build` does ([§1](#1-standalone-binary-build-culebra-build)).
The archive supplies `culebra_aot_bootstrap` and the runtime helpers
the emitted object calls into; its layout is
[§4](#4-shared-runtime-archive-layout).

**Where to get it.** A CMake build configured with
`-DCULEBRA_ENABLE_JIT=ON` writes `libculebra_rt.a` (and the feature
archives) into the build directory. The distributed `culebra` driver
carries the same archives embedded, and materializes them on the first
`culebra build` into `$HOME/.cache/culebra/<fingerprint>/` — a path you
can point your own link step at.

**Emitting the object.** Load the program through `ModuleLoader` and
hand the modules to `build_object`. It splices the stdlib preamble itself
when the list does not carry one, as `JIT::run` does, so the stdlib
modules and built-in traits the program names come with it.

```cpp
#include <culebra.h>
#include <frontend/module_loader.h>
#include <stdlib/bindings.h>

int main() {
  std::string src = "1 + 2";                  // read it off disk in a real host
  std::vector<std::string> msgs;
  culebra::ModuleLoader loader;
  auto modules = loader.load_program("prog.cul", src, msgs);

  culebra::install_jit_stdlib();
  return culebra::JIT::build_object(modules, "prog.o", /*opt_level=*/2);
}
```

**Linking it.** The emitted object needs the archive, dead-stripping,
and the C++ runtime — nothing else for a program that uses no heavy
feature:

```bash
# macOS
cc prog.o libculebra_rt.a -Wl,-dead_strip -Wl,-x -lc++ -o prog

# Linux (the object is non-PIC, so -no-pie is required on PIE-by-default distros)
cc prog.o libculebra_rt.a -Wl,--gc-sections -Wl,-x -no-pie -lstdc++ -lm -o prog

# Either: drop the remaining symbol table (what `culebra build` does by default)
strip prog
```

A program that references a feature namespace (`Tensor`, `Http`,
`Compress`, `SQLite`, `Regex`, `Canvas`, …; the [§4](#4-shared-runtime-archive-layout)
table) additionally needs that feature's archive **force-loaded** —
`-Wl,-force_load,<archive>` on Mach-O, `-Wl,--whole-archive <archive>
-Wl,--no-whole-archive` on ELF — plus the feature's own external
libraries. A plain append does *not* work: the base archive's weak stub
already satisfies the symbol, so the member would never be pulled in
([§4](#4-shared-runtime-archive-layout) covers the gating).

An uncaught error's report lists the calls that led to it (the `  at`
lines, and `e.trace`) only if the binary carries the table they are read
from: pass `build_object` a sixth argument, a path for it to write that
table's object to (`build_object(modules, "prog.o", 2, false, "",
"prog.trace.o")`), and link the object beside `prog.o`. `culebra build
--error-trace` does both. A binary built without it reports each error by
its message and position alone, and its `e.trace` is `nil`.

Rather than transcribing these rules, run the driver once with
`CULEBRA_VERBOSE=1 culebra build prog.cul -o prog` — it prints the exact
`link:` command line it used, feature archives and all, which is the
same shape your embedder needs. (`--rt-lib=<path>` is the CLI's own
override for pointing at a non-default archive, e.g. a cross-built one.)

The macro `CULEBRA_RT_DEFINE_RUNTIME` switches every
`CULEBRA_RT_INLINE`-tagged helper from `inline` to `extern "C"` so the
archive's TU is the single owner of those symbols. An embedder that
includes the headers **must not** define it; the AOT archive's source
(`src/runtime/culebra_rt.cc`) is the only TU that should.

### Smoke tests

The repository includes small samples that exercise the contract:

* [`tests/embedding/mt_smoke.cc`](../tests/embedding/mt_smoke.cc) —
  four host threads each run an Embed session with try/catch, plus
  four more on the JIT path. 240 concurrent runs.
* [`tests/embedding/mi_smoke.cc`](../tests/embedding/mi_smoke.cc) —
  two Runtimes (each with its own Embed) on a single thread,
  alternating between them, with independent PRNG state and
  independent JIT hook sets.
* [`tests/embedding/define_smoke.cc`](../tests/embedding/define_smoke.cc)
  — `Embed::define` round-trips through scripts and via `Embed::call`,
  including the deduced-type rejection.

## 3. Wrapping C++ libraries (`culebra wrap`)

`culebra wrap` builds an **extended culebra binary** with your own C++
classes available as builtins — no fork of the runtime, no plugin
ABI. You write a short declaration TU; the C++ compiler instantiates
the glue (pybind11-style), and the result works identically under
`--vm`, `--jit`, and AOT binaries produced by the extended
`culebra build`.

### Declare

Given a header-only class of yours:

```cpp
// vec2.hpp — plain C++, knows nothing about culebra
namespace demo {
class Vec2 {
 public:
  Vec2(double x, double y);
  double len() const;
  void scale(double k);
  std::string show() const;
  Vec2 unit() const;          // by value
  static long dims();
};
}
```

write one declaration TU:

```cpp
// vec2_binding.cpp
#include <interop/wrap.h>
#include "vec2.hpp"

namespace {
const bool registered = [] {
  culebra::wrap<demo::Vec2>("Geo", "Vec2")
      .ctor<double, double>({"x", "y"})
      .method<&demo::Vec2::len>("len")
      .method<&demo::Vec2::scale>("scale", {"k"})
      .method<&demo::Vec2::show>("show")
      .method<&demo::Vec2::unit>("unit")
      .static_method<&demo::Vec2::dims>("dims");
  return true;
}();
}
```

The member function is a *template* argument (`method<&T::m>`), so each
method gets its own compiled thunk. Parameter names are optional; they
drive error messages and keyword binding at runtime.

You declare construction (`ctor`) but never destruction: there is no
`.dtor` builder. The wrapped type's `~T()` is invoked automatically by
the deterministic-drop machinery the handle inherits (see below), so
the C++ destructor is the only thing you write.

### Build

```sh
culebra wrap vec2_binding.cpp -o ext-culebra
# linking against a prebuilt library:
culebra wrap mylib_binding.cpp --link "-L/opt/mylib/lib -lmylib" -o ext-culebra
```

`culebra wrap` rebuilds the culebra source tree with your TUs compiled
in (the checkout it was built from, or `$CULEBRA_HOME`), caching under
`~/.cache/culebra-wrap/`. With ccache configured the rebuild is
effectively compile-your-declaration + relink. `--lto` produces an
optimized binary (slower build). `--build-dir <dir>` builds in `<dir>`
instead; ccache keys on paths relative to `CCACHE_BASEDIR`, so a
directory beside an existing build of the same checkout (with the same
`--lto` setting) reuses that build's objects.

### Use — on every backend

```culebra
# doctest: skip
let v = Geo.Vec2(3.0, 4.0)  # `Geo.Vec2.new(3.0, 4.0)` is the same call
inspect(v.len())  # => 5
v.scale(2.0)
let u = v.unit()  # by-value return -> a NEW owned instance
v.drop()          # ~Vec2 runs NOW (deterministic)
v.len()           # !! ClosedError
```

Declaring a `ctor` makes the bound name callable, so your type constructs
the way a `class` does and `type_of(Geo.Vec2)` reports `'Class'`. A type
you bind without a `ctor` — a handle reachable only from a factory — is
not callable and stays an ordinary `Object`.

Wrapped instances are resources with the full lifetime model: scope-exit
deterministic drop (cycles included), an idempotent explicit `drop()`,
and `ClosedError` on use-after-drop. An instance a call is using (a
method running on it, or a native holding it as an argument) is not
dropped under that call: a `drop()` from program code the call runs is
refused, reported as a drop's error is
([§17 of the language spec](language.md)), and the instance stays usable.
`ext-culebra build script.cul` produces standalone AOT binaries that carry
the binding.

A wrapped instance answers to its class the way any other instance does:
`type_of(v)` is the declared name (`'Vec2'`), a `v: Vec2` parameter
accepts it (an object cannot claim the name by spelling a field — it
comes from the class that built the value), and its methods come from
the class, so what a trait asks of it is the method set the declaration
provides.

Its state is in C++, not in fields: it has none. `keys()` is empty,
`size()` is 0, setting or removing a field, spread and `JSON.stringify` raise
`TypeError`, and the display is the class name and an empty body.
Declare a method as `__str__` to say more than that. An instance of
another class of the same name is not one: a method given it raises
`TypeError`. The instance cannot cross
an isolate (`SendError`): it reaches an object the sending thread owns.

A wrapped C++ body that throws — ctor, method or static — does not escape
the process: a `std::exception` surfaces as a catchable `RuntimeError`
carrying its `what()`, reported at the call like any other error, and a
`culebra::CulebraError` the body throws passes through with its own kind
and message.

The binding and the wrapped library (`--link`) are pulled into an AOT
binary only when the script names a wrapped namespace — a program built by
`ext-culebra` that uses none of the wrapped classes links none of the
wrapped library, same as a stock `culebra build`. The check is a
conservative identifier match (`Geo` etc.), so it can over-link but never
under-link. This is the same usage-gating described in [§4](#4-shared-runtime-archive-layout)
for `Tensor` / `Http`, applied to the `libculebra_rt_wrap.a` archive.

### Marshalling

| C++ | Culebra |
|---|---|
| `long` / `int` | `Long` |
| `double` / `float` | `Float` |
| `bool` | `Bool` |
| `std::string` / `std::string_view` / `const char*` | `String` |
| `T` by value, `std::unique_ptr<T>` | owned instance of wrapped `T` |
| `std::shared_ptr<T>` | instance holding one share |
| `U&` / `const U&` / `U*` / `const U*` (wrapped `U`, method parameter only) | a handle of `U` — see below |

A method returning `T&` / `const T&` of a wrapped class is a
**compile-time error** under `.method` — references are not an
ownership shape. Declare it `.borrowed_method` instead:

```cpp
.borrowed_method<&Box::inner>("inner")     // Counter& inner()
```

The result is a **borrowing handle**: it does not own (dropping it is a
no-op), it keeps its parent alive while it exists, and every access is
validated — the parent explicitly dropped, or mutated by a non-const
method since the borrow was taken (each wrapped instance carries a
generation counter, bumped automatically by non-const dispatch), raises
`ClosedError` instead of touching freed or reallocated memory:

```culebra
let b = __Foreign.Box.new(3)
let c = b.inner()
b.reset(9)  # non-const -> generation bump
c.value()   # !! ClosedError
```

A non-const method that provably never invalidates borrows can opt out:
`.method<&T::touch>("touch", {}, culebra::wrap_policy::preserves_borrows)`.
Misdeclaring const-ness or this flag is an author-contract violation
(the sol2/pybind11 deal) — the failure mode is a spurious or missed
stale error, never memory-unsafety on the culebra side.

A method parameter can itself name a wrapped class — **an argument
borrows the caller's handle for the call; only a return moves ownership**
(the mirror image of the by-value/`unique_ptr`/`shared_ptr` row above).
`U&`/`const U&` require a live handle of `U`; `U*`/`const U*` additionally
accept `nil`. A non-const `U&`/`U*` bumps that argument's own generation,
exactly as a non-const receiver bumps its own — value, `U&&` and smart-pointer
parameters of a wrapped class have no ownership shape to give up, so they
are not supported (a `.method` declaring one fails to compile):

```cpp
void merge(const Counter& o) { value_ += o.value_; }  // borrows, doesn't bump
void steal(Counter& o) { value_ += o.value_; o.value_ = 0; }  // bumps o
void add_maybe(Counter* o) { if (o) value_ += o->value_; }  // nil accepted
```
```culebra
let c = __Foreign.Counter.new(1)
let o = __Foreign.Counter.new(2)
c.merge(o)      # o unaffected
c.add_maybe(nil)
```

A trailing parameter can default, so a call may omit it: spell that entry
as `{"name", value}` instead of a bare name (a bool, integer, float/double,
string, or `nullptr` for a `U*`/`const U*` parameter — there is no
expression evaluator here, so the default is always a C++-side literal):

```cpp
.method<&Counter::bump_by>("bump_by", {{"n", 1L}})
.method<&Counter::scale>("scale", {"k", {"off", 0L}})
```
```culebra
let c = __Foreign.Counter.new(1)
c.bump_by()          # n defaults to 1
c.bump_by(n: 5)
c.scale(2)           # off defaults to 0
c.scale(2, off: 1)
```

Optional parameters must be a trailing run, and both extensions apply to
`.method`/`.borrowed_method` only — a `.ctor`/`.static_method` parameter is
always required and cannot yet name a wrapped class.

Containers (`std::vector`/`std::map`) and callbacks are not marshalled
automatically. A method that needs one — a `Function` to call back into, or
an arbitrary `Object` to read — declares itself with
`.raw_method<&thunk>(name, params)` and writes the thunk by hand. The
declarative half still applies, so the method keeps its parameter names,
keyword arguments and defaults; what the thunk does in exchange is what the
deduced ones get for free:

- Borrow self and the arguments. The method runs behind an entry that holds
  them and releases them when the thunk returns or throws, so the thunk
  never releases them. A value it keeps past the call, it retains.
- Type-check each argument before using it. `jit_check_args` runs only on
  the deduced path, and `jit_handle_self` reinterprets whatever it is handed,
  so an unchecked scalar in a handle's slot is a wild pointer rather than a
  `TypeError`.
- Resolve the receiver with `wrap_detail::jit_handle_self<T>`, read the
  arguments (a `TAG_UNFILLED` slot is one the caller omitted), and write the
  result through `surface_native_error_at_call_site` into `__ret`, so a C++
  exception from the body becomes a catchable error at the call site instead
  of escaping the process.

`CodeGen.Program.run`'s `natives:` table is the in-tree example.

`tests/wrap_test.sh` runs the end-to-end pipeline check for this
workflow.

### Plugging a splitter into Search

`Search` takes its text splitter from the analyzer ([stdlib.md
§39](stdlib.md#39-search)), and that splitter can be a class of yours: derive
from `culebra::search::ISplitter` — `<interop/search_splitter.h>`, a header
that includes nothing else of culebra's — and declare the class with
`wrap<T>` as above. Nothing else is declared. Deriving from the contract is
what makes the handle one the analyzer's `splitter` slot accepts, and the
index then calls `split` natively, with no call back into the program per
document.

```cpp
// stemmer_binding.cpp
#include <interop/search_splitter.h>
#include <interop/wrap.h>

class Stemmer : public culebra::search::ISplitter {
 public:
  // Cuts `text` from `offset` to its end: emit(term, position, length) once
  // per term, starts never decreasing, then return how many bytes were taken.
  size_t split(std::string_view text, size_t offset,
               const culebra::search::SplitEmit& emit) const override {
    // ... your analyzer's loop ...
    return text.size() - offset;
  }
};

namespace {
const bool registered = [] {
  culebra::wrap<Stemmer>("Text", "Stemmer").ctor();
  return true;
}();
}
```

```culebra
# doctest: skip
let idx = Search.Index.new(analyzer: { splitter: Text.Stemmer.new() })
```

The contract is the header's comment. The same splitter runs when a document
is added and when a query is parsed, so it has to be deterministic and safe
to call from several threads. Ranges are UTF-8 byte offsets into `text`; an
analyzer that speaks UTF-16 converts on the way out. The term need not be the
bytes its range points at — a morphological analyzer indexes a base form
while the range keeps the surface, so a search for the base form highlights
the text as written — but range starts must never decrease. A term starting
where the previous one started is an alternative at the same term position
(a compound beside its parts; Lucene's `positionIncrement == 0`), and a term
starting later takes the next position even when the ranges overlap. The
engine does not take the rest on trust: a term that starts before the one
before it, or is not cut on grapheme cluster boundaries, is dropped rather
than indexed, on both sides alike. The instance stays yours: dropping the handle
makes the next `add` or `search` of an index built with it raise
`ClosedError`.

## 4. Shared runtime archive layout

All three workflows above ship a static **runtime archive** so that
generated or embedding binaries don't need the LLVM dependency. CMake
emits it as a base archive plus one small archive per heavy feature
(N+1, not a 2^N matrix), when configured with `-DCULEBRA_ENABLE_JIT=ON`:

| Archive | Contents |
|---|---|
| `libculebra_rt.a` | base — everything, but with **weak stubs** for each feature's choke (so nothing it can call reaches BLAS, OpenSSL, zlib, sqlite3 or the regex engine); the subprocess layer, the image decoders (stb_image / stb_truetype), and the cpp-peglib parser generator (`PEG`) link nothing external, so they compile straight into this archive and rely on the namespace-group dead-stripping below rather than a choke of their own |
| `libculebra_rt_tensor.a` | strong tensor chokes: the backend one (pulls BLAS / Accelerate), the elementwise kernels the generic arithmetic path would otherwise reach, and `backward`, whose VJP asks tl for an eager device kernel (see [§1](#tensor-free-and-http-free-binaries)) |
| `libculebra_rt_http.a` | strong http choke (pulls OpenSSL + zlib) |
| `libculebra_rt_http_notls.a` | the same choke with cpp-httplib's TLS off, force-loaded in its place under `--no-tls` (see [§1](#building-http-without-tls)). The one axis with two archives; a link takes exactly one, and the base carries neither |
| `libculebra_rt_compress.a` | strong compress choke (pulls zlib; `to_png` rides it too) |
| `libculebra_rt_sqlite.a` | strong sqlite choke plus the sqlite3 amalgamation |
| `libculebra_rt_regex.a` | strong regex choke (the cpp-regexlib engine, ~320 KB) |
| `libculebra_rt_search.a` | strong search choke (the cpp-searchlib engine: inverted index, succinct structures, query grammar), with a weak stub of its own for the model loader below |
| `libculebra_rt_search_segmenter.a` | strong segmenter choke (cpp-segmentlib, the model backends behind `Search.segmenter`, ~140 KB); force-loaded when the program names `segmenter`, so a program that searches without a model carries none of it |
| `libculebra_rt_foreign.a` | the `__Foreign` wrap fixture the foreign-object tests are written against (a static `wrap<T>` registrar, so it needs its own archive) |
| `libculebra_rt_canvas.a` | the raylib window backend (window builds only; the base carries headless stubs) |
| `libculebra_rt_audio.a` | the Audio backend: raylib's audio module built on its own, so no window code and no SDL (the base carries silent stubs) |
| `libculebra_rt_scene.a` | Scene's wrap registrar (pulls raylib; not in the base at all) |
| `libculebra_rt_webview.a` | Webview's wrap registrar (the OS WebView framework; not in the base at all) |
| `libculebra_rt_wrap.a` | `culebra wrap` bindings |

`culebra build` (and extended `ext-culebra build` binaries) always
link the base archive, then **force-load** a feature archive only when
the source AST references its namespace (`Tensor` / `Http` /
`Compress` / `SQLite` / `Regex` / `Canvas` / `Audio` / `Scene` / `Webview`, or a
wrapped namespace), appending that feature's external
libraries (BLAS / OpenSSL / zlib / …) on the same condition. The strong
choke overrides the base's weak stub, so a program that uses none of
these features links none of them.

The stdlib's own dispatch tables are linked the same way, one
namespace at a time. Each namespace's rows — the adapters `Math.abs`
or `Isolate.spawn` resolve to at runtime — and their canonical
signatures form a *group* the base archive defines but never refers
to; the program object carries the list of groups (every stdlib
namespace, with a null entry for each one the source never names),
and only a named group's rows survive dead-stripping, along with
whatever only they reached. The scan is textual over the program and
its spliced preamble, so `let m = Math; m.abs(x)` counts as naming
`Math`, and a lazy module's `_Canvas` counts once `Canvas` pulled the
module in. The isolate transfer code (value serialization, channel
endpoints, `Shared` views) rides the same mechanism: the generic
property and index paths reach a `Shared` view's reader through a hook
the view's constructor installs, never by symbol, so only the
`Shared` / `Isolate` / `Parallel` / `Net` adapters refer to that code
and it goes with their groups. The runtime's own messages are built by
a small formatter of culebra's (`include/base/format.h`) rather than
`std::format`, whose implementation links as one block — a single
argument visitor names the integer, float and string formatters
together, so one reachable call would add 15% to a hello. A program
that writes an interpolation format spec (`"{x:.2f}"`) still links it,
because that spec *is* `std::format`'s mini-language. Together with the
feature axes this is what keeps a `print("hello")` binary near
0.34 MB on Linux x86-64. A namespace the scan missed does not silently read as `nil`:
reaching it raises an `InternalError` naming the namespace.

These archives are **embedded directly into the `culebra` driver**
via cpp-embedlib — the driver is a single self-contained binary, no
sibling `.a` files need to be installed. They are stored deflated,
which is 11.9 MB of the driver rather than 37.4 MB. On first invocation of
`culebra build`, the required archives are inflated to
`$HOME/.cache/culebra/<fingerprint>/lib*.a`; subsequent invocations
reuse the cache. The fingerprint is a content-hash of the embedded
archives, so a freshly-built `culebra` automatically isolates its cache
from older copies.

The third-party statics a feature links **whole** ride along in the
same store, under their own names: OpenSSL's `libssl.a` /
`libcrypto.a` for `Http`, the vendored `libSDL3.a` / `libraylib.a` for
`Canvas`'s window backend and `Scene`. They are not part of a runtime
archive — an `-l` on the link line would pull only what is referenced,
which is the point — but they cannot be named by path either: the
directory each sat in belongs to the machine that built the driver (a
distro dir, a Homebrew prefix, an MSYS2 tree, a CI runner's dependency
cache), and the link runs on the user's. So each feature's link
fragment names them (`@libssl.a@`), and `culebra build` resolves the
name against the same cache before it hands the command to `cc`. What
stays as a plain `-l` is what every machine has: `-lz`, `-lstdc++`,
`-lpthread`, the OS frameworks. CMake refuses at configure time to bake
a path into a fragment, and `tools/checks/check_aot_link_portability.sh`
reads a real link line back to prove none is there — every other AOT
test runs inside a build tree, where a baked path would happen to
exist.

`culebra build --target=<triple>` is currently host-archive only — the
embedded/cached archive is built for the host. For cross-targets,
supply a matching archive via `--rt-lib=<path>` (per-target auto-build
is on the roadmap; see [§1](#1-standalone-binary-build-culebra-build)
for the manual cross-build steps).
