The Bytecode VM: Architecture
=============================

This document describes how Culebra's execution engine is built. It is
not a specification: the observable language contract is normative in
[`language.md`](../language.md), and where the two disagree,
`language.md` wins. The memory-management half of the runtime — reference
counting, the ownership discipline of the LLVM lowering, and the tracing
backstop — has its own document, [`memory.md`](memory.md). Which layer
each file below belongs to, and what its name is allowed to mean, is
[`layout.md`](layout.md).

The Japanese mirror of this file is [`vm.ja.md`](vm.ja.md).

Contents
--------

1. [Overview](#1-overview)
2. [The pipeline of a run](#2-the-pipeline-of-a-run)
3. [The runtime layer](#3-the-runtime-layer)
4. [The shared front end](#4-the-shared-front-end)
5. [The bytecode](#5-the-bytecode)
6. [The executor](#6-the-executor)
7. [The LLVM lowering](#7-the-llvm-lowering)
8. [Sessions and hosts](#8-sessions-and-hosts)
9. [Build configurations](#9-build-configurations)
10. [Verification](#10-verification)
11. [Design decisions](#11-design-decisions)

---

## 1. Overview

One front end, two consumers. The parser produces an AST; a bytecode
compiler turns it into a register-based, slot-resolved bytecode; and the
same bytecode is consumed either by an interpreter loop (the *executor*,
the default engine) or by an LLVM lowering (`--jit`, and `culebra build`
for ahead-of-time binaries).

```text
  .cul source
      │  parse (peglib grammar)
      ▼
     AST
      │  AST→AST transform (algebraic effects)
      ▼
  FnAnalysis      locals / slots, captures, EH + defer regions       fn_analysis.h
      ▼
  vm::Compiler    →  VmProgram (chunks of bytecode)                   vm.h
      │
      ├──► vm::Exec        interpreter loop (default, `--vm`)          vm.h
      │
      └──► vm::Lowering    LLVM IR → ORC JIT (`--jit`)                 jit/lowering.h
                           LLVM IR → object file (`culebra build`)
```

Both consumers run on one runtime layer (`rt.h`): the value model, the
`extern "C"` helpers that implement operators, containers, dispatch and
the standard library, the slab allocator, and the collector. The
executor calls those helpers directly; the lowering emits calls to them.
Because the two lanes execute the same instruction sequence over the
same helpers, the project's central requirement — identical behaviour,
identical error kind/message/position, and identical check *order* on
every lane — is a structural property of the pipeline rather than a
discipline maintained by hand.

Where things live:

| Component | Header | Notes |
|---|---|---|
| Runtime value model and helpers | `rt.h` and the `rt_*.inc.h` fragments it includes | LLVM-free; the whole stdlib sits on it (`stdlib/bindings.h`) |
| Front-end analysis | `fn_analysis.h` | `FuncInfo` / `FnAnalysis`, shared by both consumers |
| Bytecode format, compiler, executor | `vm.h` | `Op`, `Chunk`, `VmProgram`, `vm::Compiler`, `vm::Exec` |
| LLVM lowering, `--jit`, AOT | `jit/lowering.h` | the only VM header that needs LLVM |
| LLVM codegen context | `jit.h` | `struct JIT`: emitters, ownership handles, ORC/`exec`, object cache |
| Sessions (REPL, `culebra test`, embedding) | `vm/session.h`, `cli/repl.h`, `cli/test_engine.h`, `vm/embed.h` | top-level bindings that outlive a program |
| Debugger | `cli/debug_engine.h`, `vm/debug.h`, `cli/dap.h` | the DAP protocol over a six-question engine interface |
| Canonical stdlib signatures | `canon_sigs.h`, `canon_sigs_table.h` | parameter names/types/defaults every lane binds against |
| Collector, slab | `rt/gc.h`, `rt/slab.h` | see [`memory.md`](memory.md) |

Names carry the boundary. `jit` means LLVM is involved — `jit.h` and
nothing else in that layer — while the runtime both engines share is
`rt.h` and the `rt_*.inc.h` fragments it includes. The `.inc.h` says
those fragments are not standalone headers: they are rt.h's body, split
for size when this layer was carved out of the first ~10k lines of
`jit.h`, and one `extern "C"` block runs across four of them, so rt.h
includes them in a fixed order and nothing else includes them at all.

## 2. The pipeline of a run

`culebra prog.cul` (`src/main.cc`):

1. **Load.** `ModuleLoader::load_program` parses the entry file and every
   module it imports, returning a `LoadedModule` list in topological order
   (dependencies first, entry last). Each module is parsed, its scope
   checks are read off it as written (§10.6), and then the transforms
   run on the AST (`apply_transforms`): the effects lowering (§5.8), and
   the generator check, which holds a `yield` to where one may be written
   (§5.7). The checks are reported once every module is read. A module
   other than the entry has the names it passes `Dir.embedded` rewritten
   as paths from the entry script's directory (`frontend/embed_paths.h`):
   a literal stays a literal, a computed name becomes
   `Dir._embedded_in(base, name)`, so the runtime and the AOT scan resolve
   every name from one directory.
2. **Splice the stdlib preamble.** `splice_stdlib_preamble` scans the
   ASTs' tokens for stdlib names (`Time`, `Regex`, `Path`, the `assert_*`
   family, …) and prepends a synthesized `<stdlib>` module holding the
   builders of exactly the lazy modules the program names
   (`stdlib/preamble.h`, sources in `stdlib/preambles.gen.h`). A stdlib
   name therefore resolves at compile time, when the compiler sees it.
   The two lowering lanes then take the modules this binary has **baked**
   out of the preamble again (`resolve_baked_preamble`): the build compiled
   each stdlib module to a native object of its own
   (`culebra_preamble_cc`, one `culebra_preamble_<Name>` entry each,
   carried by the driver and by `libculebra_rt.a`), and the lowered
   program opens with a call to each entry — which performs the same
   `_lazy_ns_register` the spliced source would — instead of carrying
   ~20k lines of IR per module.
   The core built-in traits (`Stringer`, `Iterator`, …) are baked the
   same way, under the name `__Traits`, but they reach the entry list by a
   different route: every program registers them whatever it names, so they
   are never part of the splice, and a compiled lane does not lower them as a
   prologue of its own in every program.
   `with_baked_traits` puts the entry ahead of the stdlib ones and
   tells the compiler to leave the prologue out (`BakedLane::traits`);
   the two have to move together, since emitting the call without dropping
   the source would register twice.
   A built-in trait whose defaults a program should carry only if it can
   use them is a **trait unit** instead (`builtin_trait_units`,
   `base/shared.h`): `Eq`, `Comparable` and `Dir`, whose defaults would
   otherwise be most of a built `print("hello")`. The splice selects a unit
   as it selects a module, where the program can reach a default: it names
   the trait, or calls a default only a program calls (`neq`; `lt` and the
   rest), or — for `Dir`, whose defaults the library calls by name on any
   conforming value — names every method the trait requires, or a wrapped
   class has them all. It puts the declaration ahead of the modules and
   bakes it as `__<Trait>Trait`. The AOT scan reads a unit's default bodies
   as it reads the core traits': one counts once its method is named, by
   the program or, for the defaults a unit lists as `library_calls`, by the
   library.
   The executor keeps compiling the spliced source, so the symmetry check
   compares the baked code against it on every run;
   `CULEBRA_PREAMBLE_SOURCE=1` makes the lowering lanes splice again — the
   traits included, which is what `check_baked_preamble.sh` reads the
   switch off.
   What the executor does not repeat is the parse. The same build step
   writes each module's parsed AST as data (`stdlib/preamble_ast.h`), and
   `stdlib_module` builds the `<stdlib>` module from it: each entry's AST
   on its own, its positions moved to where its source sits in the
   module's and its source tokens pointing there, side by side under one
   root as the parse of the concatenation would have them. An entry the
   binary did not bake (a build without the JIT) is parsed once per process
   and goes through the same records. Lines inside the module are each
   entry's own, as in the baked objects; an error raised there reports at
   the user's call into it. `CULEBRA_PREAMBLE_SOURCE=1` takes the parse
   here too, and `CULEBRA_CHECK_BAKED_AST=1` holds every baked AST to its
   parse (`check_baked_ast.sh`, in `just check`).
   One compile-time fact survives the resolution: the `@value` class
   declarations of the baked modules. `parse_baked_value_decls` parses
   (never compiles) each baked module whose source mentions `@value`, and
   the compiler registers just those declarations
   (`register_stdlib_value_decls`) — without them the whole-scope
   unboxing of §5.3 could never fire on a stdlib class in these lanes,
   since the splice needs the declaration it inlines.
3. **Compile.** `vm::Compiler::compile_modules` peels the preamble off
   the front, compiles each dependency in a scope of its own, then the
   entry module, into one `VmProgram`. The program's chunk 0 is the entry
   module's top level; every function literal, method body and
   constructor adds a chunk.
4. **Run.** Either `vm::Exec::run(prog)` or
   `vm::run_modules_via_llvm(modules, …)` — the latter compiles the same
   program and hands it to `vm::Lowering`.

`--vm-dump` prints the bytecode instead of running it
(`vm::dump(prog)`), and `--jit --emit-llvm` prints the lowered IR. Both
are the first tools to reach for when the two lanes disagree.

The other entry points are thin variations on the same four steps:

| Entry | Compiles with | Runs on | Notes |
|---|---|---|---|
| `culebra prog.cul` | `compile_modules` | executor | the default |
| `culebra --jit prog.cul` | `compile_modules` | lowering (ORC) | `--jit-faststart`, `-O<n>`, `--emit-llvm` |
| `culebra build prog.cul` | `compile_modules` | lowering (object file) | linked against `libculebra_rt.a` |
| REPL (`culebra` with no file) | `compile_repl_line` per input | executor | session cells, §8.1 |
| `culebra test` | `compile_session_modules` per file | executor | §8.2 |
| `culebra test --doc` | `compile_modules` per block | executor or lowering | fresh `Runtime` per block |
| `culebra dap` | `compile_modules` with `Debug::Step` | executor | §8.3 |
| `vm::Embed` (C++ host) | `compile_session_modules` | executor | §8.4 |
| Playground (wasm) | `compile_modules` | executor | §9 |

Engine selection is explicit inside the repository: every `just` recipe
and CI workflow sets `CULEBRA_REQUIRE_EXPLICIT_ENGINE=1`, under which a
launch that picks the default engine aborts (`require_explicit_engine`
in `main.cc`). A test lane is thereby forced to name what it measures,
so a change of default cannot silently move a check onto a different
engine. The only intentional exception is the release-diff check (§10.3),
whose subject *is* the default.

## 3. The runtime layer

`rt.h` is what both consumers stand on. It includes, in a fixed order,
the value model (`rt/value.inc.h`), the owned-resource stack for
deterministic `__drop__` (`rt/owned.inc.h`), strings (`rt/string.inc.h`), the core
`extern "C"` helpers (`rt/runtime.inc.h`), fixed-layout views and class
construction (`rt/fixed.inc.h`), multimethod dispatch and the keyword-call
machinery (`rt/dispatch.inc.h`), the iterator protocol (`rt/iter.inc.h`),
the reference-counting implementation (`rt/mem.inc.h`), and the frame a
generator keeps between resumes (`rt/gen.inc.h`, §5.7). None of it names
LLVM.

### 3.1 The value model

A value is 16 bytes: `JitValue { int64_t tag; int64_t data; }`. The tag
is an `int64` rather than an `int8` for an ABI reason: a `{i8, i64}`
return is coerced differently by the C compiler and by LLVM, and the
lowering's emitted calls must match the helpers' C signatures exactly.

| tag | payload |
|---|---|
| `TAG_NIL`, `TAG_BOOL`, `TAG_LONG`, `TAG_FLOAT` | immediate (a Float is the `double`'s bit pattern) |
| `TAG_STRING`, `TAG_STRINGVIEW` | pointer to an inline length header + bytes; traced by the collector, not refcounted |
| `TAG_ARRAY`, `TAG_TUPLE`, `TAG_SET`, `TAG_OBJECT`, `TAG_FUNC`, `TAG_TENSOR` | pointer to a refcounted heap struct (`JitArray`, `JitObject`, `JitClosure`, …) |
| `TAG_UNFILLED`, `TAG_KWREST`, `TAG_NO_SELF` | sentinels used by the calling convention (a defaulted parameter the caller left out, the `**rest` marker, "no receiver") |

Every refcounted struct keeps its `int64_t refcount` at offset zero, so a
retain or release is one memory operation whichever lane emits it. The
collector's own per-object metadata lives outside the object, in an
address-keyed registry (§`memory.md` 6.3).

The heap objects a VM needs are the runtime's existing ones:

- `JitCell` — a refcounted box holding one value; a captured variable
  lives in one (the Lua "upvalue" shape). Cells are also how forward
  references and REPL session bindings are represented (§4.2, §8.1).
- `JitClosure` — `fn_ptr` + an array of `JitCell*` captures + arity. A
  closure the executor builds has a VM trampoline as `fn_ptr` and names
  its chunk through its parameter metadata (§6.1); a closure the lowering
  builds has a native function there. Both are called through the same *JitFn ABI*:
  `void (JitValue* ret, JitClosure*, int8_t self_tag, int64_t self_data,
  int64_t n_args, JitValue* args)`.
- `JitObject` with `Shape` — a V8-style hidden class plus fixed slots,
  inline caches (`JitPropIC`) at property sites, and an any-key side map
  for non-String keys. An instance holds a `+1` on its class object
  (`JitObject::cls`). A read site's IC answers two shapes of hit inline:
  the own slot, and — for a method read on a class instance, whose data
  is in own slots and whose methods sit on the shared meta behind
  `proto` — the proto slot, cached as the pair (receiver shape, proto
  shape) the runtime helper's miss path fills. A view (packed, Shared,
  SharedBuffer, FixedArray, BoundedArray), whose accesses the runtime answers before
  its slots, grows its shape from a root of its own
  (`ShapeRegistry::view_root`), so no read or write cache an Object
  primed can match it. A write site's IC
  (`JitPropSetIC`) settles a warm update in one call,
  `object_set_update`, which answers false for a transition or a
  refusal; the site then calls `object_set_fast`, which words the error.
  The read half of a compound step (`o.k op= v`, `Op::PropWr`) has the
  read site's own-slot arm; its miss is `prop_wr`, which primes the
  site from a plain Object only.
  Isolates run the same compiled code, so they share these caches and
  can prime one site at once. Each cache entry is therefore one word,
  stored and loaded whole: a Shape pointer in the low 48 bits and the
  slot recorded with it above. A reader never sees one shape with
  another's slot. A write site's transition target is a second word,
  trusted only while its parent (`Shape::parent`) is the shape the
  entry guarded on. A class's declared-field layout (`Op::FieldsInit`)
  caches only the shape it leads to, the same way.
  The executor keeps the same caches. Each property instruction
  (`PropVal`, `PropRaw`, `PropSet`, `PropWr`, `PropCo`, `MethGate`) names
  a `Chunk::PropSite` by its `c`: the name, the name-keyed checks a write
  owes (`prop_key_kind`), and that site's `JitPropIC` and `JitPropSetIC`.
  The executor's arms ask them what the IR asks, in the same order (`_ic_own_hit`,
  then `_ic_proto_hit`; `object_set_update`, then `object_set_fast`), and
  a miss goes to the helper the IR's miss calls, which primes them. A
  warm access is a shape compare, not a scan of the shape's names, which
  an instance of many fields made long: a read of the 90th field of one
  took about 400 ns.
- `JitArray`, `JitSet`, tuples, `JitTensor`.

Objects are allocated from a per-`Runtime` slab allocator
(`rt/slab.h`): size-segregated, non-moving, no locking, because a
`Runtime` — the thread-local root of the heap, the namespace caches, the
class and overload registries, the defer stack and the exception carrier
— is one per isolate. Two isolates share code and nothing else (§3.4).

### 3.2 The helpers

Compiled code and the executor reach the language's semantics through
`culebra_runtime_*` functions: arithmetic and comparison dispatch
(including operator overloads), indexing and property access, container
construction, the multimethod registry, class meta and instance
construction, the keyword-argument resolver (`JitParamMeta`), the
iterator protocol, `throw`/`try` translation and the defer stack, and
`__drop__` resolution. A helper owns the diagnostic it raises — kind,
message and the policy for which position it reports — so both lanes
report the same error because they call the same function.

The multimethod registry resolves only when it has to. A dispatcher
whose table holds exactly one overload records it as a monomorphic
shortcut (`JitMultifnDispatcher`, refreshed on every table mutation),
and a positional call its arity accepts invokes it directly — the plain
`fn name`, which would otherwise pay type scoring and a trait walk to
choose among one candidate. An annotated overload's shortcut is gated
per argument on the annotation interned once (`culebra::TypeAnnotation`):
the built-in types' tags and the class and enum names it names settle an
argument with a tag test and a pointer compare, and the picker's own
score settles the rest (a trait, `Enum.Variant`, a callable instance
under `Function`, ...). A call the gate declines takes the picker, so a
mismatch is still the picker's DispatchError rather than the body's
TypeError. The body's entry check (`Op::ChkArg`, `Op::ChkTypeAt`) reads
the same interned annotation, through `Chunk::type_sites`, and so does a
typed field's write.

Helpers follow a small set of ownership contracts for the values they
are handed (borrow, consume-on-every-exit, transfer); `memory.md` §4.3
tabulates them. Two RAII forms recur in the helpers' own C++:
`JitOwnedVal` (an owned argument released on every exit) and
`JitUnwindRelease` (release only if the helper throws).

The per-thread state a call frame touches sits in two objects:
`_jit_thread` (`rt/runtime.inc.h`) holds every source position a call
publishes and the recursion depth, and `_culebra_rt` (`shared.h`) holds
this thread's current `Runtime` alongside a cache of its default. The
grouping is not tidiness. Mach-O has no initial-exec TLS model, so every
`thread_local` variable a helper touches costs its own call into dyld's
`_tlv_get_addr`, so the variables a call site publishes live in these two
objects instead of twelve thread-locals.

A call would still reach one `_tlv_get_addr` per helper (four): the
caller's position publisher, the callee's recursion enter and leave, and
the owned stack's hot pointer. A compiled frame fetches `_jit_thread`'s address once, in its entry
block (`culebra_runtime_thread_state`, the JIT's `thread_state_ptr`), and
does the rest through it: the recursion guard is a load, a compare
against the limit and a store, with the helper kept only for the throw
so the `RecursionError` is the executor's to the byte; the publishers
take the pointer (`culebra_runtime_set_call_site_at`,
`..._positions_at`); and `JitThreadState::owned` caches the current
`Runtime`'s owned stack, dropped on every `RuntimeScope` switch
(`RuntimeTls::on_switch`) and re-resolved by the next frame's fetch. The
executor and the runtime's own callbacks into user code keep the
pointer-free forms, which resolve the same object themselves. That is one
lookup per frame instead of four.

### 3.3 The standard library

`stdlib/bindings.h` binds the standard library: native namespaces (`Math`,
`IO`, `Random`, `FS`, `Net`, `Canvas`, …) as one `kNsRows_*` table each
that the runtime resolves by name — grouped per namespace so an AOT
binary links only the namespaces its source names (`ns_groups()`,
`deployment.md` §4) — the built-in globals (`to_string`, `type_of`,
`range`, …) as `kBuiltinFns`, one symbol per row so that a binary links
the ones its source names in the same way (`builtin_fns()`), and the
value-type methods. A program
installs it once with `install_jit_stdlib()`, which fills the
`ExtensionHooks` that `install_extension` (`rt.h`) registers — the same
seam an embedder uses to add its own namespaces (`deployment.md` §2).
The hooks carry no AST: what a call to an extension emits is decided by
the bytecode compiler, so the hooks only *declare* helpers on a module
being lowered (`declare_runtime`, the one member that needs LLVM) and
answer `is_builtin_var`.

The stdlib modules written in Culebra (`Time`, `Regex`, `Path`,
`Vector`, the assertion helpers, …) are
compiled from source by the same compiler as user code, through the
preamble splice of §2.

The parameter lists every native declares — names, types, defaults,
keyword-only and rest markers, arity bounds — are one generated table,
`canon_sigs_table.h`, read through `canon_sigs.h` by the compiler (for
compile-time checks and `f.params` introspection), by the runtime's
binder (for keyword calls and typed-parameter errors), and by the AOT
archive. A signature change edits that table.

### 3.4 Isolates

`Isolate.spawn`, `Channel` and `Parallel` are built on `isolate_core.h`
(the channel core, fan-in, the worker pool, teardown joins — all
engine-neutral, speaking `SendNode`) and `conc/sendable.h` (the value
serializer). A closure crosses a thread boundary as its code reference
plus positionally copied captures: the child rebuilds the cells in the
same order on a `Runtime` of its own. A closure that captures a `mut`
binding is refused (`Chunk::mut_capture_names` carries the name for the
message). A C++-bodied closure crosses only when it is marked portable
(`JIT_CLOSURE_PORTABLE`): its body is the process's, and its captures are
values of its own, copied as any closure's are. A derived method, a handle
method that reads only `self`, a variant's constructor and a bound method
are; `tools/checks/check_portable_closure_door.sh` holds the mark to their
constructors. A closure, a class object, an enum object, a meta and each
container of data are one node per message however often they are reached,
numbered before their own walk (`JitSerCtx::first`); a container with a
single count met as a member of another is reached only through it and goes
unnumbered (`first_data`). An Object's node carries what it is (a class's meta;
an enum's, the metas of the variants it declared, which the receiver points
back at the copy; an instance's meta and the class it takes along) ahead of
what it holds, walked before the Object counts as visited: an instance that
a static of its own class holds is referred back to there rather than read
as a cycle,
and the receiver marks a class one before its meta's methods can reach an
instance that links it.

## 4. The shared front end

The parser, the loader and the lowerings that come before this are
[`frontend.md`](frontend.md); this section starts where the compiler does.

`FnAnalysis` (`fn_analysis.h`) runs over each function's AST — the
module top level included — before it is compiled, and produces a
`FuncInfo`:

- **Captures.** Which names are captured from an enclosing function
  (`free_vars`, in source order; `optional_free_vars` for a UFCS
  candidate `v.name(...)` that only a method call names), and which of
  the function's own locals nested closures capture (`captured_locals` — these are
  the ones promoted to cells). These are derived from `resolve.h`, the
  one statement of the scope rules: a name a function reads whose
  variable another function declares is a free variable of each
  function from the reader out to the declaring one, which captures it
  (§10.6 holds the compiler's own lookups to the same resolution).
- **EH and defer flags.** Whether the body contains `try` or a scope with
  `defer` (`has_eh`), a defer at any depth (`has_any_defer`, which is
  what makes `return`/`break`/`continue` run pending defers), and the
  scopes and `try` regions that own defers (`scope_has_defer`,
  `try_region_has_defer`).
- **The body's own name.** An undecorated `fn name` or a `let name =
  fn …` literal sees its own name as a prologue-bound local
  (`own_name`, `own_name_source`), not as a capture of the declaring
  scope's cell — the capture would close a refcount ring (cell →
  closure → body → cell) that only the tracing backstop could reclaim.
- `uses_fn`, `uses_args`: whether the `fn` recursion handle or the
  overflow-argument Array is ever read, so frames that never mention
  them pay nothing.

The analysis is injected with one predicate, `is_builtin_var`, so it
stays independent of the stdlib machinery; shadowing is checked by
`lint::scope_diagnostics` on the same resolution, single-sourced with
`culebra lint`.

### 4.1 Declaration semantics

A declaration takes effect from the point it *runs*, not across the
whole statement list. The compiler models this with cells and a runtime
mutability bit:

- Every `fn name` of a statement list, and every `let` that a later
  closure captures before it is declared, is **pre-declared at scope
  entry** as an owned cell holding an unbound sentinel. A closure built
  earlier in the list captures a real cell (mutual recursion works); a
  read before the declaring statement ran raises `NameError` through
  `UnboundErr`, the read guard on lazy cells.
- Each arm of an `if` / `cond` / `?:` is compiled as a block
  (`compile_block_into`): its own scope and its own `defer` scope, so a
  name an arm declares ends with the arm. A declaration inside an
  expression that may be skipped is the one case left with a conditional
  pre-declaration: a later test of an `if` / `cond`, an operand a
  short-circuit skips (`c && (let h = f())`), the rest of a chain after
  `?.`, the right side of `??=`. Which declaration ran is then a fact of
  this call: the compiler records each declaration's `mut` in a slot
  beside it (`Binding::mut_slot`) and a bare write consults it. The
  binding is a cell only when a closure captures the name; otherwise it
  is a plain slot holding the same sentinel, so the lowering sees the
  value rather than a heap load and the tag it carries folds like any
  local's.
- A declaration never writes through a borrowed capture: `fn () { let
  sh = sh + 1 }` shadows the enclosing `sh` rather than assigning it,
  because owning the cell is what distinguishes the two.
- A captured loop variable gets a fresh cell per iteration.

### 4.2 Names outside the function

A bare stdlib global (`println`, `to_string`, …) compiles to `NsGet`,
which resolves the name per `Runtime` through
`culebra_runtime_namespace_get` and yields an ordinary function value —
so a direct call and a call through a value (`let f = to_string; f()`)
share one code path and one set of diagnostics. A lexical binding still
shadows the builtin. A bare assignment to a stdlib global name is an
`ImmutableError`.

## 5. The bytecode

### 5.1 Format

An instruction is fixed-width: an `Op` and four `int32` operands
(`Insn { Op op; int32_t a, b, c, d; }`). Registers are the frame's slots,
each a `JitValue`; a chunk declares how many it needs (`num_slots`, at
most `kMaxSlots` = 8192, or `kMaxTopSlots` = 32768 for chunk 0, the top
level every dependency module also runs in — a bound on machine stack per
executor frame, not on the format). There is no serialization: the bytecode is an
in-memory contract between the compiler and the two consumers, free to
change at any commit.

A `VmProgram` is a vector of `Chunk`s (chunk 0 is the top level; function
literals are reserved in creation order, so nested literals interleave
freely), plus the per-chunk `JitParamMeta` the keyword resolver reads
(`param_metas`) and, once the executor prepares it, one `VmFnDesc` per
chunk for its closures to point at.

A `Chunk` carries, besides `code`:

| field | what it is for |
|---|---|
| `consts`, `str_arena` | scalars, and string constants laid out in the runtime's string format so helpers read them like heap strings |
| `positions` | a run-length side table `insn → (line, col)`; error paths read it, so positions are structural rather than hand-threaded |
| `slot_names`, `slot_debug` | debug tables: a name per slot always, and per-binding live ranges (`SlotDebug`) when compiled for a debug session |
| `arity`, `required`, `param_names/types/has_default/mut`, `kwargs_rest_idx`, `first_kw_only_idx`, `cb_min/cb_max`, `variadic`, `return_type`, `multifn_name` | the signature: what a caller binds against and what `f.params` reports |
| `self_slot`, `fn_slot`, `fn_bound_slot`, `is_getter`, `forwards_args`, `counts_frame` | frame shape: where the receiver and the `fn` handle land, whether this is a getter body or the synthetic constructor thunk |
| `capture_src_slots`, `mut_capture_names` | the capture list: for each free variable, the creating frame's slot holding its cell |
| `slot_rank`, `slot_cell_rank` | declaration order (release ladders walk newest-first) and, per slot, when it became a cell — an index can be a temporary early on and a captured binding's cell later |
| `cleanups`, `temp_points`/`temp_slots`, `defer_mark_slot`, `owned_depths` | the unwind tables (§5.5) |
| `call_argpos`, `kwcalls`, `arity_checks`, `name_tables` | per-call argument positions, keyword-call layouts, built-in arity arms, class method-name tables |
| `call_names` | per method call, the member name its callee was read by: what a call on a missing method (the member reads as nil) is told with |
| `call_targets` | per call instruction, the one function chunk its callee was resolved to, how that chunk relates to the value in the register (`Chunk::Reach`), and whether the callee is read straight out of a cell (§5.3) |

### 5.2 Ownership in the instruction stream

Reference counting is explicit: the compiler emits `MoveRetain` and
`Release`, and the consumers only execute them. Five value-movement ops
set the vocabulary — `LoadConst` (a raw copy; constants are never
refcounted), `Move` (raw copy), `MoveRetain` (a copy with a `+1` of its
own: a borrow), `Take` (transfer: the source becomes nil), `Release`.
Every expression leaves a
`+1` in its result register; a statement's temporaries are released by a
sweep at its end.

The **borrow operand contract** governs throws: an operator or helper
borrows its operands, so when it throws every register is still
frame-owned and the unwind tables (§5.5) are the single releaser. This
is what makes the throw path's cleanup a table walk rather than a
per-site decision.

Captured variables live in cells through six ops — `CellNew`, `CellGet`,
`CellSet`, `CellRelease`, `BindCapture`, `ImmutErr` — so the refcount of
shared mutable state stays visible in the stream. `MakeClosure` fills a
new closure's captures from the callee chunk's `capture_src_slots`.

### 5.2.1 Bookkeeping the compiler proves dead

The bookkeeping above is emitted unconditionally — every scope's slots get
a `Release` on the way out, every borrowed copy a retain, every scope a
mark/exit pair — because the compiler emits it in one forward pass, before
it can know a given slot never holds anything but a `Long`, or a given
scope never registers a droppable resource. `compile_unit` compiles once,
then deletes what two static analyses prove unneeded, to a fixpoint:
deleting one instruction can make another provably dead (a `Release`
that turns out to hold the last read of a slot the analysis had to
assume was live). Both analyses read one chunk and nothing else, so each
chunk is run to its own fixpoint and one a round leaves alone is not
walked again. Both analyses fail safe: an op or a branch neither one models forces the
region to keep its bookkeeping rather than getting elided, so a missed
case costs performance, never correctness.

**Refcount elision** (`plan_rc_elision`) is a forward dataflow per chunk
over the kinds of value each slot may hold: a set of six (`Nil`, `Bool`,
`Long`, `Float`, another value that is not refcounted, such as a String,
and a refcounted one), each kind a bitmap plane of its own so the join
stays a word-wise OR. It decides whether the slot a `MoveRetain` copies
from can hold a refcounted value there (`NonRc` below means it cannot), and
whether the one a `Release` names can hold anything of the heap's: a String
is not refcounted, but the slot holding one keeps it from the collector. In
the ladder a frame returns by, and where the next instruction puts another
value in the slot, only a refcounted value keeps the `Release`. A `LoadConst` gives its constant's kind, and arithmetic
gives what its operands' kinds allow: two Longs a Long, a Float and a
number a Float, two values that are not refcounted another such value, a
refcounted operand anything (its `__op__` runs). All of it is read off the
executor's own switch; anything unmodeled (a container op, …) makes every
slot anything. What each op does is one row of `kOpEffects`,
beside the `Op` enum and checked against its order at compile time, so no
op is without one: where control goes, what it leaves in its destination,
which registers it reads, and three facts other passes ask (its result can
go elsewhere, it can run program code, its `c` is a property site). An op
whose effect was not read off the executor's switch has the conservative
row, Clobber and `kReadsAll`. The elision's transfer, liveness and edges,
the coalescing, the version splice's purity check (§5.3.6) and the JIT
lowering's block leaders all read the table, rather than each keeping a
list of ops.

A call is modeled rather than left unmodeled, and the interesting half is
not its result. `Call a, b, c, d` writes the caller's frame in exactly
two places: the result lands in `a` (whatever the callee returned, so
`Unknown`), and the argument run `c … c+d-1` is left **nil** — the callee
took each argument's `+1`, so the caller's slots are emptied on the way
out, by return and by throw alike (`pop_inline` for a frame the loop
entered, `Drain` for any other call);
`CallM` runs one slot wider, its receiver sitting at `c` ahead of the
arguments. Nothing else in the frame moves — a callee runs on its own
registers — so a call no longer has to raise every slot. That is what
makes the bookkeeping around a call droppable at all: the argument slots
come out of it provably `NonRc`, and the constants either side of it keep
the state they had. `fib`'s chunk goes from ten `Release`s to four, and
the four left are the ones that have to stay (each call's result, the
`MfSelf` handle, the parameter).

A getter, a setter or a dunder runs on a frame of its own too, so a
property read, a field store or a version's guard moves only its own
destination; a field the compiler typed (`PropVal`'s `d`) is read as a
scalar. The state also narrows where a check has passed: past a
`ChkTypeAt` or `ChkArg` against an exact annotation
(`TypeAnnotation::exact`) the slot holds only the annotation's kinds, on
the taken edge of the `JumpIfTag` gate in front of it the tag's kind, and
past an `ArgTag` its tag set's kinds. At the entry only the parameters,
the receiver and the function's own slot may hold anything; every other
slot starts nil in both lanes. A statement over field runs (§5.3.6)
thereby leaves its first version with no refcount instruction at all when
it computes with runs and Float parameters (`tests/resolve_shape_test.sh`).

**Typed arithmetic.** The same state says where an arithmetic operator's
operands are both Float or both Long: a typed parameter past its check, a
literal, a field of a flat `@value` run (`ValueUnbox`'s `d` names each
field's tag in `Chunk::value_unbox_tags`, which the declaration's flat
layout admits), a `Math` function's result (`NsCall`, by the return type
its canonical signature declares, which the executor asserts), or an
earlier typed result. Such an operator is retagged
to its typed op (`AddF` … `NegF`, `AddL` … `NegL`), which runs the generic
op's numeric arm and nothing around it: the executor skips the tag tests,
and the lowering emits the arm where the generic op emits a dispatch of
about seven blocks. Each lane has that arm once (`long_arith` and
`float_arith` in `Exec::dispatch`, `emit_long_arith` and
`emit_float_arith` in the JIT), shared with the generic op, so the
results, Long's wrapping and a zero divisor's error, at its position, are
the generic op's own (`tests/test_typed_arith.cul`). A Long with a Float
stays generic, since its arm converts. In a statement over field runs this
is the arithmetic of the first version: in a rigid-body step it took the
function the JIT compiles at start-up from 4692 blocks to 3394.

Dropping a `MoveRetain`'s retain, which leaves a plain `Move`, needs only
the forward pass; dropping a
`Release` needs a second, backward liveness pass too, because `Release`
is destructive (it nils the slot) and later code depends on the nil — an
outer scope's ladder and the throw-path unwind release the same range
without double-releasing because an inner step already emptied it, and a
`for`-in cursor slot must not inherit a stale value the next generation
reads as a live iterator (`ForSlot`, §5.5). The liveness pass pins
exactly the slots where that matters (a cursor's whole 12-slot run, a
scope's defer mark, a handler's caught slot) live everywhere; an
ordinary slot owes the throw path nothing, since releasing a
non-refcounted value there is already a no-op. For the same reason a
`Release` of a slot the forward pass proved `NonRc` reads nothing in the
liveness pass: it does nothing to whatever value is there, nil or not, so
it does not keep an earlier `Release`'s nil alive. Counted as a read, the
`Release` of a slot each statement reuses waited for the next statement's
to go, and the fixpoint took one round per statement. The liveness
worklist hands out the last pc first, since liveness flows backward:
handed out first to last, each pc was walked again for every change below
it, and a module chunk of n top-level functions (n slots, about 6n pcs)
took O(n²) walks of an n-bit set, 2.1 s of a 2.4 s start at n = 4000.

**Owned-stack elision** (`owned_plan_for_chunk`) targets `OwnedMark`/
`OwnedExit` pairs (§5.5, `memory.md` §"owned stack"): a nested scope's
pair (never the frame's own, at depth 0 — the throw path reads
`marks[owned_frame_depth]` directly, so removing its `OwnedMark` would
leave that read looking at whatever the slot last held) is dead when the
run from its `OwnedMark` to the first `OwnedExit` of its depth holds
nothing that can register a droppable object — instance construction, a
property write that binds `__drop__` (`fixed.inc.h`'s `_jit_owned_bind_drop`
call sites), or a call, whose callee can return a cycle that only this
bracket would drop — and no way out but that `OwnedExit`: the only
branches in it are jumps and tests that go forward, no further than the
`OwnedExit`. The throw path resolves only the frame's mark, so a nested
bracket is a synchronous-path optimization the unwind never sees. The
check is a plain sequential scan, not a CFG walk: every instruction of
such a run is one the scan has looked at. An `if` arm that only computes
loses its bracket this way (`acc += i` tests for an in-place result), a
loop inside the run or a branch around the `OwnedExit` keeps it, and a
loop body with an `if` inside stays conservative on the first round;
fixpoint iteration recovers most of that: once an inner bracket that WAS
eligible is deleted, its formerly-nested body reads as flat code on the
next round, and an outer bracket around it can become eligible too.

**Destination coalescing** is the third, and it is not about refcounts at
all: two thirds of every `Take` is the second half of `<producer> X ;
Take Y, X` — an expression computes into the temp the compiler minted for
it, and the very next instruction moves that temp where the value
belongs. The producer can write `Y` itself. What changes is what `X`
holds afterwards: the `Take` would leave it nil, and now the producer
never touches it, so it keeps what it had. Both halves of that are
covered — the liveness pass says nothing reads it, and nothing releases a
stale value out of it either, since the producer overwrote `X` without
releasing it and a live value there would have leaked in the original
code. A jump landing on the `Take` would reach it without the producer,
so a jump target is never a candidate.

**The borrow that is a transfer** is the fourth. When `MoveRetain X, Y`
is followed by `Release Y`, the copy's `+1` and the release's `-1`
cancel — the value is never its last reference in between, so no `__drop__`
can run — and the two become one `Take X, Y`, which leaves `Y` nil just
as the `Release` did. That is how a function returns a parameter as is.

**Fusing the ladder** is the fifth, and unlike the four above it proves
nothing — it is about the SHAPE of the code rather than its dataflow, so
it runs once after the others have reached their fixpoint. Releasing a
scope is one decision the compiler already made as a unit, and spending
an instruction per rung on it is what leaves `Release` at 30% of the
bytecode a program holds. A run of them becomes one `ReleaseMany` naming
the same slots in the same order, end to end in `Chunk::release_slots`
(one array for the whole chunk, not one per site: a ladder is usually two
or three rungs, and at that length a second indirection costs more than
the dispatches the fusion saved). A ladder may not be entered in the
middle, so a run stops at any pc that is a jump target or a cleanup's
start, end or handler — the ranges an unwind picks a ladder by. The
refcount and owned-stack analyses need no arm for the new opcode: its
`kOpEffects` row and the owned-stack analysis's `default` are clobber-all
/ read-all, the safe direction, so the postcondition they assert only gets
more careful.

Deleting or rewriting an instruction is a pass over the finished `Chunk`,
not a second emission: the eight pc-keyed tables (`code`'s jump operands,
`positions`, `cleanups`, `slot_debug`, `temp_points`, `call_argpos`,
`call_names`, the dense `call_targets`) move with it through one
`pc → pc'` map, closed
because bytecode is never serialized (§5.1) — a pc has no reader outside
this compile. `while i < n { i = i + 1 }` drops from thirteen
instructions a loop iteration to eight this way: three `Release`s (the
loop carries only a `Long`) and the loop body's `OwnedMark`/`OwnedExit`
pair (nothing in it constructs a droppable object). Over the tests and
the language front ends together, the four passes take 1,684,313
instructions to 1,608,765; the fifth takes what is left down by a further
25% — a release ladder is two or three rungs and there is one at the end
of almost every scope.

### 5.3 The opcode families

161 opcodes, grouped:

| family | ops | notes |
|---|---|---|
| values | `LoadConst` `Move` `MoveRetain` `Take` `Release` `ReleaseMany` `ValueBox` `PropPeek` `DeclMatch` `ValueUnbox` `ValueStore` | §5.2; `ReleaseMany` is the fused release ladder the shape pass emits (§5.2.1); `ValueBox` reboxes an unboxed `@value` run (§5.3.4); the other four are a field's value read and written as a run (§5.3.6) |
| arithmetic, bitwise, comparison | `Neg` `Not` `Add` … `Pow` `MatMul` `BitAnd` … `UShr` `BitNot` `Eq` … `Ge` `JumpIfSame` | each is one runtime dispatch, with the arithmetic and comparison ops deciding both-Long and both-numeric inline first (`Neg` its Long and Float arms); `d=1` on an arithmetic op marks a compound assignment's in-place Tensor step |
| typed arithmetic | `AddF` `SubF` `MulF` `DivF` `ModF` `NegF` `AddL` `SubL` `MulL` `DivL` `ModL` `NegL` | never emitted: §5.2.1's analysis retags `Add` … `Neg` over two Floats or two Longs; the generic op's numeric arm alone |
| containers | `ArrayNew/Append/Push/Extend/Resize` `TupleNew/Push/FromArray` `ObjectNew/NewShaped/Set/SetAny/Merge` `SlotInit` `RangeNew` `ChkLong` `ChkNum` | the container absorbs the element's `+1`; `SlotInit` is `ObjectSet` by slot index for a literal whose Shape was pre-built (§5.3.5) |
| access | `Index` `IndexWr` `IndexCo` `IndexSet` `PropSet` `PropWr` `PropCo` `PropVal` `PropRaw` `HasProp` `UfcsTakes` `NsWrChk` `NilChk` | read / write / coalescing-write forms of subscript and property access; `PropVal` is a plain property read that may invoke a getter |
| calls | `Call` `CallM` `CallKw` `Ret` `RecEnter` `RecLeave` `ModuleEnter` `ArgsRest` `KwRest` `JumpIfFilled` `ChkArg` `ChkTypeAt` `PosSnap` `BoundPos` `ArgTag` | the JitFn ABI; `ArgTag` records the tag a parameter's entry check just settled (§5.4); `CallM` resolves a method (user or built-in) on its receiver; `RecEnter` counts the frame against the recursion limit after the parameters are bound, and starts the frame an error's trace shows (§6.2); `ModuleEnter` names the module whose top level chunk 0 runs next, for the trace, and runs no code |
| built-in methods | `MethGate` `ChkParam` `BMeth` `BArity` `CbType` `ArityChk` `BareMethChk` | §5.4 |
| closures and names | `MakeClosure` `CellNew` `CellGet` `CellSet` `CellRelease` `BindCapture` `ImmutErr` `UnboundErr` `NsGet` `LazyNsReg` `FnHandle` `ModReg` `ModGet` | §4.1, §4.2; `ModReg`/`ModGet` publish and read a module's export object |
| functions and classes | `MultifnReg` `MfSelf` `ClsSelf` `ClassMeta` `ClassObj` `MakeInst` `FieldsInit` `FieldInit` `BindStatic` `SelfMerge` `DeriveFn` `RegPack` `EnumVariant` `TraitReg` `TraitDefault` `TraitReset` `ClsParamsChk` `ClsParamsWalk` `WkErr` | `MultifnReg` registers a body into the runtime's arity-dispatch registry; class declarations build a meta and register members |
| patterns | `TypeMatch` `SeqChk` `SeqGet` `SeqRest` `ObjGet` `ObjPlain` `ObjRest` `DestrErr` `JumpIfTag` | `match` arms and destructuring; a failed test jumps to the next arm with nothing live. A destructuring statement whose value nothing reads, with a literal of the targets' own count on the right and only names (not `_`) or places as targets (`(a, b) = (b, a)`), uses none of these: the literal's elements go to the targets directly, and no Tuple is built |
| control flow | `Jump` `JumpIfFalse` `JumpIfTrue` `JumpIfNil` `JumpIfNotNil` `Halt` | `JumpIfFalse` carries the shared truthiness coercion (a non-Bool condition is a TypeError) |
| loops | `ForPrep` `ForLoop` `ForOpen` `ForNext` `ForDispose` `Safepoint` | a counted `for` over a Long range is the fused pair, a sink (`for _ in 0..n`) included; anything else walks a 12-slot cursor (`ForSlot`) through the protocol |
| exceptions and defer | `Throw` `Rethrow` `CaughtPos` `RaiseErr` `DeferMark` `DeferPush` `DeferRunTo` `OwnedMark` `OwnedExit` `DropSuppress` `Drop` `DropChk` | §5.5; `OwnedMark`/`OwnedExit` bracket a scope on the owned-resource stack for deterministic `__drop__` |
| strings and output | `Fmt` `StrCat` `Disp` `Println` `SetOpPos` | interpolation, and the `println(<one arg>)` peephole |
| namespace functions | `NsCall` `ToFloat` | a direct `Math.f(args)` / `to_float(x)` reaches its helper without the resolver or a closure (§5.4) |
| sessions and debug | `ReplCell` `ReplBind` `DbgStmt` | §8.1, §8.3 |
| frames of generators and effect bodies | `GenStart` `Yield` | §5.7, §5.8 |

**A callee the compiler can name.** A `let name = fn …` its statement
list declares once is bound to that literal for good: it takes no `mut`,
nothing can rebind it, and the one thing that could change it is a
second declaration of the same name in the same scope. The compiler
tracks that as `Binding::Known` — one record holding the chunk, how it is
reached, the cell the answer is anchored to, and (below) the constructor a
`.new` on the name would enter. A capture inherits it, since the cell it
borrows is the one that binding owns, and a later declaration writing that
cell strikes what was resolved through it. The per-call answer goes in
`call_targets`.

The same record carries the scalar a `let` written once from a literal
holds (`Known::constant`). A read of such a name through a cell — a
captured `DT = 0.016` — is then the constant itself, a `LoadConst` where
a `CellGet` would have been: neither engine chases the cell, and the tag
is in the code for the lowering's SCCP to fold the downstream arithmetic
and comparison dispatches on. A plain slot needs no such fact, since the
lowering already sees what was stored into it. The strike is the same
one: a re-declaration writes the folded reads back into the cell reads
they stood for (`const_sites_by_cell`). Only the code is static:
the closure still rides the register, because its captures are the
caller's. Both consumers then skip the same three things — the
`TAG_FUNC` check with its two cold probes, the parameter-meta lookup
behind `check_pos_count_cls` (the cap is the callee chunk's and the
positional count is the site's, so the answer is a compile-time one),
and the `fn_ptr` indirection. The executor enters the named
chunk; the lowering emits a direct call to that chunk's function.

This shape has no run-time fallback: the site does not test what it was
handed. What checks it is an `assert` in the executor's resolved arm,
against the closure that actually turns up — so the assert lane (§10,
`just test-assert` and CI's linux-assert job) runs the whole sweep with the
prediction armed, and a release build pays nothing.

`Chunk::Reach` names which of three shapes a resolved site is, and they are
alternatives rather than flags: `Direct` is the one just described, `Mono`
and `Guarded` are the two below. Each owes at most one run-time question,
which is why the executor asks it in one place (`resolved_entry`, shared by
`Call` and `CallM`) and the lowering emits one diamond for whichever shape
has one.

**And a `fn name`.** A `fn name` binds a dispatcher, not a closure: its
overloads live in the runtime's registry, so the body is not reachable
from the call site at all. One shape makes it reachable anyway — a name
the statement list declares exactly once. Only a same-scope second
declaration appends to a dispatcher's table (the `into` operand of
`MultifnReg`), so such a table holds its one entry for as long as the
dispatcher lives, and that entry is the only method dispatch could ever
pick. The compiler records it as `Known::chunk` with `via_mono` set,
and marks the site `Reach::Mono` — or `Reach::MonoGated` when a
parameter is annotated, whose site enters the body only for arguments the
dispatcher's gate admits (`culebra_runtime_mono_admits`) and calls the
dispatcher otherwise, so a mismatch is still the picker's `DispatchError`;
the dispatcher carries that body in its second capture cell, rewritten
whenever the table is. A resolved site reads it — three loads, no
registry — and enters the named chunk with the body as the frame's
closure. Only the argument counts the lone overload accepts are
recorded, so every other count still reaches the dispatcher and its
`DispatchError`. The body's own name is the same grant: `MfSelf` yields
the dispatcher this body was registered into, which is what makes plain
recursion a direct call.

The question this shape asks is whether that capture still holds a body. A
null payload falls through to the dynamic arm the site would have taken
anyway — and the assert above covers this arm too, since what it is handed
is the body the dispatcher led to.

**And the constructor behind a class name.** `C.new(args)` is the one step
down a postfix chain that resolves: a constructor arrives through the class
object rather than by being the head, so `head_callee` never sees it. A class
declaration binds its name under the same "written exactly once" rule, so
`Known::ctor` inherits that argument rather than needing a new one, is
anchored to the same cell, and is struck by the same revocation. The grant is
refused where the answer can move at run time — an overload set makes the
constructor a dispatcher rather than a chunk, and a decorator that is not one
of the compile-time markers may hand back something that is not the class.

Inside a member the class name is read off the **receiver** (`ClsSelf`), so
its value is a run-time question even though its chunk is not: a method value
moved onto a foreign object would resolve the same name to a different class.
Such a site is `Reach::Guarded` — it keeps the chunk and asks, before
entering, whether this callee really is that chunk's closure. The executor
asks with `call_target_holds` (the predicate the assert above uses); the
lowering compares the closure's `fn_ptr` against the function the target
names. A miss takes the dynamic arm it would have taken all along. A class
name reached from the declaring scope or through a capture keeps the
unguarded answer.

**Borrowing the callee.** A call borrows what it calls: the caller's
`+1` is never handed to the callee, on any arm and on any lane. So the
callee does not need a register at all when the name behind it is one
the compiler already knows cannot change under the call. That is the
third fact `call_targets` carries: the `b` operand names a **cell**, and
the value inside it is the callee. Both the read's retain and the
`Release` that matched it at the end of the statement disappear, and the
executor loses a whole instruction — the site is a `Call` and nothing
else. The same table row carries this whether or not the site's chunk
was resolved: where the callee is read is a fact about the instruction,
not about the code it reaches, so a re-declaration that strikes the
chunk leaves the bit alone.

Two properties make the borrow sound, and both are about the cell rather
than the value. Nothing writes it under the call: the binding takes no
`mut` and is neither conditional nor a session cell, which leaves the
declaration as its only writer, and a declaration is a statement of this
frame — the frame blocked inside the call. And nothing frees it under
the call: the cell is released by the ladder of the frame that owns the
slot, which is that same frame. A **capture** has the first property but
not the second — its cell belongs to the running closure, and nothing at
the site says the closure outlives the call — so a captured name is
copied as before, and the test is `slot_cell_` rather than `is_cell`.
`Exec::BorrowWitness` checks the claim in the assert lane (§10.2): the
cell still holds the same value when the call is over, the throw path
included.

The runtime is held to the same rule wherever it calls a Function the
caller did not hand it a count of: a method it looks up by name or by
protocol (an operator's `__add__`, `__str__`, `hash`, a callable
instance's `__call__`, a `for`'s `iter`, `next` and `dispose`), and a
callback it finds in a user's container. Only a class meta passes both
tests: its methods are fixed once declared, and an instance keeps its
meta alive. An instance's own slot fails the first (the method can
assign it), and so does a trait's default table (a trait declared again
releases the bodies it held). So a lookup answers a `JitHeldMethod`,
which lends a class meta's method and takes a count of anything else for
as long as the runtime calls it — CPython's rule for a borrowed
reference. A `for` keeps the `has_next` and `next` it opened with for the
whole walk (in the cursor's two Function slots, which the run's ladder
releases), so a `next` that replaces itself is called again on the next
step and dies when the walk ends; the lazy chains keep theirs in their
capture cells the same way. A probed `__call__` comes back at `+1` and
compiled code calls it through `culebra_runtime_call_held`, which owns
that count for the call; the executor holds it in C++ and calls it
unrooted, so on wasm no collection runs beneath it. A class's own
`__call__` is lent and stays a rooted call. A raw
`JitClosure*` cast is counted per file by
`tools/checks/check_borrowed_closure_door.sh`, so a new borrow is looked
at before it lands.

The rule is the same for any value native code reads without a count
(out of an array, a slot, a cell) and then holds across a call that can
run program code: a closure call, a release that runs a `__drop__`, an
allocation whose collection runs one. `tools/checks/check_gc_hazard.sh`
finds such holds with a clang analysis of the runtime (the shape of V8's
gcmole): a borrowed callee, a borrowed value kept in a `std::function` or
a field, and a borrowed value live after such a call. It allows none but
the holds it names with why each is sound (the running closure's own
captures, a String no release frees, a table the program cannot change
under the call), and the known holes it lists apart until each is fixed.
A value held through a `JitOwnedVal` or `JitHeldMethod`
is owned and is not a hold. The IR the JIT emits is out of its sight.
What the analysis cannot read is watched while it runs: `just asan`
(CI's linux-asan) runs the embedding smokes, the vm/jit sweep and the
gc-stress sweep on an AddressSanitizer build that hands every slab block
to `malloc` (memory.md §3), so a value freed under a call that still
holds it is reported where it is read, in the executor or in the runtime
the JIT's code calls. The JIT's own code is not instrumented.

A native object that keeps a Function past the call that handed it over
takes its count where the collector can see it. A Search index keeps its
analyzer's hooks, and an Http.server its handlers, in the C++ half of
its handle, which reports them as the handle's edges
(`JitHandle::each_value`, memory.md §6.2), so a hook that reaches its own
index is garbage along with it. A pin is a root, and is used only for a
span that always ends — a request's body producer, a part's stream, a
response's stream — where nothing is left pinned once the transfer is
over.

### 5.3.1 A flat `@value` chain is compiled, not called

Naming a callee is the ceiling of §5.3's resolution — the code is static,
but the call itself still happens. A `@value` class whose declared fields
are all machine scalars goes one step further: `C.new(args)` and a chain of
field reads and same-class method calls on the result compile to slots
instead, with no instance built and no call emitted at all, as long as the
whole chain stays that way. `C(args)` calls the same constructor and is the
same construction (`culebra::construction_call` answers both shapes, and
where each keeps its arguments).

Eligibility is decided by `try_inline_value_chain` before a single
instruction is emitted, over three questions, and a `no` to any of them
compiles the ordinary boxed form unchanged — there is no half-inlined state
and no run-time fallback. The class must have a flat layout
(`FnAnalysis::value_layouts`): at least one declared field, every one a
scalar, none with an initializer expression (an initializer runs through the
field-init thunk, which is a frame). The layout is kept by the class's
declaration, not by its name: two classes may share a name (one at the top
level and one in a function, or a program's own `Vector2` and the stdlib's),
and each declaration has its own fields and field types. Each member's body must be splice-able
(`inline_body_ok`): straight-line control flow, no nested `fn`/class literal,
and — outside the constructor — no `self.x =` write, which on a boxed
instance is the freeze's `ImmutableError`. And every name the body reads must
mean, where it lands, what it meant where it was written. A body with a free
variable is refused: the variable is the program's (a `Math` of its own, a
function a UFCS call names), and the landing site may not see it, or may see
another one. So is a body that reads `fn`, the frame's own handle, which
spliced would be the landing frame's. Otherwise every other identifier is
walked and must be `self`, a parameter, a local of the body, the class's own
name, or a stdlib global or namespace — the walk is needed because a
namespace is not a variable and `FuncInfo::free_vars` never lists it.

That check asks nothing of the landing site, because the splice does not
read names there. While a body is spliced in — and while one is only being
asked about — a per-member record is on top of `Compiler::member_frames_`, and
every lookup by name (`lookup_name_mut`) answers through it: the scopes the
splice itself opened (its parameters and locals), then the class under the
name the body calls it by, found by its declaration
(`Binding::Known::value_class`) rather than by spelling, and nothing else.
`self` is the run the record points at. A name left unbound is therefore the
stdlib's. So a block that declares its own `Vector2` or `Math` and then
calls a stdlib `Vector2` method changes nothing in that method, and the
question asked ahead (a whole-scope walk at a `let`) and the one asked at
the splice cannot differ.

The splice itself (`emit_inline_body`) reuses the ordinary statement
compiler, `compile_statement`/`compile_expr`, inside a scope the caller pops
when the splice is done — the same machinery an `if` or `for` body already
uses to compile "into" the surrounding frame. What is bespoke is the
parameter binding: each argument is already a compiled `ExprResult`, so
binding it is a plain slot store, and a typed parameter is checked with
`Op::ChkTypeAt` rather than `Op::ChkArg` — `ChkArg`'s failure path resolves
its report position from thread-locals a real call publishes
(`culebra_runtime_param_pos`), and an inlined site publishes none. At an
inlined site the position is static (the argument's own expression), so
`ChkTypeAt` is stamped there instead; the two runtime helpers share one
format string, so the diagnostic text is identical either way.

The body's temporaries end with the body, before its scope is popped, as a
boxed call's end with its frame, not at the end of the caller's statement.
A scope's pop never hands out the slot of a temporary still on the
statement's sweep list, whichever construct took it: otherwise the
caller's next run, the result of the following step that a `let` adopts as
its home with no copy, could land on such a slot and be released at the
statement's end.

A chain is only ever offered the unboxed form when it stays that way to a
scalar leaf — a run reaching any other consumer is not something this
builds a re-boxing path for, so `let v = C.new(...)` used as a value simply
compiles the ordinary way. That restriction is what keeps this landing with
no reification: every unboxed value this produces is consumed by more of
the same compile-time machinery, recursively, which is also what collapses
a method whose own tail constructs the same class (`V2.__add__` returning
`V2.new(...)`) without a separate pass.

The walk over a chain's steps (`chain_end`) therefore answers three ways,
not two: *declined* (some step needs an object), *scalar* (it ended on a
field read, or on a member whose value is not its class), or *run* (it
ended still holding the instance). The two ways of staying unboxed are kept
apart because their consumers differ. A scalar is an ordinary value in one
slot. A run is N slots, which only a consumer that asked for one can take:
§5.3.2's operator operand and a member's own tail, §5.3.3's `let` and
write. The emitter is told which of the two its caller takes
(`try_inline_value_chain(ast, want)`: a postfix chain anywhere in the
program wants a scalar), and `chain_resolves_to_class`, the lookahead every
run consumer asks, hands back a class for the run answer only. Answering both with one "the chain
qualifies" would let a scalar-ended chain be read as a run of the class it
had built on the way.

### 5.3.2 An operator on that value also splices

`v + g * DT` reaches `__add__`/`__mul__` on the boxed path, through the same
runtime dispatch as any other arithmetic. When both are flat `@value`
classes, `Op::Add`/`Sub`/`Mul`/`Div`/`Mod`/`MatMul`/`Neg` splice the
dunder the same way a `.method()` step in §5.3.1's chain does — one class,
one instance, one splice, still no object built. The left operand's own
dunder is the one the boxed dispatch reaches first, so an operand[0]
proven a run reaches exactly that method.

A number on the left (`k * v`) has no operator methods, so the boxed
dispatch asks `v`'s next, in the runtime's order (`arith_asks`): its
reflected method `v.__rmul__(k)`, then for `+` and `*` its own
`v.__mul__(k)`. When `k` is known to be a number and `v`'s class declares
the reflected method, that method is spliced with `v` as the receiver (an
overload set declines, as on the left). A class that does not declare it
may still answer it through a trait's default, which only the run time
knows, so `k * v` on a class with only `__mul__` keeps the operator. `k` is
a number when it is a numeric literal, a name whose declaration is one (a
`let` of a number declared once, `number_let`, or a parameter annotated
`Long`, `Float` or `Long | Float`, `FnAnalysis::number_declarations`), or
arithmetic of those (`static_number`). A name is asked by the declaration the resolver
gives it, not by the binding in scope where the compile is, so a round that
decides before a loop body compiles and the body's own compile agree about
a `let k = ...` the body redeclares. `fold_steps` is the one place a fold is read
as a head and its steps (each a dunder and its operand): `k op v ...`
reads as head `v`, first step the reflected dunder with `k`, and every
lookahead, walk and emitter of a fold takes the fold from there. `k` is
evaluated after `v` then, which is not observable only because `v` is a
bare name, whose read has no effect (`k` may throw: `1 / 0`).

An operator fold (`ADDITIVE`/`MULTIPLICATIVE`, and `UNARY_MINUS` sized down
to one operand) decides before compiling anything, not operand by operand:
`fold_resolves_to_class`, a pure, non-emitting lookahead, is asked of the
*whole* operator sequence first. Operand[0] must resolve to a run
(`chain_resolves_to_class`, §5.3.1's eligibility check asked for a run),
and every operator in the chain must resolve to a splice-able
dunder on the class operand[0] would produce, checked with the exact same
three tests the splice itself runs (the method exists, is eligible, and
takes one argument) — not just that the token maps to a dunder name at all.
Only if every operator qualifies does operand[0] compile as §5.3.1's chain
ending in a run (still holding the instance rather than a scalar); every
other operand in
the program always reifies through the ordinary boxed path. This whole-fold
scan is what makes the fold loop unconditional: once the accumulator is
unboxed, every operator ahead of it is already proven to splice, so there
is never a partway decline that would need re-materialising an
already-unboxed accumulator — the same "decide once, emit or don't"
discipline as §5.3.1 itself, just asked over a sequence of operators
instead of a sequence of chain steps.

A member whose tail *is* the operator — `__add__`'s body ending in
`C.new(...)` for its own class — needs one more piece §5.3.1 did not: its
own tail must be spliced as a run too, not compiled through the ordinary
`compile_expr` descent, which never lets a chain end holding the class
itself. What a member's body leaves is part of the answer to whether it
splices at all (`inline_body_end`: declined, a scalar, or a run), and
everything that sizes a member's result reads it there: the chain walk
deciding whether a step leaves a run for the next one, and the splice
allocating that step's result as N slots or as one. It is a run when the
tail is a construction chain of the member's own class that ends *in a
run*. Naming the class is not enough: `C.new(...).x` builds one and yields a
scalar. Sizing the result on the construction alone leaves every slot past
the first holding whatever the run's zero-init left there, with only the
first slot ever written (`C.new(5.0, 6.0).getx().y` would read 0.0 where
the boxed class raises a TypeError). One walk of the body gives both answers, so a tail that chains
through other members is walked once per member; asking "does it splice"
and "what does it leave" separately walks the tail twice at every level,
which is exponential in how deep such a tail goes.

**The operand a splice consumes can be a run too.** Nothing above says how
the *other* operand arrives: it went through the ordinary `compile_expr`
descent, so `v = v + C.new(...)` still built one instance per step — the
accumulator had stopped allocating, the operand had not. It can stay a run
when two things hold, and both are cheap to ask before it is compiled:

- the operand resolves unboxed on its own — the same three shapes a write's
  RHS accepts (a `C.new(...)` chain, a fold like `g * DT`, a negation), and
- the dunder's parameter is only ever *used* in ways a run can serve.

The second is not a new rule. A parameter bound to a run is an ordinary
unboxed binding for the length of the splice, so `o.x` inside the body
compiles through the very machinery a marked local's own chain does — and
the eligibility question is the one §5.3.3's whole-scope walk already
answers, asked about the dunder's body instead of a statement list. A
parameter read bare anywhere (`o == nil`), or carrying a type annotation
that does not admit the run's class, declines. One that
admits it (`o: C`, `o: Any`) has nothing left to check: a run of a known
class passes it by construction, the same test a run-returning member's
return type is held to.

That decline is a *refinement*, never a veto: the fold's up-front scan
already proved the dunder splices with a boxed parameter, so declining
here means only "compile this operand the way it always was". Which is
what keeps the scan and the emitting half from being able to disagree —
the scan's promise holds either way, and it never has to know which
binding form the operand ends up taking. With both halves unboxed, a
`v = v + C.new(...)` step allocates nothing at all, and the loop body it
sits in reduces to its arithmetic.

**A method's argument is bound by the same rule.** A spliced method call
(`p.rot(b)`) binds its arguments to its parameters exactly as an operator
binds its operand to its dunder's, so each argument asks the same two
questions (`member_param_takes_run`, generalised from the dunder's one
parameter to any member's `index`th): it stays a run when it resolves to
one and the parameter is only read as one, and is compiled the ordinary
way otherwise. The whole-scope walk answers with `chain_args_ok`, which
the emitter (`splice_member_arg`) mirrors argument for argument; an
argument neither of those takes is a reboxing boundary (§5.3.4), as before.

**A chain on a local can end in a run.** `p.rot(b)` leaves an instance of
`p`'s own class, and wherever a bare `p` may stand as a run — a fold's
operand[0], a write's RHS, a compound step's operand — such a chain may
stand too: `chain_resolves_to_class` answers it from the local's binding,
`try_inline_value_chain` splices its steps onto the local's slots, and the
walk counts it as rooted at the name (`run_rooted_at_name`). So
`p += p.rot(b) * 0.5` builds nothing.

Two consumer rules keep a run from reaching code that expects a tagged
Value:

- **Every dunder a fold would splice must itself leave a run
  (`inline_body_end`)**,
  not just exist with the right arity. Every consumer of a spliced
  operator's result — the fold's own accumulator, a reassignment's
  copy-back, a trailing chain's field read — treats it as an N-slot run,
  and a dunder returning a scalar hands them one slot with N assumed
  (a scalar-returning `__add__` under `(a + b).x` would read the slot
  *before* the result). A class with such a dunder never splices
  through it, and the boxed path answers — including the TypeError a
  field read on its scalar result raises.
- **A bare `self + o` or `-self` inside a member body never classifies.**
  `receiver_refs_stay_unboxed` accepts a fold or negation with the
  receiver as its operand only outside a body, because inside one there is
  no consumer for the run it produces — a member's out slot is a run only
  for a `C.new(...)` tail, a body-internal fold-headed chain has no
  lookahead to consume it (`try_inline_run_headed_chain` resolves operand[0]
  through a `Binding`, which `self` never has), and anything else expects
  a tagged Value. Accepting one gives four different wrong behaviors from one
  cause: `addp(o) { self + o }` returns its own first *field*, `-self`
  reaches `Op::Neg` on one, `println(self + o)` prints one, and
  `(self + o).len()` raises a TypeError. Such a member declines whole
  and every consumer of it compiles boxed.

A class's own name inside its methods (`FuncInfo::own_name`, read off the
receiver rather than a captured cell) is turned off only for an actual
decorator, whose binding is that decorator's return value, possibly not
the class at all. A compile-time marker (`@value` / `@packable` /
`@derive`, which the compiler reads itself) does not turn it off. That is
what lets the same-class tail recursion §5.3.1 documents (`V2.__add__`
returning `V2.new(...)`) inline.

### 5.3.3 A local can stay unboxed for its whole scope

§5.3.1/§5.3.2 only ever unbox a *value already in hand within one
expression* — a literal `C.new(...)` chain, or an operator fold's own
operand[0]. `v = v + g * DT` reused across loop iterations needs the same
value to survive from one statement to the next, which neither mechanism
reaches: a bare read of `v` produces an ordinary boxed `ExprResult`, so the
fold's up-front scan sees no eligible operand[0] and reifies every
iteration.

`let [mut] v = <unboxed rhs>` closes that gap with **whole-scope
eligibility, no reification**: before compiling a single statement of
`v`'s scope, `precheck_value_bindings_at` walks every later reference to `v` in
the same statement list (`value_ref_ok`) and proves each one is a
shape this splice machinery already understands — a `v.<field>` /
`v.<method>(...)` chain, a fold/negation-headed postfix chain ending in a
scalar (`(v + g).len()`), a write `v = <rhs>` whose RHS is itself
fold/negation/construction-shaped (`value_write_ok`), or a compound
step `v += e` / `v -= e` / `v *= e`, which splices the same dunder the
desugared reassignment would. The declaration's own RHS accepts the same
three shapes a write's does — a construction chain that ends in a run, a
fold, or a negation — so `let d = C.new(...) + C.new(...)` persists the run
§5.3.2 built, and `let d = C.new(...).len()` is an ordinary local. A
fold's operand[0] may itself be any of the three (`p * 0.5 + v`). A
method chain on a local that ends in a run of its class (`let r =
a.over(i)`) is a step on the binding it declares or writes, as a fold is:
that binding's copy-back takes the run, so `a` stays a run too.

A declaration or a write may lean on another candidate of the same round
(`let w2 = w + g`, `acc = acc + w2 @ w`): while a round decides, the
lookahead answers a name with the round's own assumption
(`assumed_runs_`, read through `run_class_named`) wherever the name
occurs after that candidate's declaration, and each pass re-asks every
candidate's own declaration, so one that leaned on a candidate since
dropped drops with it. An operand that is itself an operator over another
run of the class (`w2 / k @ name`) is a run the spliced parameter takes
when every occurrence of `name` inside it is (`is_run_of_name`).
The candidates of the statement lists nested in the scope's later
statements (a loop body's `let d = v * DT`) join the round too, so a run a
nested `let` consumes is decided together with that `let`; a nested
candidate whose name also means another binding the round walks is left
for its own list's round. A
plain `let` is the degenerate single-assignment case: the walk refuses to
classify any write to it, so a later `v = …` — an ImmutableError today —
declines the binding and the ordinary path keeps the identical error.

One unclassified occurrence — an argument, a `println`, a comparison, a
captured closure, a shadowing redeclaration, an unsupported compound
operator — declines the WHOLE scope; `v` is an ordinary boxed local from
its declaration on, exactly as before this stage existed. There is no
partial state and no runtime decision: either every reference already
qualifies, or none of them get the treatment. In particular a bare
fold/negation over `v` classifies **only** where its consumer provably
takes a run — a write back into `v` itself, or a postfix chain ending in a
scalar, or — since §5.3.2's operand rule — an operator's own operand
inside a step that keeps *another* binding of the same class unboxed.
Anywhere else the run would reach code expecting a tagged Value, so the
occurrence declines the binding — §5.3.2's own escape list, one level up —
unless the place is one §5.3.4 reboxes at (`println(v + g)`, an array
element), where the run becomes an instance first.

That third context is what makes the bindings of one scope a *graph*
rather than a list. Whether `v` may be the operand in `p = p + v * DT`
depends on `p` being a run, and `p`'s own eligibility can depend on `v`
the same way, so no order settles them: deciding in declaration order
answers "no" to every pair that points forwards, which is the ordinary way
to write a physics step. They are settled together instead, as the
greatest fixed point — every candidate in the statement list starts
assumed eligible, any whose walk then fails is dropped, and the round
repeats until nothing changes. It terminates because the live set only
ever shrinks over a finite candidate list, and an assumption that does not
survive takes every occurrence that leaned on it down with it in the next
round, before a single one of those statements has compiled. A genuine
cycle (`v = v + w * DT` beside `w = w + v * DT`) is not a problem for the
greatest fixed point but the answer that survives it: both are runs, and
each one's consumer is the other's splice.

Two candidates sharing a name are not assumed — the walk cannot tell the
two bindings' occurrences apart, the same reason a shadow declines. And a
round answers for every candidate from its own start on, so the rest of
that list's compile loop must not ask again: a round starting later sees
fewer candidates, could answer one of them differently, and by then the
bindings that leaned on the first answer have compiled.

This is the same discipline §5.3.1/§5.3.2 use, widened from one expression
to a binding's lexical extent — `value_ref_ok` is a close structural
cousin of `receiver_refs_stay_unboxed` (§5.3.2's `self` safety net),
generalized from one fixed name per splice to any binding a scope has
proven unboxed. Two things follow from that:

- **A closure can never smuggle a live reference past the walk.** A nested
  `FUNCTION`/`CLASS_DECL`/`ENUM_DECL`/`MULTIFN_DECL` literal is skipped
  outright, the same way `receiver_refs_stay_unboxed` skips one for `self`
  — justified here by `info_->captured_locals`, checked once before the
  walk starts: if no literal in this function captures `v`'s name, nothing
  inside one can be a live reference to *this* binding (it either shadows
  it or never mentions it at all), so stepping in only risks misreading a
  shadow's own occurrences as ours.
- **The eligibility question for `v` itself as a fold's operand[0]
  cannot go through `chain_resolves_to_class`'s ordinary,
  `lookup()`-based IDENTIFIER case** — that case answers by reading
  `Binding::unboxed_class`, and the whole point of this walk is to decide
  whether that field ever gets set. `value_write_ok` asks the identical
  question name-based instead (`value_run_ok`), and only falls through
  to `chain_resolves_to_class`/`fold_resolves_to_class` for a shape that is
  provably *not* `v` reading itself (a fresh construction, or a chain
  rooted at some other, already-real binding): routing every
  fold RHS through the ordinary lookahead first would make `v = v + g * DT`
  decline unconditionally, since `v`'s binding cannot exist yet at the
  point that would have to answer for it.

**Ordering, not just circularity, matters too.** `@value class`
registration (`register_value_class_layout`) is a side effect of compiling the class
declaration itself, so this walk cannot run as one pass over a whole block
before any of it compiles the way `predeclare_forward_refs` does — a `let
mut v = C.new(...)` textually after its own class's declaration would ask
before that declaration ever ran. `precheck_value_bindings_at` is instead
called once per statement, interleaved with the same loop that compiles it
(`compile_block`, `compile_body_into`, the top-level script, a `for`
body), preserving the ordering guarantee §5.3.1/§5.3.2 get for free by
asking their own question lazily, inside `compile_expr`. A *round* opens
at the first statement that is a candidate and answers for every candidate
from there on whose class is registered by then; one whose class is
declared in between is not a candidate yet, nothing may assume it, and it
opens its own round when its declaration is reached (a round keeps the
answers of earlier rounds in the same pass rather than revisiting them).

Once a declaration passes, `Binding` itself carries the answer
(`unboxed_layout`/`unboxed_class`, set once and never revoked): a plain
identifier read (`compile_expr`'s `IDENTIFIER` case) returns the run
directly, the same unconditional way `self` does inside an inline frame;
`v.<field>`/`v.<method>(...)` splices through `try_inline_name_chain`,
the one path `self`'s own chain takes too (`self.len()` inside a member:
both names are a run already, `name_run`, and `chain_end` is asked
from index 1); and a reassignment (`compile_assignment`) or compound step
(`compile_compound_assign`) compiles its RHS through the same
fold/negation/chain machinery §5.3.2 already has
(`compile_unboxed_value_expr`, `try_inline_operator`), then copies the
result's fields into `v`'s permanent slots — the one copy this mechanism
ever pays, since every read in between (including `v`'s own reassignment
RHS) reaches those slots directly. `v`'s *declaration* pays no copy at
all: its fresh construction's own named run (already permanent —
`alloc_zeroed_run` uses `alloc_slot`, not a statement temp) simply becomes
the binding's home.

Measured (`tools/bench/value_inline.cul`'s `mut, reused` row against `mut,
boxed`, same arithmetic through a non-nameable construction): with §5.3.2's
operand rule holding for the other half of the step, neither of the two
allocations a boxed iteration pays happens, and what is left in the loop
body is the arithmetic. The `mut, compound` row is the same loop written
`v += …`, and matching `mut, reused` is its point.

`tools/bench/value_physics.cul` measures the loop all of this was for —
`v = v + g * DT; p = p + v * DT`, where every binding is some other
binding's operand, so nothing unboxes until the three are settled
together. Its `@value, boxed` row runs the identical loop with each vector
arriving through a call the compiler cannot see a construction behind, and
every row prints the checksum the hand-written floats do, which is the
oracle for the file.

### 5.3.4 Reboxing at a boundary

§5.3.3's rule is all-or-nothing: one occurrence of `v` that is not a
field/method chain, a run-native write, or an eligible operand forces the
*whole* binding boxed for its entire scope, even where every other
occurrence would have qualified. `takes_untyped(v)`, `[v, other]`, `arr[i]
= v` — an ordinary call argument, a container-literal element, a
container store — are exactly this shape: none of them understand a run,
but none of them need to, either, since the value they want is an
ordinary, frozen instance.

`Op::ValueBox` (`regs[a] = materialize regs[b..b+N)`, N from that site's
`Chunk::ValueBoxSpec`, built by the class object `regs[d]`) closes that
gap additively,
without touching §5.3.1–§5.3.3's decide-once machinery: `value_ref_ok`,
in addition to the shapes it already accepts, marks a **bare occurrence**
of `name` reached as a call argument, a container-literal element
(array/tuple/set/object), or the RHS of a container store (`arr[i] = v`,
`obj.prop = v`) as a materialization site — `value_boundary_ok`,
`Compiler::materialize_at_` — rather than declining. `compile_expr`'s
`IDENTIFIER` case, the same chokepoint that already returns a run
directly for `Binding::unboxed_class`, checks that mark first and calls
`materialize_run` instead: `culebra_runtime_materialize_value` builds a
fresh, frozen instance from the run's already-computed field values — no
`new`, no field-init, nothing to run — with the identical Shape a boxed
construction of the same class would resolve to, so the result is
structurally indistinguishable from one. The run's own slots are a
snapshot READ, not a consuming one: the binding keeps running afterward
exactly as before the call, since nothing about `v`'s own eligibility (or
its slots) changes.

An expression that consumes `name` as a run is a materialization site
too: an operator or negation over it (`send(v + g)`) and a method chain on
it that ends in a run (`send(v.rot(w))`). Compiled the ordinary way, the
dunder or method would be called on a boxed `v`, so `v` would have to be
boxed for its whole scope; marked, `compile_expr` builds the run a write
would take (`compile_unboxed_value_expr`) and reboxes that, once. The
splice computes what the call would and raises what it would, where it
would, as it does for a write. A statement of a scope and the value of a
`return` are boundaries as well, since both compile for their value
through `compile_expr`: a function whose last statement is `a + b` or `a`
keeps `a` a run and makes one instance, at the end. A spliced member's
body is walked without that rule, because its last statement is the
splice's, not `compile_expr`'s. A fold whose head is not a run of the
class (`2.0 * v`, through the reflected dunder) is not one of these
shapes and still declines.

The instance is built by its class object, `regs[d]`, exactly as one `new`
made is: `JitObject::cls` holds it, so a member that names its own class
reads it off a reboxed receiver the same way (`culebra_runtime_class_self`),
and the helper takes the instance meta from it (`class_meta_of`).
`value_class_object` reads the class where the run is. A run only exists
where a construction named its class, so the binding the declaration gave
the class to (`Binding::Known::value_class`) is in scope there, as the
declaration's own cell or as the capture a nested `fn` already holds for
the name; a stdlib module's class has no binding and is read from the
namespace of its name (`Op::NsGet`). Nothing extra is captured, and no run
is out of reach of its class, so every run can be reboxed.

That is what an assignment read for its value relies on. A declaration or
a write to an unboxed binding evaluates to the run, which is right for a
statement, whose value nobody reads. Where it ends a body whose value is
read, `compile_value_into` reboxes it, and the binding itself stays
unboxed. (A binding that an expression writes is never unboxed, so no
other reader of an assignment's value meets a run.) An `if`, `cond`,
`match` or `try` written as a statement has a value nobody reads either,
and so do its arms: `compile_unread` tells them, so a write that ends an
arm of `if p.y < 0.0 { ... }` in `tools/bench/vector_loop.cul`'s step
allocates nothing. `tests/resolve_shape_test.sh` holds both halves on the
bytecode.

`tests/test_value_materialize.cul` covers a class declared at this file's
own top level, locally inside the function using it, and in an *outer*
function read from one and two levels of nested `fn` — all materialize at
every boundary shape above, confirmed on the bytecode (`--vm-dump` showing
`ValueBox`, not just matching output).

### 5.3.5 Construction settles its layout before it runs

Everything above unboxes; this is about the boxed path being no slower
than it has to be, because most objects a program builds — a literal, a
class instance whose fields it keeps in an array — never qualify for a
run. Three things about such an object are known at the declaration and
stay known at runtime, so nothing re-derives them, by name, on every
construction.

**A literal's slots are indices.** `{class: 'V', x: a, y: b}` already
allocated its final Shape in one step (`ObjectNewShaped`), but then
stored each property through `object_set`, which found the slot by
scanning the Shape's names and re-derived the two name-keyed contract
checks (the well-known names, `__drop__`) from the key string. The key list
that built the Shape is the one that gives each key its index, so a
literal whose keys are all identifiers stores by index instead:
`SlotInit` carries the slot, the property's mutability and the two
answers (`culebra::prop_key_kind`) in one operand, and the runtime half
(`culebra_runtime_object_slot_init`) is the overwrite `object_set`'s
is_init path was, minus the lookup — a duplicate key still resolves to
its first occurrence and still overwrites last-wins.

**A class's declared fields are one layout.** `class C { x: Float; y:
Float }` does not open with one `ObjectSet` per field, each a shape
transition, on every `new`. A maximal run of fields that run no code (no
initializer, or a literal the declared type takes:
`culebra::field_runs_code`) is one `FieldsInit` over a
`Chunk::FieldLayoutSpec` — the names, what each starts as (its literal or
its type's zero), the registers of the constructor arguments that fill some
of them (`new(@x)`), and the Shape the site caches on its first execution:
the one the run transitions an instance to, whose ancestor `n` up is the
shape the instance must arrive with (none at all for a fresh instance). The
arguments go in by index once the layout is there, each checked against its
slot's declared type. A field whose initializer runs code keeps its own
store, in place, so declaration order and what an initializer sees of the
fields below it (`nil`, docs/language.md §10) are unchanged — preceded, when
its declared type is checked (a scalar, or a `FieldType::Named` annotation,
which the spec carries beside it), by a one-field `FieldsInit` of its own,
which is how that type reaches the slot its store then overwrites; an
instance arriving in any other state takes the per-field stores the runtime
keeps for it. A `String` is the one starting value in a spec that is an
address rather than a bit pattern, so `culebra build` re-emits it into the
module it writes: a pointer into the compiling process is a dead address in
the built binary's own run.

**A class meta answers its special methods from a table.** An operator
on an instance (`v + w`, `a == b`, `str(x)`) reaches the class's dunder
through `_lookup_special`. `build_class_meta` resolves the whole
`Special` set once — the operator dunders, `hash`/`cmp`/`eq`, `__str__`,
`__call__`, `__index__`/`__setindex__` — into a `JitSpecialTable` the meta
owns, and whether the class binds a `__drop__` (`methods_drop`), so neither a
dunder lookup nor a construction scans the method names. The instance side
keeps its precedence: a Shape records whether any of its names is a
special (`Shape::any_special`), and only an instance whose own Shape
carries one, or a dictionary-mode object, takes the name walk — so
`c.__add__ = f` on one instance shadows the class's. The same reasoning gives a member's own class name a plain slot
instead of a cell (`ClsSelf` into the frame, guarded by `UnboundErr` as
any lazy slot is) whenever no closure in the body captures it: a
`Name.new(...)` inside an operator body allocates no cell per call.

All three are decide-once, no-fallback shapes on the compile side, in the
sense §5.3.1 uses: the runtime never has to re-derive from the name what
the instruction already says, and both engines call the same helpers.
`tests/test_object_layout.cul` pins the observables each replaced lookup
decided.

**`==` has one rule and one function that answers it.** `__eq__` on
either side, then an `eq` both sides state, then structure:
`_culebra_value_equal`. The operator asks it, and so does everything else
that means "equal" — `contains`, `index_of`, a derived `cmp`, `chunk_by`'s
run boundaries — and so does the structural walk behind it, for each pair
of elements. That last part is what makes `[a] == [b]` follow from
`a == b`: Set members and Object keys (which go through `eq`) agree with
the containers holding them. Nothing
outside the walk may name it, and `check_value_equal_door.sh` holds that.
Two costs were kept off the programs that define no `eq`: a single
question decides whether an Object can run a user method for `==` at all
(the two slots of its class's special table, or its Shape's `any_special`
flag), and the containers a walk is inside of are retained lazily — each
level links its pair through the C stack (`JitEqWalk`), and they are
retained only when a user `__eq__` / `eq` is about to run, since that
method may drop the last reference to any of them. The walk itself goes by
index against both sizes, for the same reason.

**`<` has one rule and one function that answers it,** in the same shape.
It goes by what the left operand is — an Object answers with its `__lt__` /
`__le__`, then its `cmp`; two Tuples by their first pair that is not `==`;
everything else as a scalar: `_culebra_value_order`, taking the operator
as a parameter. The four operators ask it, and so does everything
else that means "ordered before" — `sort` / `sorted`, the keys of
`sort_by` / `sorted_by`, `min` / `max` and the keys of `min_by` / `max_by`,
the fields of a derived `cmp`, so a key or a field that is itself
Comparable orders as `<` on the same pair does. Nothing outside the rule may name its last step (`_culebra_scalar_order`),
and `check_value_order_door.sh` holds that. A Tuple's walk links through
the same `JitEqWalk` chain as `==`'s, so an element's `cmp` finds the
Tuples it came from retained. A sort lays keys that order without running
user code out as columns first (`_SortColumns`): a Tuple's parts side by
side, a `desc` as its column's direction, each pair still ordered by `<`.

**A class with no declaration still has a meta.** `Range`, the variants
the runtime returns from `try_recv` and `ws_receive`, and the C++ classes
a `wrap<T>` declaration binds are all values whose class was never
written in culebra, and each reaches one anyway: a meta per class held by
a per-`Runtime` table, pinned, because a table is a root the cycle
collector cannot see and the trial-deletion pass would otherwise find the
meta's count fully explained by the instances pointing at it. That is what
lets every question about identity — the name, `==`, an operator, a
class-typed parameter, multimethod scoring, trait conformance — read the
meta and nothing else. A wrapped class keeps two, an owning handle's and a
borrowing handle's, which differ in `__drop__` alone, and states on them what
is true of the class rather than of an instance: which C++ type it is,
that its instances cannot be sent to another isolate, and that they have
no fields to enumerate (so `keys()`, `size()`, spread, JSON and the
display show none of the bookkeeping that reaches the id table).

### 5.3.6 A field's value read as a run

Everything above unboxes values a local holds. A field holds a box, and a
read of one is a property read compiled for whatever the field may hold:
`b.vel = b.vel + g * k` on a `vel: V3` field reads the instance, calls
`__mul__` and `__add__` through the runtime and allocates twice, every
step. Nothing in the language says the field holds a `V3` of the
declaration in scope — it may hold nil, another class of the name, or an
instance a second compile of the declaration built — so the compiler does
not assume it. It checks it, per statement, and keeps the statement as
written for every case the check refuses.

**A statement in two versions.** An assignment whose right-hand side reads
`recv.field` where the receiver's declared class names the field's class
(`b: Body` and `vel: V3`, or a member's own `@vel`), and that class lays
out flat, compiles twice. A guard comes first, one per such field: `PropPeek`
reads the field as an own data property and nothing else — no getter,
proto, trait default or error — then `DeclMatch` checks that the instance
was built by the one declaration the name resolves to where the statement
is (resolve.h, not a binding in scope: a function need not name `Quat` to
read a `Quat` field) and holds its fields, and `ValueUnbox` copies them
into a run. The
version after the guard reads each field as that run, through the same
splice machinery a local's run goes through (`field_runs_`, which
`chain_resolves_to_class`, `try_inline_value_chain` and
`try_inline_name_chain` answer from). The version every failed check jumps
to is the statement as written. Which version ran is invisible:
the two compute the same values and raise the same errors at the same
positions. The runs the guard and the versions lay out are the statement's
own, and a scope around them gives their slots back where it ends.

A declaration's identity is an id each compiled program gives it on first
use (`culebra_runtime_class_decl_id`, from a process-wide counter, into the
executor's `VmProgram::class_decls` or a lowered module's
`__vm_class_decl.<k>`): every meta its `ClassMeta` builds carries it
(`JitSpecialTable::class_decl`), and a send carries it to the meta the
receiver rebuilds. Every run of one declaration has the same id, which is
what lets the guard pass an instance a class declared in a function built
on an earlier call. A declaration compiled again — in another REPL input,
another program, a baked stdlib module — has another id, and its instances
take the second version.

**Only a statement that runs no code of the program's.** The guard reads
every field before the statement starts; the statement as written reads
each one at its turn. They agree only while nothing between can write a
field, so the first version is compiled only when it would run nothing of
the program's own: splices whose arguments are runs a parameter takes or
numbers, arithmetic on numbers, a run's field reads, `Math` functions
(`pure_scalar`, `pure_run`, each argument bound as `splice_member_arg` binds
it, each member body walked with its parameters' kinds). An operand whose
read can run a getter keeps the statement in one version.

**Writes.** A write `recv.field = e` or `recv.field op= e` takes the first
version only when the new value is the field's own instance's arithmetic —
`e`'s run descends from `recv.field` through its own members (`run_lineage`)
— so its class is the instance's class. `ValueStore` ends that version: it
stores the run as PropSet stores a value, an instance of the class of the
instance the field held. When PropSet would only replace that instance — the
field's slot is a mutable one the site's cache knows, nothing but the field
and the statement's register holds the instance, and it has no `__drop__` — the
instance takes the new fields in place instead, and no instance is made.

**The locals around it.** A local the first version consumes as a run
(`g` in `b.vel + g * k`) is decided by §5.3.3's whole-scope walk, which
cannot see field runs on its own. It asks the same question the compile
asks (`rhs_plan`, `field_write_plan`, through `versioned_rhs_takes`): where
a statement will compile in two versions, the local's uses in it are the
first version's, and each bare read of it is marked to be reboxed in the
second (`materialize_at_`), where compile_expr meets it. The two questions
are one function each, so they answer alike; were the round's assumptions
to drop a candidate the answer leaned on, the marks still keep the run from
escaping. A `let` of a number counts as one from its declaration
(`number_let`), whether or not it has compiled when a round asks.

`tests/test_value_field_runs.cul` holds what a program sees;
`tests/resolve_shape_test.sh` holds the guard, the store, and the first
version calling nothing.

### 5.4 Built-in methods are a table

The value-type methods (`'ab'.upper()`, `xs.map(f)`, `it.count()`, …)
are driven by one table, `bmeth_specs()`: one `BMethSpec` row per
`(name, argc)` with a receiver tag mask, per-argument declared types,
the optional trailing parameter's default, an optional keyword-only
parameter, and an id. The compiler reads the receiver check and the
parameter checks out of the row (`MethGate` → `ChkParam` → `BMeth`), and
the executor and the lowering switch on the id. `BMeth` names the row:
the built-in reads the row's arguments with the defaults filled in,
while a receiver's own method of the same name gets only the `argc` the
call wrote. Which receiver resolves
a name at which arity decides between an `ArityError` and a method miss,
so **a spec's receiver mask must equal the set of receivers that resolve
that name at that arity** — everything outside the mask is answered as a
miss. Higher-order forms (`map`, `filter`, `sorted(by:)`, …) type-check
their callback parameter first, as the binder walks parameters in
order.

The namespace functions have the same shape one level up. A direct
`Math.f(args)` — the namespace identifier unshadowed, no keyword, a
positional count the canonical signature admits — compiles to `NsCall`
over an id from `nsfn_specs()` instead of `NsGet` + `PropRaw` +
`CallM`, and both engines reach the helper the namespace closure's
adapter would have through one dispatch (`culebra_runtime_ns_call`), with
the call's own position for the helper's errors. The row carries only the name and the id: arity and the
declared parameter types are read from `canon_sigs_table.h`, and a typed
parameter is checked at its argument with `ChkTypeAt` after the whole
list ran, which is the closure trampoline's order. The lowering inlines
the Float family (`sqrt`, `sin`, `exp`, …, `abs`, `atan2`) behind a
numeric tag test — the very CORE-MATH function the helper calls
(`base/core_math.h`; `sqrt` alone is the LLVM intrinsic, IEEE sqrt being
correctly rounded already) — so a known tag folds the dispatch away and
leaves the call. `min`, `max`, `clamp` and `f32` have arms too, both-Long and
any-Float, spelling out the helper's rule (`reduce_min_max`, `clamp`,
`scalar_bytes::round_f32`) as compares and selects; `tests/test_math_inline_arms.cul`
pins them to the helper bit for bit through operands whose tags the
emitter cannot see. Every other spelling (`Math?.f`, `let m = Math`,
`Math.f` as a value, a keyword) keeps the generic route and its
diagnostics.

#### A declared field's type, and what a read does with it

A class's declared field types are checked on every write
(`docs/language.md` §10), so the type is an answer rather than a guess. A
*scalar* one — `Float`, `Long`, `Bool` — answers with one tag; every other
checked annotation is `FieldType::Named`, its slot carrying the annotation
(`culebra::TypeAnnotation`) the write is checked against, which answers
no one tag and so gives a read nothing to compile against — but it names
the class whose own fields the NEXT step reads (`field_class_in`),
so `s.pos.x` is as typed as `let p = s.pos; p.x`.
`Op::PropVal` carries it in `d`: the compiler fills it when the receiver
is a name whose declared class declares that field with a scalar type —
a parameter or a local whose annotation names the class, `self` inside
that class's own members, or the next step of a chain through a
class-typed field (`Compiler::declared_read_tag`,
`culebra::class_fields_by_name`).
`Op::PropWr`, the read of `self.n += 1`, carries the same answer in its
`d` beside the const of its DOT position (`Chunk::PropWrOperand`).

What the lowering does with it is the whole point. The read produces the
slot's payload with the tag as a *constant*, so everything a tagged value
would have owed folds away at emission: the retain the read would have
made, the release at the end of the statement, and the tag tests in
whatever consumes it — `acc += p.x` becomes an `fadd` on a double phi.
Two reads and a multiply go from 8.2 to 3.6 ns, one read from 5.8 to 2.0.

The entry check tests the class a value *names*, and an Object may name
any class, so the emitted read compares the tag it was promised against
the one it got and calls a cold `[[noreturn]]` reject when they differ —
one predictable branch, 0.08 ns of the 2.0. The executor asks the same
question of the same instruction, so a forged receiver raises the same
`TypeError` on both lanes; `tests/test_typed_fields.cul` pins that,
along with `remove` refusing a checked field (a field that can vanish
would be no contract at all).

The entry check compares names, so what a reader takes from an annotation
is what the NAME promises, and more than one thing may carry a name: two
classes, or a class beside an enum, an enum variant or a trait, whose
instances and conformers pass the same check. The registry by name
(`culebra::class_fields_by_name`, read through `class_field_types_of` and
`class_field_classes_of`) therefore keeps, for each name, only the fields
every class registered under it declares alike, and nothing once something
that is not a class carries it (`culebra::register_class_fields`).
`Compiler::settle_class_names` registers a whole compile's declarations
before any chunk is emitted (`FnAnalysis::class_fields` by declaration, and
`FnAnalysis::enum_trait_decls`), so the answer does not depend on which
declaration is compiled first, or on whether the reader stands above the
class. A class's own members do not go through the name at all: `self`
reads by the declaration.

The stdlib's types have to reach every lane the same way. Its `@value`
classes are registered from their declarations, which a lane that calls a
baked entry still parses (`parse_baked_value_decls`). Its other types are
known by name only (`culebra::is_stdlib_type_name`: the classes of its
culebra-source modules, the built-in traits, the names natively built
objects carry such as `Range` and `Generator`, and `Any`): a program's
class of such a name, of an error kind's
(`culebra::is_error_kind_name`: a classless Object carrying the kind
answers to the name too, `tools/checks/check_error_kinds.sh` holding that
list to the kinds the sources raise), or of a primitive type's, promises
nothing through the name. `culebra_preamble_cc` holds the list to the sources in one
direction: it refuses to bake a module that declares a type the list lacks.

A registration only narrows a name's answer and is never taken back. The
registry outlives the compile, which is what lets a later REPL line read a
class an earlier one declared, and a second class of the name on a later
line narrows the name for every reader compiled after it. A reader compiled
before it keeps the answer it was given.

What a `@value` field may not name is a module's own matter: the names the
module gives to a class that is not `@value`, wherever in it. A stdlib value
class (`Vector2`, `Vector3`) is known by name, so lint takes it before the
module declaring it is parsed, but only for a name the module declares
nothing under. The compiler (`FnAnalysis::declared_types`, asked with
`Compiler::module_root_`) and lint read the module's names off the same
module root with the same walk (`culebra::collect_declared_type_names`), so
the two cannot disagree.

#### A parameter's declared type, kept rather than discarded

The same shape, one step earlier. A parameter's annotation is checked on
entry (`docs/language.md` §14) and the check then threw its answer away,
so the body went on asking. `Op::ArgTag` keeps it: the emitter places it
past the check *and* past the `JumpIfTag` branch that skips a check the tag
already satisfies, so both routes reach it, and the lowering stores the
tag back as a constant with the payload untouched. The executor reads
tags off values and has nothing to do — its arm is the assert that the
placement is right, which `just test-assert` runs the sweep against.

What the constant buys is one arm instead of a switch. A built-in method
name is shared across receiver types — `size` resolves on String, Array,
Object, Set and Tuple, so `emit_size_probe` emits five arms plus the join
they merge into, and every value live across that join stays live.
Substituting the tag collapses it to the arm the type names. Measured on
the `-O3` build, 3M iterations: `s.size()` on the parameter 4.28 → 1.31
ns, `n * 2 + 1` on a `Long` parameter 2.99 → 0.49 ns.

`Function` is excluded (a class with `__call__` satisfies it
structurally, so it names no single tag) and so is a `mut` parameter
(reassignment is not re-checked). `tools/checks/check_param_tag_fold.sh`
pins the fold in emitted IR and carries its own unannotated control, so
it cannot pass by measuring nothing.

Its limit: a *chain* folds only when its head's tag is known. `trim`
builds its result with `make_string`, so every built-in method's return
tag is in the lowering already, more precisely than `CanonSig` could say
it. When the head is unknown the first call carries a miss arm and its
result is a phi, and a phi of a constant and a non-constant is not a
constant, so `CanonSig::return_type` does not widen the fold and the head
is the only place it can be attacked.

### 5.5 Exceptions, `defer`, and unwinding

A `try` region is static: a scope entry in `Chunk::cleanups` with a
`handler` pc and a `caught_slot`. Every lexical scope, loop body, `try`
body, `match` arm and `if` / `cond` / `?:` arm records one `Cleanup`
entry as it closes (innermost-first order), with its slot range, its
`defer` mark slot if it declares defers, how many cells existed at that
point (`cells_before`), and its parent.

A throw at `pc` is torn down scope by scope:

1. the statement's in-flight temporaries (`chunk_unwind_temps_at(pc)`,
   above the floor a catching `try` establishes) are released;
2. for each enclosing scope, innermost outward: run its pending defers
   back to its mark, release its own slots newest-declaration-first
   (`release_order_by_rank`, the same order the normal exit uses),
   disposing a `for-in` iterator at its rung;
3. at a scope with a handler, `culebra_runtime_try_translate` classifies
   the exception: a Culebra error materializes as an error object and a
   user throw already carries a value — either lands in `caught_slot` and
   execution resumes at the handler; a foreign C++ exception keeps
   unwinding;
4. leaving the frame runs the frame's own defers, resolves the owned
   region once (`culebra_runtime_owned_scope_exit`) and uncounts the
   recursion depth.

What a step and a temp point release is a table the compiler makes once
the refcount elision is done (`rc_detail::plan_unwind`,
`Chunk::unwind_slots`, read through `chunk_unwind_run` and
`chunk_unwind_temps_at`): the scope's slots, or the point's
temporaries, less those no throw through it can find holding a
refcounted value. Releasing such a value is a no-op, and the elision's
forward walk (§5.2.1) knows where a slot can hold one: a throw at a pc
finds a slot as the instruction found it or as it left it, and a step
keeps a slot when some pc whose `Cleanup` chain passes through it can
find it refcounted there. The slots read as values (a for-in cursor
run, a defer mark, a caught slot), a library frame's call site and
every slot that is ever a cell are released whatever they hold — a
cell's pointer rides as a Long, and the nil an earlier release leaves
is what keeps a later step from reading a scalar as one. A statement
over field runs (§5.3.6) keeps its runs' Floats in a scope of its own,
which a throw passes without a release. The executor, the
lowering's pads and a generator's stack map read the one table, and
the assert lane checks it where the executor unwinds: a slot it leaves
out holds no refcounted value. A debug unit keeps every slot, since the
debugger can write a register of a frame below the top. `--vm-dump`
prints the table after each chunk's code.

The handler is the `catch` clauses, compiled as a `match` over
`caught_slot` — one arm head (`compile_arm_head`) serves both. A clause
that binds the payload whole (`catch e`, `catch _`) takes the slot's
reference; one that tests borrows it and releases it once the clause has
accepted. Where no clause takes everything, the handler opens with
`CaughtPos`, which notes how the value arrived before a guard can raise
and catch of its own — a user throw's position, or that the pad made the
value out of an engine error — and ends with `Rethrow`, which raises that
again (`culebra_runtime_rethrow_caught`). A user throw goes on as the
same value at its position. An engine error goes on as that error,
rebuilt from the Object this handler made: a boundary that tells a
`CulebraError` from a user throw sees what it would have seen without
the `catch`, and an interrupt is an interrupt again. The value's shape
does not decide this, since an error Object is also what `throw e` of a
caught error throws.

`defer` bodies are 0-arity closures pushed on the runtime's global LIFO
defer stack (`DeferPush`); marks are taken per frame and per scope
(`DeferMark`) and `DeferRunTo` runs back to one. A `try` ends its region
before the body's fall-through defer run, so a defer that throws at the
try body's normal exit escapes its own `catch`.

A defer that throws during step 2 replaces the exception in flight, and
the walk goes on from that scope with the replacement: `unwind` keeps it
as an `exception_ptr`, finishes the scope's releases and the enclosing
steps, and re-raises it at the frame's foot unless a handler on the way
took it. `defer_run_to` has already put the replacement in the carrier
(and ended the references of the payload it replaced), which is all a
handler reads. The one handler that does not look is the scope's own —
a `try` body's defers stay outside its `catch` on the throw exit as on
the normal one. Program exit releases
the top level's bindings without firing their `__drop__`
(`suppress_frame_drop`, `language.md` §17).

### 5.6 What the compiler rejects

The compiler throws `Unsupported` for a construct it cannot compile;
`compile_unit` turns that into a `VmError`. Inside a function literal the
rejection is caught by `compile_fn_chunk` and becomes a chunk whose whole
body raises it, so the module still compiles and only a call that
reaches the construct fails. The compiler's own rejections are a handful of
structural shapes — a frame past the slot limit, scopes nested too
deeply, `break` or `continue` outside a loop, a forward-reference
capture. Two more shapes never reach it: the parser rejects a binding
alternative inside an or-pattern and the effects lowering rejects a
`perform` in an effect body's `defer`, so every lane rejects them alike.

### 5.7 A generator keeps its frame

A function whose body yields (a `fn name`, a `fn` expression, a class
method, a trait's default method) reaches the compiler as it is written,
and its chunk is a generator (`Chunk::is_generator`): calling it runs
the prologue and returns an iterator, and the body runs in a frame that
leaves the stack at every `yield` and comes back at the next resume.

Two opcodes carry it. `GenStart` follows the prologue — parameters
bound, defaults evaluated, types checked, `RecEnter` run — so what the
prologue raises is raised by the call. `Yield a` suspends the frame,
`regs[a]`'s `+1` going to whoever resumed it; the `yield` expression
itself evaluates to nil. Both carry in `c` the chunk's number for that
suspension point, counted from 1 in instruction order: the state the
frame is in while it is suspended there, on every lane.

**Closing is a return.** A generator is closed when its iterator is
disposed, or dropped, while the frame is suspended. Each suspension
instruction names a register `b` that the resume sets: false to go on,
true to close. The compiler follows the instruction with `JumpIfFalse
b` over the exit a `return` written at that point compiles to — the
statement's temporaries in flight, every open scope's defers and
bindings innermost first, the frame's own defers, `Ret`
(`Compiler::emit_gen_suspend`). A close therefore runs the body's
`defer`s and releases its locals in the order a return does, by the
chunk's own instructions: no unwinder takes part, and the three lanes
share the one ladder. A throw out of the body is the other way a frame
ends, and it is an ordinary throw (§5.5): the body's defers run, its
bindings are released, and the generator is finished.

**The stack map.** What a suspended frame owns is what a throw at the
instruction after the suspension would release: the temporaries in
flight there, then what each enclosing scope's step releases up the
`Cleanup` chain (§5.5's table), each slot a cell or a value
(`chunk_gen_owned_slots`). `Chunk::gen_owned` holds that for every
suspension point — the number of points, where each record starts, then
the records (`JitGenPoint`): its flags, the three counts, the owned slots,
each `slot * 2 + is_cell`, the `for` cursors open there, and the slots
whose literal is being built, and last the slots the captures are bound to
(`_jit_gen_captures`). It is built in `compile_unit` after the elision
passes (§5.2.1), which move pcs and decide what owns a register. The collector reads a suspended
frame through it (`memory.md` §6.3).

`yield from e` has no instruction of its own: the compiler emits the walk
a `for` over `e` makes, with a `Yield` of each element where the body
would be (`Compiler::compile_yield_from`). It is the same cursor
(`ForSlot`), so a close at that suspension closes the iterator being
walked on the way out, as a `return` out of a `for` body does, and the
element's `+1` goes from the cursor straight to whoever resumed the
frame.

Two kinds of place still refuse a `yield` (`generator_rules.h`): a
`defer`, which a close would have to run and could not suspend again, and
what is not the body of a function or a method (the top level, a `|...|`
lambda, `new`, `__drop__`). A `yield` inside a `try` or `catch` is ordinary
code of the frame: the region is a pc range with a handler, which a
resume re-enters at the same pc, and a close leaves it as a `return`
does. A method that yields is compiled like any method, with the
receiver in its frame, and a `@value` method that yields is called
rather than spliced into its caller (`is_straightline_body`).

A body compiled as written binds names and runs statements as a plain
`fn` does, which §10.7 holds it to.

### 5.8 An effect body is such a frame

The body of an `effect fn` or a `handle` keeps its frame as a
generator's does: the same two instructions, the same stack map, the same
close. Calling it, where an effect body does, returns its *computation*,
the unstarted frame. The call carries a mark in its receiver
(`kJitEffStart`); without one, as from ordinary code, `GenStart` hands
the frame to `culebra_runtime_eff_enter`, which runs it to its end at
the call. So an effect fn is one chunk and one value however it is
called.

**What a suspension asks for** is the value it yields: a request, `[op,
args, at]`, for a `perform`, and the computation of the effect fn for a
call. The driver (`rt/eff.inc.h`, `_jit_eff_drive`) keeps the
computations suspended in one another in an Array, bottom first, and
steps the top one: a computation yielded is pushed, a frame that returns
is popped and its value sent to the one below, and a request goes to the
clause in reach.

**What answers it arrives where it stands.** A resume sends a value or a
throw (`JitGenSent`). The instruction's second half
(`culebra_runtime_gen_answer`) puts the value into `regs[a]`, or throws
there, so the body's `try`s, `defer`s and releases serve an effect fn's
throw, a clause's and an unhandled operation as they do a plain call's.
An abort is the same throw carrying a signal no `catch` takes
(`CulebraEffAbort`).

**Resuming twice copies the frames.** A continuation holds the stack as it
was suspended, and each call of it goes on with a copy (`JitEffFork`), a
computation of its own: the registers the stack map names, and a new cell
for each variable of the computation, shared by the copies of the closures
that reach it. A cell carries the number of the computation it is a
variable of (`JitCell::computation`), so a `handle` inside an effect body
leaves the variables around it to every fork. An Array, a Tuple or an
Object whose literal is still being built is copied as far as it is; the
stack map lists those (`Chunk::gen_filling`). A register that borrows a
capture's cell is no count of the frame's: the map lists them once for the
chunk, and the copy takes them from its own closure. An overloaded fn that
reaches no variable of the computation stays one value, so a clause one
fork declares after the suspension is added for all of them. A `for`'s
iterator is copied when the frame alone holds it and its values are all
its state (`_iter_is_its_values`); any other is shared, and its cursor's
`kForDisposed` is set in the copies, so no fork closes it.

A tail or an abort clause captures no continuation: it runs on the native
stack, above the suspended frames.

## 6. The executor

`vm::Exec` dispatches through a table of label addresses: every arm ends
with its own indirect jump to the next opcode's arm rather than returning
to one site a `switch` would share. A shared site sees every opcode the
program runs and learns none of them; a per-arm site sees what follows
THAT opcode, which is often one thing. The table is indexed by the opcode,
so its order is the `Op` enum's. An opcode added without a row does not
compile; a row in the WRONG place is not something the language can catch —
a label address is not a constant expression, so the table cannot name its
own indices — and where a permuted `kNames` prints a wrong name, a permuted
row runs a wrong instruction. `tools/checks/check_vm_dispatch_table.sh`
holds the order, against `kNames` as the one written-out ordering.

Each arm is a `do { … } while (0)`, which is what makes that a rename
rather than a rewrite: an arm's own `break` still leaves it, a nested
loop's still binds to the loop, and leaving an arm stays an ordinary
scope exit, so the destructors of anything the arm built still run. A
bare label-and-goto form does not have that property — a computed goto
out of a live scope skips them, which is a leak the switch never had.

`run_frame` allocates the frame's register window as a variable-length array on the machine stack
(sized from the chunk's `num_slots`, so a small function pays for a
small frame), binds the parameters, the receiver and the `fn` handle in
the prologue (`bind_params`), and enters `dispatch`. The window is on the
C++ stack for the collector's sake: the conservative scan finds every
register as a root without registration.

A call of the program's own code does not enter `run_frame` again, whether
the compiler resolved its callee (`Chunk::call_targets`) or the run finds
it: a method, a Function in a variable, the overload a dispatcher picks,
a constructor (`call_dynamic`). `dispatch` pushes the callee's frame — a `VmFrame`
record, its registers and its owned-stack marks — onto the Runtime's
`VmStack` and keeps running in the same loop (`enter_inline`); `Ret` pops
it and resumes the caller (`leave_inline`). That is Lua's shape: one C++
activation per entry from native code, however deep the culebra calls
below it, so a call costs no C++ prologue and no register window on the
machine stack, a throw crosses culebra frames without crossing C++ ones,
and the recursion limit is what the language says rather than what the
machine stack allows. The `VmStack` is heap memory the machine-stack scan
does not walk, so `Exec::prepare` installs `vm_stack_roots`: the
collector walks the stack frame by frame — each
record says how long its block is — and takes every register's payload
as a candidate root, the rule the machine-stack scan applies (a cell
slot's `JitCell` and a for-in cursor's closures ride tags that say
nothing about them).

These go through `run_frame` instead:

- a debug session's frames, whose stack `run_frame`'s guard keeps;
- a chunk larger than a segment;
- a call out of native code: a callback, an operator's method, a `new`
  body, which the instance's builder calls;
- a call with keyword arguments;
- a closure of another program (an earlier line of the REPL), and one that
  nothing but the call holds.

The loop runs on the instruction pointer alone and stores it into the
frame at every dispatch for the unwinder's sake; nothing reads it back
on the way, which keeps the pc off each instruction's critical path.

### 6.1 Closures and the trampoline

An executor closure is a real `JitClosure` whose `fn_ptr` is
`Exec::trampoline`. Every executor closure shares that one address, so
what says which chunk to interpret is the closure's `meta`: the
parameter metadata the keyword resolver reads is the first member of a
`VmChunkRef`, and the `VmFnDesc` (`{program, chunk}`) sits behind it.
Native code calls a VM function exactly as it calls a lowered one, and
whatever rebuilds a closure from its parts (the receiving side of an
isolate, the lazy-namespace registry) already copies `fn_ptr`, flags and
`meta`, which is all of it. The captures are the body's own and nothing
else, the same array a lowered closure has.

What a closure *is* takes no hook and no second entry point. That a body
is a getter is a property of the chunk, so `MakeClosure` reads it off it
(`chunk_closure_flags`) and passes it to the closure constructor, in both
lanes: the closure carries `JIT_CLOSURE_GETTER` from birth. A code
address could not answer it: one `fn_ptr` serves every interpreted chunk,
and a JIT arena freed with its `Runtime` is handed to the next. On the
closure, the answer also crosses an isolate boundary with the value it
describes.

The descriptor is immutable and belongs to the program, so it needs no
count and no owner per closure, and it rides in the closure's `meta`, not
in a cell (a cell shared by every closure of a chunk would be wrong:
closures of one program run on several isolates at once, and a
`JitCell`'s refcount is a plain `int64_t`). The two lanes therefore
allocate the same objects for a closure, `GC.stat().rc_objects` agrees,
and the refcount-lane difftest's allowlist is empty.

### 6.2 Throws

`run_frame` wraps `dispatch` in `catch (...)` and calls `unwind`, which
walks the tables of §5.5 and either resumes at a handler or re-raises
with the frame uncounted. The inline frames above it unwind in the same
handler, top first (`unwind_frames`), each popped as it goes. A `defer`
that throws while its scope unwinds replaces the exception in flight for
the frames below: `unwind_frames` recurses from inside its own
handler, so the replacement is what the next `run_frame` catch sees. Uncaught errors are formatted at the engine
boundary (`run_prepared`): a user `throw` becomes the same `uncaught: …`
line every lane prints, and a positionless `CulebraError` is backfilled
from the last published op position. An interrupt reaches neither: it is
a `culebra::Interrupted`, a type of its own deriving from nothing, so a
handler written to report errors cannot name a type that catches one. It
still reaches script code the same way — the pads classify through the
pending carrier (§5.5), never through the C++ type.

The user `throw` itself crosses C++ frames as a `culebra::CulebraException`,
which derives from nothing for the same reason: a handler written for a
library's failure (`catch (const std::exception&)`) cannot take a script's
value by accident. Native code that runs script code and ends its failure
itself goes through `culebra_runtime_call_from_host`, where a thrown value
becomes the structured error. What neither type can close is `catch (...)`,
so two ratchets read those: `check_interrupt_discipline.sh` on the files that
host a run, and `check_thrown_value_discipline.sh` on the whole tree. Each
holds a catch-all that does not re-throw to a note at the handler saying what
becomes of an interrupt, or of a thrown value, there.

An exception that is none of culebra's (a C++ exception a native lets out,
an `NSException`) is classified by no pad and re-raised by every
`run_frame`, so it travels to a root: `main`, the AOT bootstrap, an isolate's
or a `Parallel` worker's settle, any `SizedThread`'s body. Each runs its body
under `run_root` (`base/root_guard.h`), which names the exception on stderr
and aborts once the scopes on the way have run their defers. Without a
handler there, the executor's last re-raise went to `std::terminate` and the
JIT's fell off the end of its frame's cleanup pad. `check_root_guard.sh`
keeps every root on `run_root` and every other thread off culebra code.

A culebra-source module of the library raises an error with
`__raise(kind, message)`, a native that throws the `CulebraError` a native
module would, so that what the library raises is one thing whichever
language the module is written in. `check_error_kinds.sh` refuses library
source that throws one as an Object (the modules, the built-in traits'
defaults, the code the transforms write) or as a String (the modules).
`__raise_at` takes the position too, for an error that already has one:
Kauai raises what a song's own sound raised as it was built again, at the
same place, with the sound's name put before the message.

An error from inside the library reports at the user's call into it. The
compiler sets `kLibraryLineBit` on the line of every position it takes
from library source (the `<stdlib>` preamble, the `<builtin>` traits,
`culebra test`'s `<test>` ambient), so the mark rides every existing path
unchanged: chunk positions, lowered constants, published call sites,
argument positions, the carriers. A library function's prologue
snapshots the call site that entered it
(`PosSnap` into `Cleanup::site_slot`), and its frame step hands
`culebra_runtime_reanchor` that site: an error leaving the frame at no line
of the user's (still at a marked position, or at none) is replaced — as a
throwing `defer` replaces one — by the same error at the site, when the site
is the user's (an interrupt, which has no position, stays the interrupt); a marked site leaves it to the library frame that site belongs
to. The executor's `unwind` and the lowering's frame pad call the same helper
at the same step, and the helper reads only the carriers, so the JIT pad needs
no C++ re-inspection. A namespace's builder is entered by no call, so it takes
no site (`JitBorrowedCallSite(0, 0)`), and the executor's `NsGet` that ran it
re-anchors at its own position.

The published op position a positionless error is backfilled from is read
after the fact, at a catch pad (`culebra_runtime_try_translate`) or an engine
boundary, when the library frame that published it may long have returned;
those reads take a marked one as no position (`_jit_backfilled_op_pos`). An
error that leaves for a program or host with no library frame of its own to
move it (an isolate's `join()`, `culebra_runtime_call_from_host`) loses a mark
it still carries (`drop_library_pos`), and a mark that still reaches a
formatter prints as no position.

The snapshot is only as good as the call site it reads, and the runtime
enters closures on its own too: an operator's dunder, a key's `hash`/`eq`,
a getter, `__str__`, an iterator's `next`. Each such entry lends the
published op position as the call site (`JitBorrowedCallSite`, around every
`_culebra_invoke_method*` and the protocol invokes), and every door that can
reach one publishes its op first — the operator and subscript helpers from
their own `line`/`col`, a native's trampoline and the built-in-method arm
from the call, and `Disp`, a getter read and `ForNext` from the instruction.
A defer body or a `__drop__` lends no site: the library frame around it
re-anchors.

An error's trace (`e.trace`, the lines under an uncaught report) is read
off the stack when the error is made, and nothing is kept for it while code
runs: a call writes no record of who it is. A `CulebraError`'s constructor
and a user `throw` take it (`capture_error_trace`, rt's `_trace_capture`).
The executor's frames are on the heap with their pcs, and the innermost is
its Runtime's `VmStack::top`, which dispatch keeps as its `top`: each loop
(`run_frame`, a generator's resume) starts it at its base frame, which
holds the frame it replaced (`VmFrame::outer`, null for the outermost).
`Exec::trace_runs` walks from there, each frame at its pc, through `parent`
and, at a loop's base, `outer`. Compiled code's frames are on the machine
stack: the unwinder lists the return addresses, and each names its calls
through the line table the lowering wrote (`Lowering::TraceDebugInfo`): a
function per chunk of user code, named for the trace, each instruction at
its position.
Inlining keeps a callee's location under its call's, so a call the
optimizer folded away still shows. The JIT keeps each object it links, with
where the linker placed each piece of its code, and reads its DWARF at the
first error through that code (`jit/trace_dwarf.h`, `TraceCodeMap`): a
return address maps back to its own byte of the object, never through a
symbol, which a linker may drop while it keeps the code. A binary keeps no
line table to read, so `culebra build --error-trace` reads it into a table
linked beside the program (`build_trace_object`); without the flag the
lowering writes no line table, no table or reader is linked, and an error
has no trace. The table (`TraceTable`) has a row where a function's code
changes what a return address stands for. Rows are as many as the calls in
the code while what they say repeats, so each call is written once, with the
call it is inlined in, and a row is two LEB128 steps from the row before: to
its offset and to its call's number. Every 64th row starts a block with an
offset of its own, which a lookup finds by halves, so it decodes at most one
block however long the function.
The executor's walk and the line table read a chunk's code the same way
(`trace_scope_step`): a function's
frame counts from its `RecEnter` on (a default expression's bracket
included), so a prologue's checks show no frame of their own, and chunk 0
belongs to the module whose `ModuleEnter` came last, an op that runs no
code. A raise pays for the walk instead, which grows with the depth; the
first one through a JIT object's code also reads its line table. Each frame
names its file and function (`Chunk::trace_file`, `trace_function`, none for
library code), interned for the process (`TraceNames`), so a trace outlives
the program or isolate that made it. It rides the pending carrier to the
`catch` (`JitErrorTrace`, materialized as the Array on the first `e.trace`
read) or to the boundary that prints it. Each frame's position is where it
is (the call it is making), the innermost one's the error's own; a library
frame is skipped, and a `defer` body's (`Chunk::trace_continues`) stands in
for the frame it runs on top of (`TraceBuilder`). A rethrow keeps the trace
it was raised with: `Rethrow` reuses the pending one when the tag, value and
position are the thrown one's (a guard that threw and caught a value of its
own since has overwritten it, and the value goes on with no trace rather
than a wrong one), and an engine error's Object carries its trace back into
the `CulebraError` it rebuilds.

### 6.3 Safepoints

Loops emit `Safepoint`, which polls the process-wide wake flag (Ctrl-C
and per-isolate cancel) and throws `Interrupted`. On wasm the collector
runs from a separate poll in the dispatch macro, before every instruction
(§9): a threshold trip only sets a pending
flag, and the executor collects at the next instruction boundary, where
every live value of every frame sits in a register window the scan can
see — on the machine stack, or on the `VmStack` the roots hook covers.

### 6.4 Debug support

Compiled with `Debug::Step`, every statement of user source emits
`DbgStmt`, which calls the thread-local `DbgState::hook`; `run_frame`
pushes a `DbgFrame` (program, chunk, register window, pc) on entry and
pops it on every exit, and a tracking session takes no inline frames, so
every culebra frame has its `run_frame`. `Debug::Break` emits only what the `debugger`
statement needs. A plain run (`Debug::Off`) emits neither.

### 6.5 Generator frames

`GenStart` (§5.7) moves the frame off the stack. The register window
and the owned marks are copied into a `JitGenFrame` (`rt/gen.inc.h`),
the window is cleared — the values are the frame's now — and the
instruction leaves as a return does, its value the object the frame
hangs off, which is the iterator the program holds. The frame records
the program, the chunk and the pc to come back to.

`Exec::gen_resume` puts it back: a window on the machine stack, the
registers copied in and cleared in the frame, the marks copied in, the close flag
written to the suspension instruction's `b` register, and dispatch
entered at the saved pc. At a `Yield`, dispatch returns with the
yielded value and the registers go back to the frame. Three things
that are not in a register move with them:

- **Defers.** The defer stack is one LIFO per `Runtime` and its marks
  are heights. A suspending frame's pending defers are cut off the
  stack into the frame; a resume pushes them back and moves the
  defer-mark registers of the scopes open at the pc by the difference
  in height (`gen_rebase_defers`).
- **The recursion depth.** A resume counts as a frame and a yield
  uncounts it. The count is taken before anything moves, so a
  RecursionError at a resume leaves the frame suspended and whole.
- **The call site.** A library frame's published call site becomes
  that of whoever resumes it (`culebra_runtime_gen_resnap_site`).

The owned stack needs nothing: its marks are ids, not heights. In a
debug session the resumed window is pushed as a `DbgFrame` (§6.4), so
a stop inside the body shows the body above its resumer.

The iterator's methods (`iter`, `has_next`, `next`, `dispose`, and the
`__drop__` bound when the object goes out to the program) are natives on
one meta every generator shares (`_jit_gen_meta`), each reading its
frame from the receiver; `has_next()` resumes the body to pull one
value ahead. They are the same under `--jit` and in a built binary,
where only how a frame is resumed differs (§7.3).

## 7. The LLVM lowering

`vm::Lowering` (`jit/lowering.h`) lowers a `VmProgram` chunk by chunk:
each chunk becomes one LLVM function with the JitFn ABI, each register
an entry-block `alloca` that mem2reg promotes to SSA, each `Insn` a few
IR instructions or a call into the runtime. Where the executor calls a
helper, the lowering calls the corresponding emitter on `struct JIT`
(`emit_arith_step`, `emit_comparison_i1`, `value_to_bool`, the property
inline caches), so a construct's dispatch is defined once and consumed
twice.

Two entry points share the lowering: `run_program` builds a module,
optimizes it (`JIT::optimize_module`, the `-O2` default pipeline) and
hands it to ORC through `JIT::exec` — the isolate-join and
teardown-collect guards and the uncaught-error conversion live there;
`build_object` emits a `TargetMachine` object file plus a C `main` that
hands `__culebra_main` to `culebra_aot_bootstrap` in `libculebra_rt.a`
(`deployment.md` §1). The embedding names `deployment.md` publishes —
`JIT::run`, `JIT::run_modules`, `JIT::build_object` — are defined over
these.

Nothing host-side is registered for a lowered program: the parameter
metadata a keyword call resolves against is emitted as globals of the
module (`param_meta_global`, at the first `MakeClosure` site that needs
it, because `CreateGlobalString` needs an insertion block), which is
what makes the same lowering valid for an object file.

`--jit-faststart` skips the IR pipeline and takes the backend's fast
paths (`JIT::apply_fast_codegen`; the two levels move together), and
an object cache (`JIT::FileObjectCache`) keeps what was compiled: by
default under the `culebra` command (`JIT::cache_by_default`), only when
`CULEBRA_JIT_CACHE` is set in an embedding, and off under every recipe of
the justfile.
Two keys lead to an object, and each is made of exactly what the stage
it lets a run skip would have read:

| key | made of | a hit skips | holds for |
|---|---|---|---|
| source key (`source_key_for`) | the lowered module's bitcode, the optimization levels, this binary's path, size and time, and `backend_identity` (below) | the IR pipeline and the backend | the binary that wrote it |
| object key (`object_key_for`) | the optimized module's text, and `backend_identity`: the LLVM the binary carries, the host CPU, the settings of `kBackendKnobs` | the backend | any build that hands this module to this backend |

A large program is compiled as several objects side by side
(`JIT::split_into_parts`, `JIT::optimize_parts`), since the pipeline and
the backend take one thread per module. Past `kPartInstructions` per
part, up to `kMaxParts`, the functions are shared out: one and the
callees it calls directly that are under `kJoinCalleeInstructions` stay
together (the entry's calls aside), so the attributes the pipeline
infers for a small callee reach its callers' code, and the parts are
filled largest first. The bound is a balance, not an inlining limit: no
lowered function is inlined into another (Kauai's 665 direct calls
between functions survive `-O2`), and a small callee many functions call
joins them all, so 1,000 instead of 500 put 58% of Kauai in one part.
Each thread reads the one bitcode lazily into a context of its own, with
the bodies its part owns. A global is defined in the one part whose code
uses it, or else in part 0; constants are copied for folding; and only
what another part uses is exported, reached across parts with the
indirection a snapshot's reference takes (`refer_to_other_object`). The
split depends on the program alone, so the objects are the same on
every machine of a kind; `CULEBRA_JIT_PART_SIZE`, which
`tests/jit_parts_test.sh` sets to 1, is part of the source key. A
program in parts has one object key per part: the source key lists them
all, a hit needs every one, and the object keys let an unchanged part
skip the backend. The lowered module is freed before the parts are
compiled. Its memory goes back to the OS then (`os_release_free_heap`),
and what finished parts freed goes back each time another `threads` of
them are done: a thread allocates from an arena of its own, so the pages
free in another would only add to the peak. A top level past
`kMaxReoptimizedBlocks` has a part of its own beside these, in a program
of any size (below). `--emit-llvm` and
`--jit-faststart` compile the module whole.

`culebra build` splits a program by the same rule at every `-O` level, one
object per part, and the system linker joins them (`JIT::ObjectLink::linked`,
below). On an M1 Pro a 18,000-line program builds in 36 s instead of 109 and
at half the peak memory, and the binary runs at the same speed. Under
`--error-trace` each object has an array of its own functions' addresses, and
one table is read off all the objects' line tables (`trace_dwarf::trace_table`).
It stays one object for an embedder's `JIT::build_object`, which writes the one
file it is given.

The baked preamble splits the same way where CMakeLists.txt declares a
module's part count (`_baked_parts_<Name>`), one object per part, since
a module's single-threaded bake is the build's tail: Kauai's took 46 s
whole and 13 s in eight parts, and the optimized code differs by 264 of
737,000 instructions (attributes and arguments a call across parts
cannot see). Its parts are linked by the system linker into the driver
and `libculebra_rt.a` instead of loaded by ORC (`JIT::ObjectLink`): a
symbol one part exports is hidden and referenced directly, under
`<entry>.<name>` so two modules' parts cannot collide in one image, and
the `.` keeps it off the export lists, which match `culebra_*`.
`tools/checks/check_baked_preamble.sh` builds and runs a program naming
two such modules and asserts the driver exports none of their symbols.

`run_program` asks by the source key once the module is lowered
(`JIT::cached_objects`); a hit links the stored objects and drops the
module unread. On a miss it runs the pipeline and asks again by the
object key (`JIT::keyed_object`), which also records the object key
under the source key and names the module by it — the name the compile
layer stores the object under, should the backend have to run. The
source key takes the lowered module and not the list of what went into
it, so an input of the lowering (a source, `--debug`, an environment
variable) cannot be left out. A change
to the lowering, the runtime or the pipeline needs no part in the object
key: whatever it changed is in the module's text. What the text cannot
show is the backend itself, which is why its identity is spelled out —
the LLVM by CMake's stamp of the libraries it linked
(`CULEBRA_LLVM_BUILD_ID`; a package snapshot replaces them under one
version string), and the backend's settings by the same table
`tune_backend` applies them from. An entry is written beside its name
and renamed into place, and a hit touches it, so eviction takes the
entries longest unread: after a miss, the cache is trimmed to
`CULEBRA_JIT_CACHE_MAX_MB`, counted in disk blocks. An edited program or
a rebuilt binary never asks for its old entries again, so one unread for
five days goes regardless, as Go's build cache drops what no build used
for five days. The
trim stats every entry, so, again as Go's cache does, a stamp in the
directory lets it run at most once in ten minutes among all the
processes sharing it; the gate's, walking 135k entries after each
compile, spent more time there than compiling.
`tests/jit_cache_test.sh` holds a hit by either
key to the run a cold start gives, across two binaries. Neither
faststart nor the cache is what makes a cold `--jit` start-up cheap:
the stdlib modules a program names, and the built-in traits every
program registers, are not in the module at all (§2, the baked
preamble), so what gets lowered is the user's code. That is most of the
distance — `let x = 1` lowers 21 lines of IR at the default `-O2`
(`--jit --emit-llvm`).
`Lowering::build_preamble_object` is the same lowering
under a per-module entry name, run by `culebra_preamble_cc` at build;
`lower_program` opens `__culebra_main` with a call to each baked entry
the program names, and the lane's link supplies the symbol — the JIT
defines it from the driver's table (`JIT::define_baked_preambles`), the
built binary pulls the archive member.

What the rest of a start-up costs is read with `CULEBRA_JIT_TIME_PASSES`:
the four phases (lower, optimize, codegen, run) and LLVM's own per-pass
report for the IR pipeline and the backend. With a cache, `key` is the
making of the source key. A program in parts is timed
one part at a time, and reports `split`, then `optimize` for the
pipeline and the backend of all its parts. A cache hit reports
`cached` — in place of `optimize` when the source key answered, after it
when the object key did (a program in parts reports it in place of
`optimize` either way, and only when every part hit) — and `codegen` is
then the objects' link.
Execution is a few
milliseconds on any file of `tests/`; the backend is the larger half of
the rest, and a flat script — one function, its top-level slots and the
thread-state pointer live across all of it — spends most of that
in the register coalescer, joining every call site's copy of those
against the whole interval. `JIT::tune_backend` bounds that with LLVM's
`large-interval-freq-threshold` (16; LLVM's default is 256); the throughput rows of
`tools/bench/` do not move, since a hot loop's own copies are joined
first. The bound is sensitive to the shape of the refcount guards:
folding the sentinel tags under `& 31` in `emit_tag_is_refcounted` would
save two instructions per site and give a 5% smaller module, but takes
the same file's coalescer from 1.2 s to 9.2 s, so the range test stays.

A long function is the other way a start-up goes. Every statement lowers to
dozens of blocks (its unwind and release paths), and several passes on both
sides of the pipeline — CorrelatedValuePropagation, InstCombine, the
coalescer, the greedy allocator, the control-flow optimizer — grow faster
than the function does: a 277-line function of 13,500 blocks took 13 s, and
one of 48,000 blocks 74 s. So before the pipeline, `run_program` has
`JIT::cut_big_functions` mark a function past `kMaxOptimizedBlocks` (4096)
`optnone` + `noinline`, clang's own per-function `-O0`: the IR passes skip
it through `OptNoneInstrumentation`, which `optimize_module` registers for
that reason, and the backend selects its instructions with FastISel, though
the register allocator is the module's, the greedy one. The rest of the
module is optimized as before. The count is of the blocks that can run:
those nothing reaches, such as code the lowering emits after a `return`, are
removed first. The 277-line function starts in 2.5 s and runs about 40%
slower than at `-O2`. Float arithmetic loses more, as past the cut it also
goes without the arith runs' copies (below): the flight model's contact
routine, 5,379 blocks, takes 4.6 µs a call against 1.4 µs optimized.
`DropSettledRefcounts` is a required pass, so it still runs there. The baked
preamble keeps the whole pipeline for every function: it pays the compile
once, at build, and the stdlib holds functions past the cut (kauai's parser,
synth's `lower`). `tests/jit_big_function_test.sh` reads the cut off the IR.

`culebra build` keeps it for every function too, but for a top level past
`kMaxReoptimizedBlocks` (16,384 blocks), which `JIT::cut_big_top_level`
leaves at -O0 there and under `--jit` alike. One function holds every
module's top level, and SROA walks its blocks again for each variable: that
of a 3D game, 14,000 variables in 256,000 blocks, spent 15 of the build's 20
minutes there. It goes to the fast backend, in a part of its own in a program
of any size (`JIT::compiles_fast`), because the greedy register allocator
grows faster than the function does: it took 4 minutes of that build, which
now takes 90 to 114 s, and some 80 s of a `--jit` start-up, against 12 s with
the fast one (M1 Pro). A loop written straight in such a top level takes about
twice as long, and its frame is larger (1.1 MB in the game, of a main thread's
8) and keeps more of what it dropped (`memory.md` §6.2). That frame is why no
other function takes the fast backend: one that recurses would run out of
stack before the recursion limit. The part holds nothing else because the fast
allocator is unsound for a pad the optimizer has run on (`apply_fast_codegen`
says why).

Size cannot tell a function the program calls every step from one it
runs once (a constructor, the top level), so a function past the cut is
optimized again once the program has called it often, the way JVMs, .NET
and V8 decide which code is worth its compile. Every use of it (a direct
call, the code its closures carry, its own recursion) goes through
`<f>.entry`, which tail-calls whatever `<f>.code` points at
(`JIT::reach_through_code_pointer`). Before the cut,
`JIT::snapshot_for_reoptimizing` writes in bitcode the function as
lowered, named `<f>.opt`, with available_externally copies of what it
reaches by direct calls and of the constants it reads, so that its
pipeline inlines and folds what the whole program's would. Every other
reference declares the program's own symbol, which the snapshot makes
external before the program's pipeline can change it; a constant whose
address means nothing is copied instead, so the program can still merge
it with its duplicates. The -O0 body counts its calls down from what the
host stores in `<f>.calls` once the module is linked (`JIT::count_calls`,
at the end of the entry block, which keeps its allocas static), and the
call that reaches zero hands the function to the run's
`JIT::Reoptimizer`. That compiles the snapshot at the program's level into
the same LLJIT and stores the code in `<f>.code`; frames already in the
-O0 code finish there. The object cache keeps the snapshots beside the
object of the run that took them, so a source-key hit, which links that
object and drops the module it lowered, optimizes again from the
snapshots whose names are the object's. The object a snapshot compiles to
is cached under the same two keys as the program's, the snapshot standing for the lowered module. The IR does not depend on the
settings, so a cached object serves any of them:
`CULEBRA_JIT_REOPTIMIZE_CALLS` is the count (100), and
`CULEBRA_JIT_REOPTIMIZE` where the compile runs. By default it runs on a
thread of its own while the program goes on; `wait` runs it on the
thread whose call reached the count, so the next call is optimized,
which is what a benchmark and a test want; `off` never runs it. A run
that ends first, by returning or by `Sys.exit` (which does not unwind,
so a hook it runs first stops the compile), drops what is queued and
cancels the compile under way, skipping every optional pass left; a
backend already begun runs to its end. A function past
`kMaxReoptimizedBlocks` (16,384) stays at -O0. A generator body,
entered again at each resume, keeps the code it started with, and a
function the program enters once, such as the top level, never reaches
its count. Optimized again, the flight model's ground step takes 3.6 µs
against 6.7 µs at -O0 and 3.7 µs built ahead of time (x86-64,
`just build`); the compile takes 4.4 s, and the cut with its snapshots
0.1 s of a start-up of 8 s (`[jit-time] reopt` and `cut`).

What a long function's blocks are made of is read with
`CULEBRA_JIT_BLOCK_STATS=<n>`: for each function the lowering produces
with at least n blocks, two tables on stderr. The first counts its blocks
by what made them — the bytecode instruction whose lowering created the
block, or the prologue, the jump targets and the unwind pads — with how
many of that instruction were lowered and the block names under each; the
second counts its blocks and their instructions by block name. It reads
the IR as lowered, before the
pipeline, which is what `--jit -O0 --emit-llvm` prints. The unwind pads
made nearly a quarter of the 277-line function's blocks, and 52 to 76% of
the largest function of mini-culebra, mini-js and mini-lua
(`examples/languages/`).

One pass of that pipeline is the lowering's own. The four refcount
helpers each open with a guard — the value pair against
`_is_refcounted_value_tag` and a null payload, the cell pair against a
null cell — so a call that reaches one with constants satisfying it does
nothing. LLVM cannot see that, because in the emitted module the runtime
is an opaque declaration. And the constants are mostly the optimizer's
own doing rather than the emitter's: at `-O0` a whole test file emits
none, because the tag is still a load out of a register slot; what the
pipeline settles is the `Long` SROA promoted out of that slot, the
`TAG_NO_SELF` receiver a plain call passes, the null cell of a capture
that turned out to be direct. So `JIT::DropSettledRefcounts` drops them
inside the pipeline — LLVM's ARC optimizer in miniature — after each
`InstCombine`, and once more at the end, because loop peeling and the
vectorizers settle tags no peephole round sees. Only the code goes away:
what the calls would have done is nothing, on every lane. Nothing else
would notice if the peephole stopped firing, so `optimize_module`
asserts that none survive (§10.2).

That covers the tags a constant settles. The tags that stay a run-time
question are the common case on the frame path — a released parameter, a
receiver, a slot a scope tears down — and each of those would be a call
into the opaque helper to be told the value owns nothing. So the release
emitter (`emit_value_release`) opens with the helper's own test in
IR: the refcounted tags all fit a 32-bit mask, so membership is one shift
out of it, and the call sits behind it. The helper keeps its copy of the
test — this is a fast path, not the contract — and a tag the emitter
already knows is answered where it stands, so a settled release emits no
branch at all rather than one for the peephole above to fold.

That branch is IR at every release site, which is the cost side: on
`tests/test_core.cul` the optimized module grows by about a third and
`--jit` takes half again as long to reach the first instruction. The
executor lowers nothing, so what pays it is `--jit` and `culebra build` —
the two lanes chosen for throughput.

A function past the cut does not pay it in its cleanup pads. A pad
releases its scope's slots, and a statement's temporaries at each
throw site that abandons them, so most of a long function's release sites
are on a throw's path, where the test buys nothing and costs two blocks
apiece. The emitter marks a pad's test (`culebra.pad_release_test`), and
once the cut is decided `JIT::settle_pad_release_tests` turns each marked
test of a function past it into the helper call alone. `optimize_module`
drops the marks left, so an optimized function — under `--jit`, in the
baked preamble, under `culebra build` — reaches the pipeline as it did
before. An optimized function keeps the test because taking it out
of every pad left the loop bodies' IR as it was, but the greedy allocator
spilled more at their heads: the scalars row of
`tools/bench/value_physics.cul` went from 12.0 to 17.0 ns/op. Past the
cut, the 277-line function reaches the backend with 10,300 blocks instead
of 12,700, and the largest function of mini-culebra, mini-js and mini-lua
with 36 to 56% fewer. Loading the 277-line function's module takes 2.65 s
of optimize and codegen instead of 2.82, and mini-culebra's 40 s instead
of 48.

A statement's temporaries are the exception: their rungs (`vm.temps.rel*`)
call the helper alone in every function, optimized or not. The ladders are
shared across throw sites, so the test made two blocks per rung and the phis
that join them; dropping it from the temporaries only shortens
`dev/look.cul`'s `--jit` translation from 108 s to 98 s, and the
`value_physics.cul` and `vector_loop.cul` rows do not move (the scope pads
keep their test, which is what the scalars row above depends on).

A property read as a value (`PropVal` with no declared type,
`JIT::emit_property_value`) has the shape of the read programs make
most: an own field of an Object whose shape the site's cache knows is
read and retained inline, and everything else — a Function to bind or a
getter to fire, a field on the proto, a cache miss, a non-Object — is one
call to `culebra_runtime_prop_value`, which is the executor's `PropVal`:
`prop_get`, which refreshes the cache, then `bind_method_value`.
`emit_property_get` keeps its inline proto arm for the method read a call
makes (`MethGate`); a value read that finds a Function there binds it in
the helper anyway. A read the compiler typed from a declared field is the
verified view itself, a scalar with nothing to bind or retain, as in the
executor. The 277-line function went from 13,500 blocks to 12,700, its
module loads in 2.9 s instead of 3.3, and its step, unoptimized, went from
8.3 to 6.7 µs in the air and from 15.0 to 13.6 µs on the ground. No row of
`tools/bench/ops.cul` went up; the getter row went from 25 to 17 ns.

The pipeline's other own pass is about how a Float travels. A `Value`
keeps one in the `i64` payload, so the phi a loop carries it in is an
`i64` whose incoming edges are `bitcast double` and whose uses bitcast it
straight back — and on a machine with separate integer and float
registers that is a register move each way, per iteration, on the loop's
critical path. `InstCombine` has this fold, but takes it only when every
incoming is a bitcast with no other user, and here the same bitcast
feeds a second phi (the statement temp holding the value for its
release), so it declines on the loops that would gain most.
`JIT::PromoteFloatPhis` takes it per connected web of phis instead, with
constants and poison allowed on the way in, and pays a bitcast back at
any use that is not itself a bitcast to double — the boundary LLVM's own
fold leaves behind, which in these shapes sits on the unwind path. It
runs last, after the loop passes have settled the phis, and only where
at least as many bitcasts go as come — weighed by where each one sits,
since the block frequencies say a loop body's bitcast is paid every
iteration and an unwind path's may never be paid at all. Counting them
one apiece declined on the plainest shape there is: a `while` in a
function carrying a single Float, whose two cold uses (the return store
and an unwind release) outvoted the loop's own, leaving that loop four
times slower than the same loop written with `for`. What makes it sound is the
incoming test alone: every edge already carries a double, or a constant
reinterpreted bit for bit as one, so the phis change type and no value
does — a payload read as an integer or a pointer anywhere keeps its
`i64` phi. `optimize_module` asserts the module still verifies
afterwards, and `tools/checks/check_float_carry.sh` pins the result in
the emitted IR, since nothing else would notice the pass going quiet
(§10.2).

Arithmetic on a value whose tag no compiler can know, one read from a
field, an array or an untyped parameter, tests both operands and merges
the integer arm, the double arm and the helper call into one phi; the
tag is lost at that merge, so the next operator tests again. The
lowering takes such stretches whole instead. `Lowering::arith_runs`
finds two or more operators in one block, with copies, releases and
number constants allowed between them (a call or a property read ends
the stretch; a typed op, §5.2.1, sits in one without counting, as it has
no tests to fold), and the lowering emits each stretch twice behind one guard
on its inputs, the slots it reads as operands before writing them: the
code as it would be anyway, and the same code again where every input
holds a Float. The two copies are the same per-instruction emission, so
results, errors and their order cannot differ; under the guard, with no
path back to a merge that forgets it, the pipeline folds every
operator's tests and leaves bare double arithmetic. No jump lands inside
a stretch, so the walk simply rewinds over it, the plain copy first so
that its blocks and landing pads come out exactly where they would
without the copy. Only a pipeline folds the second copy, so a lowering
without one (`-O0`, `--jit-faststart`) makes none
(`lower_program`'s `optimized`). The block cut counts a function without
its copies (`JIT::arith_versions`), so the copies alone never take a
function past it: under the cut the function keeps them, and past it they
are taken back out (`JIT::drop_float_copies`). Twenty Float operators per call
went from 42.7 to 16.0 ns on fields and from 36.8 to 13.8 ns on untyped
parameters (x86-64, `just build`); the flight model's step went from 2.86
to 2.04 µs in the air and from 8.12 to 6.91 µs on the ground, where its
contact routine is past the cut (3.7 µs built ahead of time). Across
`tests/*.cul` the optimized IR grew 0.04% and the JIT's compile time
0.35%. `tools/checks/check_arith_runs.sh` pins the fold (§10.2).

One knob is turned on the backend itself. AArch64's early
if-conversion speculates a small `if` arm into `fcsel` whatever the
branch's odds, and an arm that assigns a loop-carried Float then puts
`fcmp` and `fcsel` on the loop's critical path: the scalars row of
`tools/bench/vector_loop.cul` paid a sixth of its step to that, while
the Vector2 row's arm was too big to convert and never did.
`JIT::tune_backend` turns the pass off from both target-init paths,
which is where x86 already stands. Only the JIT was paying it: it
compiles for the host CPU, while `culebra build` names no CPU and gets
a generic one the pass does not fire for, so the second call is there
to keep the lanes from diverging rather than to fix anything today.
The IR cannot show whether the option still holds, so
`tools/checks/check_early_ifcvt.sh` reads the JIT's object back
instead (§10.2).

### 7.1 Ownership in the lowering

The lowering's C++ holds every transient `+1` in `JIT::Owned`, a
move-only RAII handle that must be consumed exactly once; a value read
out of it is `Pinned` to the basic block it was consumed in; a call that
may throw is emitted as `invoke`, spilling the live handles into the
function's unwind-temp pool for the call's duration. `memory.md` §4 is the
full account. Cleanup pads are built by `JIT::CleanupPad`, whose
destructor emits the edge that continues the unwind, so a region cannot
be opened without being continued; only a handler prologue opens the
exception (`emit_handler_prologue`), and `tools/checks/check_eh_balance.sh`
verifies that over the emitted IR.

What a call takes or gives back through memory (its arguments, a result
returned through a pointer, a runtime helper's Values) crosses in one
area per function, `JIT::CallArea`, so a frame does not grow with its
calls. `with_call_area` fills the area, emits the call and clears what
it filled; `take_call_result` and `with_call_out_pair` read the result
slot and clear it (`open_call_result`, `close_call_result`). A clear is
one volatile 16-byte store of nil per Value at the slot's alignment, 8,
which the optimizer, where it runs, raises with the slot to 16
(`clear_values`): one store for a whole window would let SROA give the
pieces it splits off the vector's alignment, past the stack's 16. For
the exception edge, `emit_call` records at each landing pad what the
invokes that unwind to it had open (`note_call_area_unwind`), and
`settle_call_area`, at the end of `lower_chunk`, clears that first
thing in the pad, so the normal path pays nothing for it. The same
settle checks the rule on the lowered IR (`call_area::breaches`,
`include/jit/call_area_rule.h`), and `check_call_area_survivors` checks
the optimized module (`call_area::survivors`), when asserts are on or
`CULEBRA_JIT_CHECK_CALL_AREA` is set (§10.2). `memory.md` §6.2 has the
rule and what compiled frames still keep.

### 7.2 Unwind shape

The lowering mirrors the executor's tables (§5.5) block for block: one
cleanup pad per scope (`vm.scope.k`, the function frame included), each
continuing into its enclosing scope's. A throw lands on the innermost
scope's pad, which releases the scope's unwind run (§5.5) in reverse
declaration order. A pad is two blocks, its landing and its body
(`vm.scope.k.body`): the landing is where a throw from the scope's own
range arrives, and a scope nested in it goes on into the body by a
branch. A throw lands in a frame once, however deeply its scopes nest
(a `try` passing on an exception that is not culebra's adds one, the
rethrow that closes its classification), and leaves by one re-raise at
the frame's pad; a re-raise between the scopes of one frame would be a
fresh two-phase unwind each, stopping again in the same frame
(`check_eh_balance.sh` refuses one). Slots
start out nil, so releasing a binding that was never initialised does
nothing, and the pad needs no entry per binding.
The statement temporaries abandoned by a throw are the one place with a
shared descent chain: one pad per distinct set, sharing rungs
(`vm.temps.rel{N}`) by prefix, with a single branch at the foot
(`vm.temps.done`) into the scope's pad. A `try` scope's pad classifies
the exception after its releases (`emit_classify_tail`), the order the
executor uses.

A step's defer run is the one `invoke` inside a pad. Its unwind edge is a
relay (`emit_landingpad`'s `replaces` mode) that ends the exception the
region was carrying — opened and closed on the spot, which is what frees
it — stores the replacement in the region's slot and rejoins the step,
so the rest of the pad runs with it. A `try` scope reads a phi of
which edge it arrived by, and hands a replacement its own defers threw
on unclassified.

A value live into a landing pad must be spilled — the unwinder restores
callee-saved registers and nothing else — so a function with many
throwing calls pays register pressure at `-O2`: the bytecode register file
is promoted to SSA, which is also why the lowered code runs fast on loops.

Considered and not done: a pad outside every `try` of its frame could be
a `cleanup` landingpad that ends in `resume`, the clause Clang emits for
a destructor. Phase 1 would pass such a frame by, and a throw would take
about 24 + 6d lookups of unwind information at depth d instead of
26 + 8d. A `cleanup` runs only when phase 1 found a handler above it, so
every path from C++ into compiled code would have to end in a
`catch (...)`, not only the roots. The design for keeping that true by
construction: one typed gate at the five places where C++ calls compiled
code, compiled entry points held in an opaque handle so that a call
around the gate does not compile, and the barrier only at a thread's
outermost compiled entry, behind a thread-local flag. A barrier at every
C++-to-compiled crossing re-raises there, about 7 lookups a crossing,
which cancels the gain in a program whose callbacks run through the
library (`map`, a sort key). The larger cost left in a JIT throw is its
trace: `capture_error_trace` walks the whole stack with the unwinder,
since compiled code keeps no frame-pointer chain, about 22% of a throw
at depth 4. A frame-pointer walk where the ABI guarantees the chain
(macOS arm64) is the next candidate.

### 7.3 Generator bodies

A generator chunk (§5.7) is two LLVM functions. `__vm_fn_N`, the JitFn
its closure names, is a ramp: one call to `culebra_runtime_gen_ramp`,
which runs the body's prologue in registers on the ramp's own stack and,
when the body leaves at `GenStart`, moves them to a new frame and returns
the iterator. So the arguments are taken before anything is allocated, as
the executor takes them. `__vm_gen_N` is the chunk through the same `lower_chunk`,
with a seventh parameter that points at the frame's `JitGenRegs`. It
differs from a plain chunk in five places:

- a register is a GEP into the frame's register array instead of an
  `alloca`, and so are the owned marks, so nothing is copied at a
  suspension;
- the entry block ends in a `switch` on the frame's saved state, one
  case per suspension point, the default being the prologue;
- `GenStart` and `Yield` store the point's number and `ret`;
- the block a resume enters stores the recursion depth the pads
  restore to, adds the defer stack's displacement to the defer-mark
  slots of the cleanup chain at that pc (the chain is static per
  point), republishes a library frame's call site, writes the close
  flag to the `b` register and branches to the next instruction;
- a `for-in` cursor's six native fields live in the frame's scratch
  words, not in entry-block allocas.

Everything else the lowering keeps outside registers — the argument
slab, the unwind-temp pool, the exception slot — lives within one
instruction and stays an `alloca`. The cleanup pads are unchanged: a
close never reaches them (§5.7), and a throw out of the body uses them
as any function's does. The chunk's stack map goes to the ramp as a
private constant (`__vm_gen_owned_N`), a built binary having no
`Chunk` to ask.

A register reloaded from the frame after a resume has no known tag, so
a loop that follows a resume keeps the tag dispatch the same loop in a
plain function folds away: 30M Float steps between 300 yields ran in
0.55 s, the plain loop in 0.12 s (`just build`).

## 8. Sessions and hosts

The executor is the engine wherever a program's top-level bindings must
outlive the program that made them, or where compiling every body would
buy latency and nothing else. The lowering lane has no REPL, no debugger
and no unit-test host.

### 8.1 Sessions

`vm::ReplSession` (`vm.h`) owns a cell per top-level name, minted holding
the unbound sentinel and pinned as a GC root. A unit compiled with
`repl = true` (`compile_repl_line`, `compile_session_modules`) binds its
top-level names through `ReplCell` (load the session's cell for a name)
and `ReplBind` (declare/assign with the three mutability modes), so a
later input sees them and a closure built earlier sees what a later
input stores. `ReplCell` is re-emitted at each use rather than hoisted:
the binding is scope-wide, the instruction is not, and a name first
mentioned inside one `if` arm must still be loaded when a different arm
runs.

`vm::Session` (`vm/session.h`) adds what both session consumers need:
the retained programs (a closure reaches its bytecode through a
descriptor pointing into its program, so a program a session ran must
stay alive), the one-time built-in-traits prologue, and the **stdlib
delta** — a session sees one input at a time, so each input registers
only what no earlier input registered; registering a builder twice would
mint a second instance of a namespace. The selection runs over every
name the session's inputs have named so far, not over the input alone,
since a trait unit (§2) can be named a method per line.

A function literal in a session unit **captures the cell** for every name
it does not bind, rather than leaving the body to load it by name. A body
that loads a name by name does it on whatever thread runs it, and an
isolate or a `Parallel` worker has neither the session nor the `Runtime`
the cell was minted in — a closure crosses a thread boundary as
fn_ptr-plus-captures, no names (§3.4). The capture carries the binding's
`shadowed_builtin` flag with it, so a cell that is still unbound means
the stdlib global of that name, resolved on the thread that reads it; the
sendable encoding has a kind for that sentinel so such a capture can
cross at all. The cost is a capture per distinct free name, stdlib names
included — measured at ~30 ns per capture per closure instantiation.

Teardown runs the other way round from construction: a session's cells go
back before its retained programs and before the `Runtime`, because
releasing a cell can run Culebra code — a `__drop__` body — and that code
reaches its bytecode through a descriptor pointing into a program.
`release_all` drains its map rather than walking it, since a `__drop__` can
mint a cell behind the cursor.

The REPL (`cli/repl.h`) is one `Session` fed line by line, with the last
statement's value echoed from the session's result cell.

### 8.2 `culebra test`

The unit-test runner (`test_runner.h`) is engine-neutral above a small
`TestHost` interface — run a file, read a global, walk an Array or an
Object, call a function, describe the current throw — and `VmTestHost`
(`cli/test_engine.h`) answers it from a `Session` of its own. `test` and `parametrize` are Culebra source
(`src/preambles/test_ambient.cul`), so the registry the host reads back
is an ordinary Array the program built. Each file compiles as a session
unit, which is what lets the runner call back into it after it has
returned. Values cross the interface as indices into the host's own
store, released to a mark when the test that used them ends, so a
fixture's `__drop__` fires into the right test's captured output.

**A file is a program.** Each gets its own `Runtime` — where the
namespace caches and the class and overload registries live — its own
session and cells, its own entry script (`Sys.script`, and the directory
`Dir.embedded(...)` resolves against), and its own isolate-join guard; and
the runner runs that file's own tests while the scope is open rather than
loading every file first. Nothing a file writes at the top level reaches
the next one. A file may `import`: its module list runs as one session
unit, and `Session::run_modules` asks for the stdlib delta itself when
the list does not already carry a spliced preamble.

The check runs every `tests/*.cul` through the runner, asserting the exit
code and the file count — these files register no `test(...)`, so
`passed` says nothing about coverage. It is the only lane that exercises
session scoping over the suite; the symmetry sweep runs the same files as
scripts.

The doctest runner (`doctest_runner.h`) needs no session: it takes a
`BlockRunner` — `(name, code) → {ok, kind, message}` — and `main.cc`
supplies one per engine, giving every block a fresh `Runtime`.

### 8.3 The debugger

`cli/dap.h` keeps the DAP protocol, breakpoint tables, the pause/resume state
machine and output forwarding, and asks the engine six questions through
`DebugEngine` (`cli/debug_engine.h`): run, frames, variables, has_name,
evaluate, set_variable. `VmDebugEngine` compiles with `Debug::Step` and
answers from the chunks' tables: `slot_debug` live ranges say which names
a frame stopped at `pc` can see and where their values are (a slot alone
cannot — the same index is a temporary in one scope and a binding in the
next), and `DbgState::frames` is the call stack.

Every query runs *on the parked debuggee thread*, from inside the stop
hook: a frame's register window is that thread's machine stack, and the
`Runtime` and the collector are per-thread. `evaluate` and
`set_variable` compile the expression as a REPL line against the frame's
bindings (`vm/debug.h`), which is how `set_variable`'s `ImmutableError`
comes free.

### 8.4 Embedding

`vm::Embed` (`vm/embed.h`) is the C++ host API (`deployment.md` §2): a
session whose bindings outlive the scripts it runs, so a host can run
source and then read a global or call a function. `vm::Value` is the
owning handle for values crossing the boundary — every retain and
release stays inside it. Each `Embed` carries its own `ReplSession` and
swaps it in for the duration of every call, so two embeds on one thread
share nothing.

The value surface routes through the runtime helpers the executor's own
opcodes call — `Value::operator[]` and `at()` are `Op::Index`'s dispatch,
`set()` is `Op::IndexSet`'s — so a host read raises the KeyError a script
read raises, and a host write answers to the same `mut` flag. Object and
Array being references, what a read hands back is the parent's value
rather than a copy. `Embed::eval` is the entry that reports a failure as
`CulebraError` instead of formatted text: `Session::run_reported` keeps
the structured error beside the message it pushes, since the formatter
flattens kind and position into one line.

## 9. Build configurations

`CULEBRA_JIT_ENABLED` means "LLVM is linked". It guards `jit.h`,
`jit/lowering.h`, the `declare_runtime` member of `stdlib/bindings.h`, and the
AOT bootstrap. Everything else — the runtime layer, the compiler, the
executor, the stdlib, the sessions — builds without it, so a build
without LLVM (`cmake` with the JIT option off, `just build-no-jit`) is a
complete engine with one lane, and `--version` says which lanes a binary
has (`vm`, or `vm+jit`). `just test-no-jit` runs that configuration
rather than merely linking it.

The AOT runtime archives (`libculebra_rt*.a`, `src/runtime/`) compile the
same headers as the driver into a library a built program links; the
`culebra_runtime_*` symbol set the lowering names must exist in both
(`tools/checks/check_jit_host_symbols.sh`, `tools/checks/check_rt_archive_tls.sh`),
and what the base archive resolves has to be what a program linking it
can supply — a reference into a feature's external library from there
breaks the link of programs that never named the feature
(`tools/checks/check_rt_archive_backend_free.sh`).

The Playground (`playground/wasm_main.cc`, built with `em++`) is the
executor on wasm. Two platform facts shape it. A `Runtime` is created per
run rather than per page, because the namespace caches point into the
program that built them. And the conservative collector cannot see wasm
locals — they live outside linear memory, and no register flush spills
them there — so under `gc::kDeferToSafepoint` (on for `__EMSCRIPTEN__` only)
no collection runs inline: a threshold trip sets a flag, the executor
polls `safepoint_collect()` at instruction boundaries, and every
helper-to-user call passes through `_jit_invoke`, whose
`SafepointUnsafeScope` defers the poll while a helper suspended between
two VM frames may hold the only reference in its locals. Dispatch sites
audited to keep everything in registers use `_jit_invoke_rooted` and
stay collectable. `just check-playground` runs the committed wasm under
node, each case twice in one instance, against the native executor.

## 10. Verification

The engines are held to each other, to frozen expectations, and to the
previous release. Every lane names its engine (§2), and every comparison
folds the exit code in — stdout alone lets a segfault read as agreement.

### 10.1 Symmetry between the lanes

| check | what it compares | where |
|---|---|---|
| vm/jit symmetry | `tests/*.cul` on `--vm` and `--jit`, stdout + exit code: the op cover in `tools/checks/jit_shape_set.txt` plus the files the branch touched, or every file | `just test-dev` (the op cover), `just test` (every file) |
| isolate suite | `tests/isolate/*.cul` on both lanes | `just test-dev`, `just test` |
| `vm_cases` | `tools/bench/vm_cases/`: both lanes against frozen `expected/` outputs and exit codes, then again under `CULEBRA_GC_STRESS=1` and under `CULEBRA_GC_REFS=1 CULEBRA_GC_STRESS=1` | `just test` (`compare.sh`; `--freeze` re-records an intended change) |
| doctest | every documentation block on both lanes | `just doctest` |
| difftest | the generated template-combinator corpus (`tools/difftest/gen.cul`, ~21k cases), `--vm` against `--jit` byte for byte | `just test` (`tools/difftest/run.sh`) |
| AOT | `culebra build` output == `--vm` output per test | `just test` (every tenth file), CI's aot shard (every file) |
| codegen backends | `-O0` and `--jit-faststart` against `--vm` | `just test-dev`, `just test` |

`misc/run_all_backends.sh` is the single-script form of the symmetry
check, used by the Windows CI jobs.

### 10.2 Checks on what the lowering emits

- `culebra --jit --emit-llvm f.cul | opt -passes=verify` — the standing
  check for lowering work; `run_program` also verifies every function it
  lowers and throws on failure.
- **IR diffing.** A refactor that must not change codegen is verified by
  `--jit -O0 --emit-llvm` over all of `tests/*.cul` before and after,
  byte-identical, stderr included.
- `tools/checks/check_eh_balance.sh` (every `__cxa_begin_catch` is closed; no
  rethrow without an unwind edge), `tools/checks/check_alloca_discipline.sh`
  (scratch slots stay in the entry block — a non-entry `alloca` in a loop
  grows the stack every pass; and the call area's rule, §7.1, holds over
  a probe that reaches every emitter of the area, which windows-aot-build
  also runs on the Win64 lowering), `tools/checks/check_float_carry.sh` (over
  probes copied from the scalar and Vector2 rows of
  `tools/bench/vector_loop.cul`, a phi every edge feeds a double is a
  double phi and not an `i64` one read back through a bitcast — the
  shape `PromoteFloatPhis` removes, and the one whose return costs a
  third of the loop without any test seeing it),
  `tools/checks/check_arith_runs.sh` (Floats read from fields chain one
  operator's double into the next with no test between, against a
  control whose stretch a call cuts, and `-O0` keeps no Float copy),
  `tools/checks/check_early_ifcvt.sh` (the same row's machine code, read
  back through `CULEBRA_JIT_CACHE` and `objdump`: the loop holds no
  `fcsel`, so AArch64's early if-conversion is still off — a knob the IR
  cannot show, checked only where that codegen exists),
  `tools/checks/check_rc_discipline.sh` (the count of hand-placed
  retain/release sites in `jit/jit.h`, `stdlib/bindings.h` and
  `conc/sendable.h` may only shrink).
- **Asserts.** Three invariants no output can betray ride the assert
  lane (`just test-assert`, CI's `linux-assert`), which runs the whole
  sweep with `NDEBUG` off: the resolved call's predicted chunk is the
  closure that turns up (§5.3), a borrowed callee's cell still holds the
  same value when its call is over (§5.3), and no settled refcount call
  survives the pipeline (§7).
- **The call area's rule** (§7.1, `memory.md` §6.2) on every program
  the gate lowers. An assert build always checks it; `_run-tests` and
  `_doctest` export `CULEBRA_JIT_CHECK_CALL_AREA` so a release build
  does too, and first run `tools/checks/check_call_area_live.sh`, which
  fails when the variable is not set where it runs or the binary would
  not check (a two-line program prints no `[jit-time] check` lines
  under `CULEBRA_JIT_TIME_PASSES`). CI's Windows JIT and AOT jobs, which
  run the binary directly, set the variable for the job and run the same
  script. A run that
  checks never takes an object a run without the check cached
  (`jit_cache_salt`), since a cache hit skips the optimizer and the
  check after it. `tests/jit_call_area_rule_test.cc` holds the rule
  itself to each way of breaking it, written as hand-made IR.

### 10.3 The previous release as oracle

Both consumers are handed bytecode by one compiler, so a compiler bug
makes both lanes give the same wrong answer and §10.1 stays green. The
independent second implementation is the previous release's binary:
already built, frozen, downloadable for three platforms.
`tools/difftest/release_diff.sh` runs the generated corpus under a
baseline binary and under this build and reports every case whose
behaviour changed; both sides run on their default engine, with no flag.
Every difference must be named as a glob over the case label in
`tools/difftest/release_diff_allow.txt` — an unlisted change fails the
check, a listed pattern matching nothing is reported so the file can
shrink once the release that needed it ships — which makes that file the
draft of the release notes. A baseline that predates a syntax the corpus
now uses is handled per case (`::: unsupported`), and the comparator has
its own self-test (`release_diff_selftest.sh`) so a quiet report is a
comparison that was checked. CI runs it on every master push against the
latest published release.

**Random programs.** The corpus sweeps one construct at a time;
`tools/difftest/fuzz.py` composes them at random and holds
`--jit-faststart`, `--jit`, the executable `culebra build` makes, and
the executor collecting on every allocation to a plain `--vm` run. Many
of the programs run one loop, or call one function, hundreds of times.
It also runs a program beside itself with some of its numbers passed
through an identity function: a wrong answer of the compiler's is the
same on both engines, and this is a way to see one with no second
implementation.
`value_twin.py` does the like for `@value`, against the same class
without the decorator. What differs is shrunk before it is reported
(`fuzz_core.py`): a program is the list of choices its grammar drew, so
a shorter list is a smaller program that still parses. Both are run by
hand, and a run in which more than a few programs did not start fails
instead of reporting no difference.

### 10.4 Coverage of the shared surface

`just coverage` (`tools/coverage/run.sh`, `-DCULEBRA_COVERAGE=ON`)
measures which functions of the shared-fate surface — `vm::Compiler`,
the `culebra_runtime_*` helpers, the `JIT` emitters — are reached *only*
by the generated corpus and by no hand-written test.
`tools/coverage/corpus_only_coverage.txt` is that set as a ratchet: a
new corpus-only function fails the report, and the file is empty. A
35-minute instrumented run, outside the per-PR checks.

### 10.5 Memory

The leak checks (leak-fuzz, leak-abort, the rc-leak battery, GC stress,
the assert lane) are described with the collector in `memory.md` §5–6.

### 10.6 Name resolution against resolve.h

The scope rules are stated once, in `include/frontend/resolve.h` (the
resolver the editor support reads, and the source of `FnAnalysis`'s
captures, §4); the compiler keeps a scope stack of its own. With
`CULEBRA_SCOPE_CHECK` naming a directory, the compiler reports every
name it looks up against resolve.h
(`include/frontend/scope_check.h`): the lookup of a name node goes
through `lookup_at` (and `check_use`), a declaration through
`push_binding` (and `note_declaration`), so a read
or write naming a variable other than resolve.h's, a variable a closure
captured from one cell that gets a second, and a capture that is not a
cell are each a finding. resolve.h is told what the compiler knows
beyond the source: the stdlib's global names (a bare write to one is
refused, not a declaration) and, in a session, the names earlier inputs
declared. `tools/checks/scope_agreement.py` compiles the
corpus, a generated grid (each scope-opening construct × each declaring
form, with and without an outer variable of the same name), a
`culebra test` session and the REPL test that way, and fails on a
finding `tools/checks/scope_agreement_allow.txt` does not list, on a
listed one that no longer fires, and on a successful compile that wrote
no report. Its row, `scope agreement`, runs in `just test` and CI. The
emitted bytecode is the same with the check on or off.

The other readers of the scope rules take them from resolve.h rather
than restate them. The load-time lint (`include/frontend/lint.h`)
resolves each module once and reads its three scope checks off the
result: a read nothing visible declares is the undefined-name
`NameError`, a declaration of a name that is an enclosing function's
variable where the function is written is the `ShadowError`, and a bare
write to a variable after its `let` is the `ImmutableError`. It resolves
the module as written, before the effect lowering (`lint::scope_diagnostics`, called by the
loader between the parse and the transforms); the checks of what a node's place
allows (`RuleWalker`) read the lowered module. Each block
that is a scope is recorded under its node (`Resolution::block_scope`),
which `resolve_test` holds every non-function scope to.

### 10.7 A generator and an effect body against a plain function

A generator body and an effect body are compiled as written, but what
they hold across a `yield` or a `perform` lives in a frame that left the
stack (§5.7, §5.8).
`tools/checks/lowering_diff.py` writes one statement on the same line
and column of a plain function, a generator body and an effect body,
and compares what each prints or raises: the kind, the message, the
position, and whether at load or at run time. Its sweeps are statement
forms × conditions × values, written mid-body, as the body's tail and
as its only statement; what a `for` walks; and what a name means where
it is written (declared or reassigned, in reach or not, mutable or not,
captured by which closure). Any difference fails. Its row, `lowering
diff`, runs in `just test` and CI.

### 10.8 Generator probes

The `tests/*.cul` files that yield are corpus like any other, swept by
every lane above. `tests/gen_frames/` holds what an assertion is the
wrong instrument for: programs that print the order a close runs defers
and drops in at each kind of suspension point, what a collection
reclaims through a suspended frame, and what a generator is as a
value, each held to a frozen output
(`tools/checks/gen_frames_probes.sh`, whose `--freeze` rewrites one).
Its row in `just test-dev` runs them on the executor and `--jit`. Its
row in `just test` runs them under `CULEBRA_GC_STRESS`,
`CULEBRA_GC_REFS` and the leak audit on both engines, and through
`culebra build`. Windows CI runs the first.

## 11. Design decisions

- **Register-based, not stack-based.** Registers map directly onto the
  frame layout the analysis already computes and onto SSA values in the
  lowering; the interpreter loop dispatches fewer times per expression.
- **RC explicit in the stream.** One emitter, two consumers: the leak
  checks verify the compiler's placement once, and the executor and the
  lowering inherit it. The alternative — each consumer deciding its own
  retains — is two placements to keep in agreement.
- **Positions and debug tables ride the bytecode.** A side table per
  chunk makes error positions and the debugger structural rather than
  hand-carried by every emitter.
- **Bytecode is internal.** No serialization, no version, never written
  to disk. That is what lets the format change whenever a construct
  needs it to.
- **Generators and effect bodies keep a frame.** Both were once rewritten
  into state machines ahead of the compiler, which had to state again what
  a scope, a `defer` or a loop means, and every difference was a bug of its
  own. A frame that moves between the heap and the stack (§5.7) runs the
  body as written. An effect's continuation can be resumed more than once,
  which costs a copy of the frames per resume (§5.8) rather than a second
  compilation model.
- **Built-in methods are data.** A table row per `(name, argc)` keeps the
  reject decision, the executor and the lowering on one definition
  (§5.4).
- **A named callee buys the dispatch, not the body.** Resolving a call
  to one chunk (§5.3) takes about a fifth off a monomorphic call on
  `--jit`, and a few percent on the executor. It does not get the callee
  inlined: at `-O2` the cost model declines a body that carries its own
  landing pads, and forcing the inline measures the same, because what
  remains per call is opaque runtime helpers — the call-position
  publish, the recursion counter's enter/leave, the owned-scope bracket,
  and the argument's retain/release pair — which SROA cannot cancel
  across a call to an external symbol. The `fn name` declaration form is
  not resolved at all: its cell holds the multimethod dispatcher, and
  the body closure lives only in the registry.
- **Sessions are cells, not a second name resolver.** The REPL, the test
  host, the embedding API and the debugger's `evaluate` all reuse the
  same mechanism (§8.1).
- **Stdlib written in Culebra is compiled like user code.** The lazy
  preamble modules go through the same compiler, so a stdlib module
  cannot behave differently from a user module that says the same thing.
- **Prior art.** Every mature dynamic-language implementation with both
  an interpreter and a JIT shares a bytecode between them — CPython, Ruby
  (YARV + YJIT), Lua/LuaJIT, V8 (Ignition + TurboFan), SpiderMonkey. The
  runtime value model is documented in `memory.md` §3–4, with its design
  lineage in `memory.md` §7.

Known cost, accepted: the lowering lane has no REPL or debugger.
