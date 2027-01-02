Memory and Resource Management: Implementation
===============================================

This document describes how Culebra's memory management is
implemented. It is not a specification: the observable contract —
what a program can rely on — is normative in
[`language.md` §17](../language.md#17-memory-model) and
[§25](../language.md#25-appendix-vm--jit-divergence). This
document explains *how* that contract is met and why the implementation
takes the shape it does. Where this document and `language.md` disagree,
`language.md` wins.

The Japanese mirror of this file is
[`memory.ja.md`](memory.ja.md). For why the design stands where it
does — deterministic destruction with no `weak` in the language —
see the essay [`essays/memory.md`](../essays/memory.md). The engine
this runtime serves is described in [`vm.md`](vm.md).

Contents
--------

1. [Reference counting primary, tracing backstop](#1-reference-counting-primary-tracing-backstop)
2. [Where reference counts are placed](#2-where-reference-counts-are-placed)
3. [The value model](#3-the-value-model)
4. [The ownership discipline of the LLVM lowering](#4-the-ownership-discipline-of-the-llvm-lowering)
5. [Detecting reference-counting bugs](#5-detecting-reference-counting-bugs)
6. [The tracing backstop](#6-the-tracing-backstop)
7. [Design lineage](#7-design-lineage)

---

## 1. Reference counting primary, tracing backstop

Culebra's memory management is **reference counting (RC), primary,
with a tracing collector as a backstop**. The two engine lanes — the
bytecode executor and the LLVM lowering — share one runtime, one heap
and one collector. Neither half of the design is retirable in favor of
the other:

- **RC alone is not leak-free.** A reference cycle (`a.c = a`) keeps
  every member's count above zero forever; no amount of correct RC
  placement reclaims it. This is not specific to Culebra — Swift's
  ARC, generated entirely by the compiler with no room for
  programmer error, leaks retain cycles routinely. It is the standard
  counterexample to "systematic RC suffices."
- **Tracing alone cannot give deterministic `__drop__`.** A tracing
  collector discovers that an object is dead only when it runs a
  collection. Between the last reference disappearing and the next
  collection, the object is inert but not yet finalized — so `__drop__`
  fires late, and in whatever order the collector's sweep happens to
  visit objects. Go and Java's finalizers behave exactly this way,
  which is why neither language offers deterministic destruction.
  Deterministic finalization under shared ownership is only possible
  with exact reference counting: the count reaching zero *is* the
  signal, and it happens at the instant the last reference is
  released.

So the two mechanisms answer two different questions. RC decides *when*
an object dies and drives `__drop__` timing. The tracing collector
answers *what RC cannot*: it reclaims cycles, and — as a backstop —
anything a reference-counting placement bug would otherwise leak
permanently.

Manual reference counting has exactly two ways to go wrong:

- **A missed release** (a leak): an object outlives every reference
  to it because some code path failed to decrement.
- **An extra release** (a use-after-free / double-free): an object is
  freed while a live reference to it still exists, because some code
  path decremented a reference it never owned.

Getting placement right on every control-flow path — fall-through,
`break`, `continue`, an early `return`, an exception unwinding through
several scopes — by hand, is hard. The rest of this document is about
the three places placement happens and how each is kept correct.

## 2. Where reference counts are placed

There is no `shared_ptr` anywhere on the hot path: retain and release
are explicit operations, placed by three different authors.

**The bytecode compiler.** `vm::Compiler` emits `MoveRetain` / `Release` /
`Take` into the instruction stream, and both consumers — the executor
and the LLVM lowering — merely execute them. The compiler's placement
is therefore the one that matters most, and it is verified once:
every expression leaves a `+1` in its result register, a statement's
temporaries are swept at its end, and a throw is torn down from
per-chunk unwind tables (the slots of each scope and the in-flight
temporaries at each pc that a throw there owes a release) under the *borrow operand contract* — an
operator or helper borrows its operands, so a throw leaves every
register frame-owned and the tables are the single releaser.
[`vm.md`](vm.md) §5.2 and §5.5 describe the format; the checks in §5 of
this document verify the placement on both lanes.

**The LLVM lowering's own codegen.** Lowering one bytecode instruction
often means several LLVM values in flight — a helper's result held
across another call, a value handed into a container, a receiver
borrowed while its method runs. Those transient `+1`s are C++ objects
inside `struct JIT` while the IR is being built, and their releases
are emitted by the lowering, not by the compiler. §4 is the discipline
that makes those placements correct by construction.

**The runtime helpers.** A `culebra_runtime_*` helper that is handed a
value follows one of a closed set of ownership contracts (§4.3), and
its C++ uses three RAII forms: `JitOwnedVal` (an owned local released on
every exit unless consumed), `JitUnwindRelease` (a release that runs
only if the helper throws), and `JitHeldMethod` (a Function the helper
calls without the caller's count, held for the call unless it comes from
a class meta; [`vm.md`](vm.md) §5.3). A held Function lives only in a C++
local, so on wasm it is called through `_jit_invoke`, whose
`SafepointUnsafeScope` keeps the collector from running beneath it
(§6.5).

The release itself (`_culebra_value_release_impl`) answers the common
case before it does anything else: a value still shared after this
release is one decrement, and nothing more. Only a count reaching zero
enters the teardown, and with it the trashcan (`culebra::Trashcan`, the
CPython-style deferral that keeps a deep container chain's teardown off
the C stack), whose depth bookkeeping is thread-local state — a
`_tlv_get_addr` call on macOS. Paying that on every release of a live
object was a measurable share of a field-heavy loop. Every refcounted
type keeps its count at offset 0, the same invariant the collector reads
through, so the question needs no dispatch on the tag. Those two answers
are inlined into every C++ caller; only the teardown,
`_culebra_value_release_last`, is a call.

The lowering makes the first of those answers in IR
(`emit_value_retain`): behind the tag test it already hoisted, a retain
is a load and a store on that offset-0 count rather than a call whose
whole body would be that load and that store, and a tag the emitter
knows folds it away entirely. A release keeps its call. Inlining its
fast path too — decrement while the count is above one, the helper only
at zero — needs a third block at every release site, and release sites
are dense: one test file's JIT compile time grew by two thirds, which
every `--jit` start pays, and what it bought was 5 ns on a boxed
operator. The retain's arm needs no extra block and does pay for
itself; two field reads and an add went from 22.2 to 19.2 ns.

## 3. The value model

A value is 16 bytes, `JitValue { int64_t tag; int64_t data; }`.
Refcounted heap structs — `JitClosure`, `JitArray`, `JitObject`, tuples,
sets, tensors, and the `JitCell` that boxes a captured variable — keep
their `int64_t refcount` at offset zero, so a retain or release is one
memory operation whichever lane performs it. Strings are the exception:
`TAG_STRING` and `TAG_STRINGVIEW` carry an inline length header where a
refcount would be, and are reclaimed by the tracing collector alone
(§6). Nil, Bool, Long and Float are immediates.

Objects are allocated from a per-`Runtime` slab allocator
(`rt/slab.h`): size-segregated, carving 64 KB chunks, non-moving, and
lock-free because a `Runtime` — and with it the heap, the collector, the
defer stack and the exception carrier — is one per thread. The
collector's own per-object metadata lives outside the object in an
address-keyed registry (§6.3), so the retain/release code never touches
a header it does not own. A tuple is built to the element count it is
created with and never grows, so its elements sit right after its
`JitArray` header in the same block (CPython's layout); an array's
elements live in a buffer of their own, which can grow. A slab block is
reused without being poisoned, so an AddressSanitizer build alone does
not see an object, a closure or a cell read after it is freed, only what
they keep from `malloc` (a closure's captures, an array's buffer);
`CULEBRA_SLAB_PASSTHROUGH=1` hands every block to `malloc`, so that ASan
sees them all. `just asan`, which CI runs as linux-asan, sets it for its
sweeps (vm.md §5.3).

Deterministic `__drop__` rides on the same count: an object whose refcount
reaches zero runs its `__drop__` before its children are released. Objects
that have a `__drop__` are also registered on a per-`Runtime` *owned stack*
(`rt/owned.inc.h`) from the moment `__drop__` is bound; a scope exit resolves
the entries above its mark, so a drop-having object that escaped into a
cycle inside the scope is still dropped at the scope boundary
(`culebra_runtime_owned_scope_exit`). The full contract — timing, order,
suppression at program exit — is `language.md` §17.

Every path that fires a `__drop__` goes through one function
(`_culebra_call_drop_if_present`), and the call it makes is an ordinary
one: `self` goes to the body's frame at `+1` and the frame consumes it,
whether the body is compiled or one of the runtime's own handle methods.
The function holds a second reference of its own for as long as the body
runs, so nothing the body releases can free the object under it, the
way CPython's `PyObject_CallFinalizerFromDealloc` keeps an object across
its finalizer. The count the body leaves is therefore the real one: a
reference to the object it let go of is gone, one it stored is counted.
Every caller reads it. On the release-to-zero path the function's own
reference comes off without a release, and a count still above zero says
the body kept the object: the teardown, which had released nothing yet,
is called off (`Heap::abort_teardown`) and the object lives on, dropped
and never dropped again. The collector's finalize pass takes its pins off
after the bodies have run and looks again (§6.3). The body's closure is
held across the call the same way, since a body may replace the `__drop__`
slot it was read from.

At program exit no body runs. `Runtime::drop_suppressed` is raised around
the top level's own release and the teardown collect, and the `~Runtime`
of the Runtime an entry ran on (the thread's default, a test unit's)
raises it for good before it destroys the tables: what the module table,
the trait default table and the rest still hold is released without
`__drop__`, whichever table held it. That Runtime outlives the program's
code, and a closure's body is bytecode or machine code the program
owned. A worker's Runtime (an isolate's, a `Parallel` task's, a server
pool thread's) is the other case, and is constructed as one: it ends
while the program runs on, so what its tables hold is dropped like
anything else, and a `tx` a trait default captured closes its channel.

## 4. The ownership discipline of the LLVM lowering

### 4.1 The goal

Leaks and double-frees in generated code must be prevented **by
construction** — the way RAII prevents a forgotten `delete` in C++,
and the way affine ownership prevents a use-after-move in Rust — not
found and patched one call site at a time. Patching individual sites
does not converge: every fix leaves the next, not-yet-audited code
path exposed to the same mistake.

New codegen that produces or consumes a heap value is required to go
through the ownership layer described below. A bare, hand-emitted
retain or release call in a *new* code path is treated as a defect to
justify in review, not a valid implementation choice;
`tools/checks/check_rc_discipline.sh` ratchets the count of such sites in
`jit/jit.h`, `stdlib/bindings.h` and `conc/sendable.h` so it can only shrink.

### 4.2 Ownership and rooting are different jobs

A single refcount is doing two independent jobs at once, and
conflating them is what makes a naive "this retain looks redundant,
remove it" edit dangerous:

1. **Ownership / release** decides *when* an object is freed
   (release-to-zero, which is also what fires `__drop__`).
2. **Rooting / liveness** decides *what stays alive across a
   collection*.

The second job is handled, independently of any single retain, by the
collector's conservative root scan (§6.2): a value held in a stack frame
or a register window is a root purely by virtue of being there —
provided the refcount accounting is accurate, which is exactly what the
discipline below establishes. Removing a "redundant-looking" retain is
therefore never a rooting question; it requires a complete accounting
proof — tracing every producer and consumer of that value's reference
count — never the addition of new rooting machinery.

A standing diagnostic makes the two failure modes distinguishable:
`CULEBRA_GC_NEVER=1` disables every collection. A crash that
**survives** it cannot be a rooting problem — nothing was collected — so
it is an over-release; a crash that **disappears** was a rooting gap.
Every crash investigated this way has turned out to be the former.

### 4.3 The layered design

Each layer below removes exactly one way to leak or double-free.
Combined, producing a leak or double-free requires breaking a C++
type or RAII invariant — a compile error, not a silent runtime
accident.

**Uniform convention.** Every function that lowers an expression
returns a value the caller owns one reference to (a `+1` value). A
parameter or a method receiver arrives at `+1`: the caller retains
before the call, and the callee consumes the reference it is handed
rather than retaining its own copy (a native body borrows it from
`_jit_native_entry`, §4.3). A value stored into a scope slot is
owned by that slot from that point on.

**A move-only handle for transient values (`JIT::Owned`).** A `+1`
value produced by lowering one instruction and consumed by the next is
held in a move-only RAII handle, not a bare pointer. The handle exposes
three operations: `borrow()` (read without consuming), `consume()`
(hand the reference onward exactly once — into a slot, a call, or a
return — marking the handle spent), or `drop()` (release immediately
for a value that dies rather than being handed on). **Consuming an
already-spent handle aborts** — an `assert`, so in builds without
`NDEBUG`, and it fires while the lowering compiles the program, not when
the C++ is built. A double-free becomes a failure at the faulty site. If the handle is still holding a reference
when it goes out of scope, its destructor releases it. This handle only
covers a *straight-line* region of code; a value that must survive a
loop iteration, or that is consumed on one branch and released on
another, needs the next layer.

**Scope slots for values that escape a straight-line region.** A
value that must outlive its originating region is consumed into a
scope slot. The scope-unwind machinery then releases that slot on
*every* exit path — normal fall-through, `break`/`continue`, an early
`return`, and exception unwind (the last via a per-region cleanup
landing pad, eliminated when the region provably cannot throw). The
same mechanism covers every scope-like region uniformly — lexical
blocks, loop bodies, `match`/`try` bodies, the `for` loop's iterable
scope, and the function frame itself.

**The function frame's unwind path is one pad per scope, with no entry
per binding.** A throw lands on the pad of the innermost scope, each
pad continues into its enclosing scope's, and the frame's pad is the
last. A pad releases its scope's slots in reverse declaration order,
the order the normal exit uses — every slot of the range that a throw
there can find holding a refcounted value (`vm.md` §5.5). Slots start out nil,
so a binding that has no value yet where the call throws releases as a
no-op, and a call does not need an entry point chosen by which bindings
are alive. The statement temporaries a throw abandons are the one place
that shares a descent chain, by prefix, into the scope's pad. The top
level is an ordinary frame here — a program's own bindings are
released when an uncaught error leaves it, just like a function's.

**The exception object is a resource too, and only the pad that ends
the throw holds it.** A landing pad that *handles* an exception opens it
through the C++ ABI (`__cxa_begin_catch`) and closes it again
(`__cxa_end_catch`) — that pairing is what frees the exception object,
since the ABI reclaims it when the handler count returns to zero. A pad
that only runs a region's releases and passes the throw on never opens
it: the count travels untouched from the throw to the pad that ends it,
so a cleanup pad has nothing to balance and no way to strand anything.
That is also how Clang emits a cleanup, and it keeps the cost of a
throw proportional to the frames it crosses rather than to the pads on
the way.

The two kinds are built by one emitter, which is where the choice is
made. A cleanup region — its landing pad, its releases, and the single
edge that carries the throw onward — is one object (`JIT::CleanupPad`)
whose destructor emits that edge, so a region cannot be opened without
being continued; a handler is opened by `emit_handler_prologue` and
closed on the handled arm or, when it re-raises, on the rethrow's own
unwind edge (`emit_handler_rethrow`). A missing pairing would be
invisible to every value-level leak check, because what is stranded is
the C++ exception object rather than a Culebra value, so
`tools/checks/check_eh_balance.sh` reads the emitted IR instead: only a
handler prologue may open an exception, and every rethrow has an unwind
edge that closes it.

**Borrowed values expose no release operation.** A borrowed value's
handle offers only the read operation; there is no API that both
borrows and releases the same value. "A borrowed operand was
released" is therefore not a representable bug — the type system has
no method call that could cause it.

**The automatic unwind-temp window.** The `Owned` handle releases
through a C++ destructor — which a runtime, LLVM-level `throw` cannot
run, because it unwinds through generated code, not through C++ stack
frames. Any value held in such a handle, live across a call that could
throw, would leak on the exception path unless a guard had been
hand-placed for that exact shape — and no finite test corpus enumerates
every shape. The unwind edge is therefore structural instead of
enumerated: every live handle registers itself with the `JIT` as it is
created; `emit_call` turns every may-throw call into an `invoke`, and
around it (`open_unwind_window` / `close_unwind_window`) every
still-live, not-otherwise-covered handle is spilled into a slot of the
function's unwind-temp pool (one slot per handle) that every cleanup
path drains first. A value already
covered by one of the contracts below is marked as such and skipped,
which is what prevents the window from double-freeing it.

**Ownership contracts for values crossing a helper call.** A value
whose ownership must transfer across a call into a runtime helper
follows exactly one of a closed set of contracts — never more than
one, since two cleaners assigned to the same value is a double-free
by construction:

| Contract | Who releases on the unwind path | Used for |
|---|---|---|
| Caller-cleans | The caller's frame: the helper only borrows its register operands (the borrow operand contract, [`vm.md`](vm.md) §5.2), so a throw leaves them frame-owned and the scope's cleanup pad releases them | Builtin-method receivers and arguments, a call's callee, a subscript's receiver and key (`culebra_runtime_index_get`), an assignment's target, the UFCS callee |
| Callee-cleans-on-throw | A guard covering the helper's whole body (`JitUnwindRelease`), so every throw releases the caller's temps — the user-dispatch window's and the direct error's alike | Operator implementations, the not-a-function error path |
| Callee-consumes-on-every-exit | An owned-argument handle declared at the helper's entry (`JitOwnedVal`), releasing on both normal return and unwind | The one entry every native closure runs (`_jit_native_entry`), which holds the receiver and every argument while the C++ body only borrows them; higher-order-function accumulators and callbacks |
| Borrow-neutral invoke | The invoker mints the reference the callee consumes and touches nothing else, so the call is refcount-neutral whether the body returns or throws | Every window where user-defined dispatch runs — operator overloads, `eq`/`hash`/`cmp`, `__index__`, property getters |
| Transfer | The incoming reference is returned as-is, or handed directly into a capture cell or slot | A callback a lazy combinator's iterator keeps |

The last two rows are one rule seen from both sides, and the split
matters: a dispatch window is often handed a value the *container*
owns — an array's slots while its comparator runs, a dictionary's
stored key during a lookup — where there is no caller temp to clean at
all. An invoker that released on the unwind path would free those
elements out from under their owner, so cleanup belongs to whoever
minted the `+1`, never to the shared dispatch helper.

**A bare reference is confined to the block where it was produced
(`Pinned`).** The last escape hatch is the moment a reference leaves
its handle. A bare LLVM value read out of an `Owned` could cross
basic-block boundaries with nothing tracking it, which is the shape of
this kind of leak. So a bare reference may only be used inside the basic
block in which it was produced. This is sound and complete because
every call that might throw is compiled as an `invoke`, which always
terminates its containing block — so "still in the same block" already
implies "no unwind edge has run since the reference was produced."
`consume()` returns a `Pinned` token that records its origin block;
using it in another block aborts in every build configuration
(`rc_pin_violation`), so the mistake is caught the moment the offending
code is *compiled*, not merely when it happens to run. A small number of
genuinely block-crossing shapes (mutually exclusive dispatch arms
converging on a phi — `OwnedPhi`; a value already owned by a scope
slot; the prologue transfer that declares a local) use
`consume_unchecked()`, each with its own declared releaser; the count
of such sites is ratcheted. Every function that lowers a sub-expression
returns one of these handles (or an empty one on failure) rather than
a bare reference — so a bare `+1` never crosses a C++ function-return
boundary between lowering steps.

### 4.4 What "no correct codegen leaks" reduces to

If every rule in §4.3 holds:

1. Every transient `+1` value is held in a handle, or has already
   been consumed.
2. A handle is consumed exactly once, or released exactly once — the
   move-only type plus its destructor plus the double-consume abort
   rule make "both" or "neither" unrepresentable.
3. Every value that escapes its originating region is consumed into
   exactly one scope slot, and scope unwind releases every slot that
   can hold one on every exit path.
4. A borrowed value is never released, because no such operation
   exists on a borrowed handle.
5. Rooting is provided by the collector's root scan, independent of
   ownership refcounts (§4.2).
6. Cycles and any residual leak are reclaimed by the tracing backstop
   (§6); the backstop is not relied on for steady-state memory
   behavior — with ownership correct, it does real work only rarely.
7. Every handle live across a call that might throw has exactly one
   releaser on the unwind path: the automatic spill window by
   default, or a declared ownership contract — never both.
8. A bare reference exists only inside the block where it was
   produced; every deliberate exception is a declared, audited site.
9. No function that lowers a sub-expression returns a bare reference
   across its own return boundary.

The corollary: a codegen path that leaks or double-frees requires
breaking one of these nine invariants, each of which is enforced by a
C++ type, an assertion or an automated check — not a runtime accident to be
caught by testing. Remaining hand-placed retain/release calls outside
this discipline are audited migration debt, counted and never allowed
to grow, and fall into a small number of legitimate categories the
handle layer is not meant to cover: per-iteration releases inside an
emitted loop body, slot/scope primitives that sit *below* the handle
layer, values threaded down a parameter chain rather than held as a
straight-line temporary, and branch-spanning consume/release pairs
where one arm consumes a value and a different arm releases it.

### 4.5 Constraints specific to this implementation

- **Values are tagged 64-bit integers, not typed pointers.** Deciding
  whether a value is a heap pointer at all requires reading its tag.
  This, combined with raw pointers escaping to C++ interop (Tensor,
  engine boundary crossings), is why a moving collector using
  LLVM Statepoints was not adopted as the rooting mechanism (§6.4) —
  supporting it would require a value-representation rewrite far
  larger than this ownership discipline.
- **The two lanes must remain behaviorally symmetric.** A change
  to this discipline is internal by construction and must never
  alter observable behavior, error messages, or the order in which
  checks run, relative to the executor and the released binary the
  checks diff against.
- **Dispatch is resolved at runtime.** Method and operator targets are
  not known statically, so ownership contracts are enforced at the
  call boundary dynamically, not by the static type of a callee.
- **There is no whole-function IR verifier.** Such a
  verifier would be blind to the interior of C++ helper functions,
  and "every retain is matched by a release" does not imply "every
  value was alive for exactly as long as it needed to be" — an
  early-but-balanced release can still leave a live use-after-free
  window. The block-confinement rule in §4.3 is deliberately narrower
  in scope: it reasons only about this discipline's own handles, not
  about heap aliasing or object lifetime in general, which is
  precisely what lets it sidestep the objections to a
  whole-function verifier.

## 5. Detecting reference-counting bugs

A reference-counting placement bug that goes undetected has a
specific, unhelpful failure signature: the tracing backstop (§6)
quietly reclaims the leaked object at its next collection, and
nothing ever surfaces the mistake. The detectors below exist so that a
placement bug fails a check instead of shipping as elevated memory use.

### 5.1 A reference-accounting classifier

CPython's `gc_refs` algorithm can be run over this heap
(`Heap::compute_gc_refs`): for each tracked object, start from its
refcount and subtract one for every reference held by another tracked
object (found by walking children); what remains is the count
contributed by things *outside* the heap — stack values, globals,
borrows. An explicit collection (`GC.stat()`) uses this as its
root-finding — seed from objects with a positive residue, the stack
scanned only for the traced-only Strings (§6.2) — and
`CULEBRA_GC_REFS=1` extends it to every collection. Comparing its
answer against the conservative scanner's on the same heap classifies
every object the two disagree about:

- **Conservative-dead, `gc_refs`-retained, and reachable only from
  other tracked objects**: a reference cycle — expected, and exactly
  what the backstop exists to reclaim.
- **Conservative-dead, `gc_refs`-retained, and *not* reachable from
  other tracked objects**: the object's refcount is higher than the
  number of real references pointing at it. This is a definite
  placement bug — a missed release — with no innocent explanation.

The second category is a **zero-false-positive** leak detector: only an
accounting error can produce it. `tools/analysis/gc_leak_check.sh`
(the rc-leak battery in `just test`) runs each pattern of a battery
under the audit of §5.2, one process per pattern.

### 5.2 Catching leaks before they ship

`CULEBRA_GC_LEAK_ABORT=1` arms a debug-and-CI-only detector: every
object records its allocation backtrace at birth, and at one quiescent
point — after the top-level program has finished but while module and
namespace roots are still wired up, the only point where "inflated
refcount and otherwise dead" unambiguously means "leaked" rather than
"not yet observed to be reachable" — `Heap::maybe_audit_leaks` runs the
classifier and aborts with the leaked object's birth site if it finds
one. `tools/difftest/leak_abort_suite.sh` runs the whole generated
corpus under it, throw paths included; every case that
aborts must be named in `leak_abort_allow.txt`, and that list is empty.
The audit runs at the `--jit` lane's teardown, and it marks what is live
from the precise roots alone, never from the machine stack: no frame is
open there, so a stack word could only be a stale alias hiding a leak.
Its verdict is therefore the same on every build (LTO or not), compiler
and architecture, and it checks that no frame is open before it starts.
Production builds keep reclaiming
leaked objects quietly rather than aborting, since an abort would be a
denial-of-service vector in a shipped binary.

### 5.3 Growth-based leak fuzzing

`tools/difftest/leak.sh` (leak-fuzz in `just test`) runs each corpus
case N times under `CULEBRA_GC_NEVER=1` — backstop off, so an RC leak
cannot be masked — and measures `GC.stat().rc_objects` growth per lane.
The judgment is an absolute per lane, recorded in `leak_baseline.txt` as
a regression baseline: a case that grows and is not listed fails, a
listed case that stops growing is reported so the file can shrink. The
entries it holds are reference cycles the program itself writes (`a.me =
a` and its spellings, mutually recursive `fn` declarations) — permanent
by definition, since a cycle leaks with the cycle collector off. A new
entry is classified before it is filed by cutting one edge of the
program: a cycle's growth falls to zero, a leaked retain's does not.
This check discards cases whose warm-up throws, which is why §5.2 exists
beside it.

### 5.4 The other lanes

`CULEBRA_GC_STRESS=1` collects on every allocation (SpiderMonkey's
`gcZeal` model), so a rooting or marking bug surfaces deterministically;
the symmetry sweep and `vm_cases` run under it. `just test-assert`
builds without `NDEBUG` and runs the same sweep, because every other
lane is a `Release` build in which the runtime's assertions never
execute. `CULEBRA_GC_NEVER=1` is the diagnostic discriminator of §4.2.

## 6. The tracing backstop

### 6.1 Why a backstop, not just the discipline in §4

The discipline in §4 makes correctly-placed retain/release the only
way to write new codegen, but it does not — and cannot — resolve
reference cycles; no RC discipline can, by construction (Rust's `Rc`
has the identical limitation). Without a reclaiming mechanism for
cycles, a leak of this shape is permanent: a single long-running
program that repeatedly builds and discards cyclic structures grows
without bound. Pure tracing (discarding manual RC entirely) would
give up deterministic `__drop__`, for the reason given in §1. So RC stays primary, and this collector's only
job is reclaiming what RC structurally cannot — plus strings, which are
traced-only (§3).

### 6.2 Root-finding

The collector has two ways to find roots (`Heap::Roots`). The
threshold-triggered collections scan conservatively, as described in
this section. An explicit collection (`GC.stat()`) seeds from the
reference counts instead — the classifier of §5.1 used as a root
finder — so what it reclaims is a function of the refcounts alone,
identical across lanes and runs; only the traced-only Strings, which
carry no count, are still found by the stack scan. `CULEBRA_GC_REFS=1`
makes every collection refcount-seeded: the test axis for the counts'
exactness, since an under-counted reference would free a live object
there.

At the moment a collection runs (`Heap::scan_roots`), every machine
word that, read as a pointer, lands on a valid object's starting
address is treated as a candidate root. The scanner does not consult a
value's tag — it tests every eight-byte word uniformly, so a heap
pointer held in a tagged integer is found regardless of what its tag
says. Root sources are: the machine stack of the mutator thread, from
the frame that entered the collector (`Heap::collect`) up to the
thread's stack base (`Heap::stack_base`; this covers lowered frames,
the executor's register windows, and every C++ helper's locals);
callee-saved registers, which that entry frame saves, every one of
them and as they are (`gc::with_callee_saves_pushed`, Boehm's
`GC_with_callee_saves_pushed`; a `setjmp` would mangle the frame
pointer); and the explicitly registered roots outside any stack
— the namespace tables, module caches, REPL session cells, the defer
stack, the exception carrier, multimethod bodies — enumerated by the
runtime's root function (`set_extra_roots_fn`) or pinned individually
(`Heap::pin`). An object in teardown and an object whose edges are in
flux are roots too, for as long as that lasts (§6.3).

A pin is for what the Runtime keeps of its own (a meta, a namespace
object) and for a hold that always ends (a transfer's producer, a
worker's copy of a handler for the serve it runs). A program value that
a native object keeps for its own life is not pinned: a root does not die
with its holder, so a value that reaches back to the holder would keep
both. It is kept in the C++ half of the holder's handle and reported by
`JitHandle::each_value`, which the mark, the release path and the
trial-deletion walk follow as they follow a slot (CPython's
`tp_traverse`). It is not kept in a slot either, where the program could
empty it under the native code that calls it. A Search index's analyzer
hooks, an Http.server's handlers and what a built-in iterator steps
through (its upstream, its callback) are kept this way;
`tools/checks/check_gc_pin_door.sh` names every function that pins and
the kind of hold it is. A host that keeps a `Value` (embed.h) pins it
until it lets go, as a JNI global reference does, and a cycle through
the host is the host's to break.

**Why this is sound.** Any collector-tracked pointer that is live
across a call which might trigger a collection must, by the
platform's calling convention, already be either spilled to the stack
or held in a callee-saved register at the point that call is made —
there is nowhere else for the compiler to have put it. When the
collector is entered — deep inside the allocator, on the far side of
that call — every such value is therefore in a frame above the entry
or in a register the entry saves, and the scan reads both. This is the
same argument that makes
Boehm-style and Ruby's conservative collectors sound even under an
optimizing compiler that keeps values in registers for extended
stretches. Where it does not hold — wasm — the collector changes
strategy (§6.5).

A non-pointer scalar that happens to alias a valid heap address
produces a **false root** — the object it points at is kept alive
though nothing actually references it. This is a bounded
over-retention, not a correctness problem: soundness (§6.3) only
requires that nothing *live* is ever freed, and over-retention cannot
violate that. Root
scanning begins at the entry frame's stack **pointer**, not its frame
pointer — the callee-saved registers the entry pushes can sit below its
frame pointer, and would otherwise be missed — and no deeper: the
collector's own frames below the entry hold no roots, only the words
they have not yet written, and whatever dead object such a word last
pointed at would be kept. `tests/rt_gc_scan.cc` holds the scan to
both ends: every callee-saved register of the platform is read, and no
local of a callback the collector makes is.

The frames above the entry are read whole, and a word one of them has
not written since an earlier, deeper call still holds what that call
left there. Two builds leave more such words than a release build
does, and keep a dead object until its frame is used again. Under ASan
every frame carries redzones the program never writes: a 1 MB String
built and dropped at top level (`repeat(1000000, "y").join("").size()`)
stays through the next `GC.stat()` on the macOS ASan build (1,000,009
bytes; 0 on a release build), held by a redzone word of
`_jit_ns_method_dispatch`, a live frame above the entry. At `-O0` (the
coverage build) the collector's own wrappers above the entry
(`collect`, `enter`) are not inlined, and their unwritten slots keep
dead objects the same way. Both only over-retain; nothing live is
freed. Having `scan_range` skip the words `__asan_address_is_poisoned`
reports is not done: the JIT's frames are not instrumented, so ASan
neither poisons nor unpoisons their words, and stale poison under a
compiled frame would make the scan skip a live pointer that frame
stored there.

**What a compiled frame keeps of a value it dropped.** The VM keeps a
frame's values in its register window and overwrites them there.
Under `--jit` and in AOT builds a frame also hands values through
memory: a call's arguments, a result that comes back through a
pointer, a runtime helper's Values. That memory used to be a stack slot
per call site, which nothing cleared, so a compiled frame kept the
arguments and the result of every call it had made until it returned: a
1 MB String handed once to a function stayed for as long as the caller
ran. Now they cross in one area per function (`JIT::CallArea`: the call
area and its result slot, `vm.md` §7.1), and what a call was handed is
cleared once the call is over, both as it returns and at the landing
pad it unwinds to. In optimized code no other stack slot of the
lowering's is left to hold it.

The rule is checked on the IR instead of left to each call site
(`call_area::breaches`, `include/jit/call_area_rule.h`): no other stack
slot's address reaches a call; a call is handed only the words its own
window filled, and they are cleared before any other call on its normal
edge and first thing at its unwind destination, by volatile stores,
which no pass removes. After the optimizer, `call_area::survivors`
checks the outcome: an optimized function keeps no stack slot but those
two, each aligned to at most 16. Both run on every function an assert
build lowers, and in a release build when `CULEBRA_JIT_CHECK_CALL_AREA`
is set, which the gate does for every program it lowers (`vm.md`
§10.2); a breach prints `[call-area]` lines and aborts.

A dropped value can still stay reachable from a live compiled frame
until that frame returns, through words no rule over the IR reaches: a
word a finished deeper call (the allocator, a runtime helper, a call
that threw) wrote under the frame, which the next frame placed there does not overwrite
on its path; a callee's own spill of an argument, left under its next
sibling frame; a callee-saved register the frame kept the value in,
which a child saves in its prologue; and the integer arguments a call
passes on the stack (from the fifth on Windows x64, the seventh on
other x86-64, the ninth on arm64), which stay in the caller's outgoing
area until its next such call. These are a few words a frame, so of
the values a frame hands to calls or gets back from them, it keeps a few
at most, however many calls it made: one frame that hands 32 Strings to
32 calls and drops them keeps 0 to 3
of them under `--jit` and AOT on Linux x86-64 and Windows x64, in every
call shape measured but the keyed reads past the size cut below (CI;
before the call area most shapes kept all 32, 30 to 35 measured), and
`tests/test_gc_dropped_argument.cul` holds one frame to fewer than half
of 16 by four paths. A recursion whose every frame drops one can keep
one in each. `tools/analysis/gc_dropped_value_probe.cul` measures that
by call shape, 32 frames each dropping a 32 KB String: before the call
area nearly every shape kept 31 of 32 on every platform, and now which
shapes keep theirs is set by frame layout and register allocation, so
it moves with the platform, the compiler version and the optimization
level. Frames that make a String and hand it to a direct call keep it
in 0 of 32 on macOS arm64 and in 31 on Linux x86-64 and Windows x64,
under `--jit` and AOT alike. Of the cells attributed (with lldb, on
macOS arm64 AOT builds), a String made in the frame and returned is a
word a finished call left, a pooled one handed to a multimethod is the
callee's spill, and a pooled one handed to a closure is a saved
register. A throw caught in the frame leaves the first kind too,
through the unwinder and the frames it unwound: under `--jit` on macOS
arm64 (at c40f1264), a 1 MB String handed to a call that throws and is
caught stayed reachable after the catch in 6 of 9 shapes measured
(calls with five arguments, a builtin that refuses a String, the same
in a loop), in none under `--vm` or `--jit -O0`, and in all 9 before
the call area. The catching frame's own slots are clear: an unrelated
throw and catch afterwards, or a 200-deep recursion, writes over the
word and releases the String.

A frame's residue goes when it returns. The executor keeps nothing per
call, but its own C++ frames hold a word or two of residue on Linux
x86-64 and Windows x64, with or without a call (the probes' `no_call`
rows). That is enough on Windows x64 for a 1 MB String handed once to a
function to stay under `--vm`, as it does under `--jit` on Linux x86-64
(CI, at e1ee174f); `--jit` on macOS arm64 and Windows x64, and AOT on
Linux x86-64 and Windows x64, release it.

A frame's own variables are another matter, under every engine. A
String a local variable held can stay reachable after the variable's
last use, and after its block has ended, until the frame returns. The
executor clears a binding's register where it releases the binding, at
the end of its block, but a release of a value that cannot be counted
is removed as dead, so a binding known to hold a String keeps it there;
a compiled frame keeps a dead value in a register or stack word it has
not reused, the kinds of word above (not attributed word by word).
Under `--jit` and in AOT builds the optimizer can also let an unused
variable's String go while the variable is still in scope. Measured on
macOS arm64 at c40f1264: B variables bound to pooled 32 KB Strings,
then a collection, with the block that bound them ended / still in
scope and the variables unused; a count above B is the measurement's
own residue.

| B | executor, `: String` | executor, untyped | `--jit`, `: String` | `--jit`, untyped | AOT, `: String` | AOT, untyped |
|---|---|---|---|---|---|---|
| 1 | 2 / 2 | 1 / 2 | 2 / 2 | 1 / 2 | 1 / 1 | 0 / 1 |
| 4 | 5 / 5 | 1 / 5 | 3 / 4 | 4 / 5 | 2 / 3 | 3 / 4 |
| 16 | 16 / 16 | 1 / 16 | 14 / 15 | 16 / 16 | 15 / 15 | 15 / 16 |

None of this is the call area's, and the call area leaves it as it
was. `tests/test_gc_dropped_argument.cul`'s control relies only on what
holds under every engine: a variable read after the collection is kept.

Where the optimizer has not run, the area is still cleared, but values
also pass through stack slots the optimizer would have removed, which
nothing clears or reuses, so a frame can keep up to one dropped value
per call site until it returns. Under `--jit-faststart` and `--jit -O0`
that is every function: one frame with 32 call sites keeps all 32
under `--jit-faststart` (31 to 33 measured), before the call area and
after, on Linux x86-64 and Windows x64. Under `--jit` it is a function
past the size cut (`vm.md` §7: past `kMaxOptimizedBlocks`, 4,096
blocks), until it is optimized again: after
`CULEBRA_JIT_REOPTIMIZE_CALLS` calls (100), once the compile is done (on
a thread of its own, or on the calling thread with
`CULEBRA_JIT_REOPTIMIZE=wait`). A frame already in the -O0 code stays
there, so a long function entered once or rarely (the top level, a main
loop, a generator body, which keeps the code it started with), or one
past `kMaxReoptimizedBlocks` (16,384), keeps that for its whole run. How much it keeps depends on the shape. Measured on macOS
arm64: a function with 32 keyed reads with a default
(`d.get("absent", v)`, 7,389 blocks) keeps 32 of 32 on its first call,
in the slot its lowering joins each read's two arms through
(`vbm.get`), and 0 once it has been optimized again, or 32 for good
with `CULEBRA_JIT_REOPTIMIZE=off`; with 8 such reads (1,941 blocks) it
is under the cut and keeps 0, and 8 under `--jit -O0`; one with 32
direct calls keeps 0 past the cut, but a top level past
`kMaxReoptimizedBlocks` keeps 32 of 32, as the fast allocator gives each
value that crosses blocks a slot of its own. `culebra build` cuts that top
level alone and optimizes every other function, whatever its size.

Considered and not done: clearing the dead part of the stack, as
Boehm's `GC_clear_stack`, JavaScriptCore's `sanitizeStackForVM` and
Apple's libauto do. By the time a collection runs, the first two kinds
of word lie inside live frames, so the clear would have to run on every
call to reach them, and no clear reaches a saved register. Precise
roots for compiled frames (LLVM's `gcroot` or statepoints, Julia's GC
frames) would close all of them, but they are a redesign of how a
compiled frame holds its values, with a cost on every call, and §6.4
says why the tagged representation resists them.

### 6.3 Collection: mark and sweep

**Object model.** Every collector-tracked struct keeps its `int64_t
refcount` at offset zero — the retain/release code is untouched by
any of this. The collector's own bookkeeping (mark bit, type tag,
size) lives in a separate registry, `gc::GcRegistry`, an
open-addressing address→header map with no per-entry heap allocation,
so it adds no allocation churn on object-heavy workloads. It is
linear-probed and kept at most 5/8 full. A probe walks
to the end of the run of used slots its key falls in, and those runs
lengthen fast as the table fills; the allocator hands the same
addresses out again and again, so a fuller table would make a
short-lived object cost several times its usual at some live counts.
Each time the table shrinks, it hashes with another multiplier. A sweep frees the dead in
slot order and the allocator hands out first what was freed last, so
the next births take addresses that stood together at the table's end;
hashed alike, they would stand together again in the shrunk table, on
top of what lives there, in one long run of used slots.
A collection ends by sizing the table for what survived it: a burst of
short-lived objects (the Strings one collection frees by the hundred
thousand) doubles the table, and it would otherwise keep the burst's
size, 16 bytes a slot, for the life of the heap. It shrinks to the
smallest table the survivors fill half of that 5/8, and only when that
is a quarter of its size or less, so a live count that swings by less
than that between collections does not rehash it. The scratch table a
refcount-seeded collection fills by slot is let go with it. Variable-length payloads (an array's backing storage, an
object's property slots, a closure's captures) remain owned by
ordinary C++ containers inside the struct and are released by the
struct's own destructor at sweep time, so sweep cleanup is C++
destruction, not a bespoke reclaimer per type.

**Triggers.** `Heap::maybe_collect` runs on every registration, with
two thresholds: a count-based one (allocations since the last collect,
amortized against the live set — tuned for a heap RC keeps small) and a
bytes-based one (a growth factor over the post-collect live bytes —
required for traced-only strings, whose only reclaimer this is). The
bytes may grow by what the last mark had to read, the live objects or the
buffers they own, whichever is larger, and by 4 MB at the least. That
minimum is low so that bytes, not the count (which objects a refcount has
freed advance too), pace string garbage. The count remains for cycles that
hold what the bytes leave out, such as an array's buffer.

**Mark.** Starting from the root set (§6.2), trace reachability
transitively through each type's child enumerator to a fixed point.
Because conservative roots are pinned in place — nothing moves — there
is no pointer-update pass afterward.

**Finalize, then sweep.** Before anything is freed, the runtime's
finalize hook runs each unmarked object's `__drop__` exactly once, with the
whole dead set still intact and its refcounts pinned so a drop body
cannot free a sibling ahead of its sweep (`language.md` §17 states the
contract). A body is user code, and it may hand a dead object to the
living: store `self`, or a child, or a String, which has no count to
show for it. It may also store one in an object it allocates, which no
root may reach and which this sweep leaves alone all the same. So when
any body ran, the pins come off and the collection looks again, with
every object outside the dead set as a root beside the roots proper:
what anything outside the set references stays, already finalized, with
everything it references, and only the rest is swept (CPython's
`handle_resurrected_objects`). No surviving object is then left pointing
at a swept one. A collection whose dead set had no `__drop__` to run pays
nothing for this. Then every object still dead
has its destructor run and its slot reclaimed. A full mark-and-sweep
from the actual root set reclaims any unreachable object regardless of
how stale its refcount is — the property that makes leaks recoverable
rather than permanent.

**What the dead held on the living.** The sweep frees each dead object
without releasing its edges, since the object at the other end is
reclaimed by its own sweep entry. That is right between two dead
objects and wrong for an edge that leaves the set: a survivor a dead
cycle pointed at would keep a count nobody holds, never reach zero,
never run its `__drop__`, and be a root of every refcount-seeded
collection. Those edges are read off the dead set before the sweep,
with the multiplicity the child enumerator reports, and released after
it (`Heap::set_release_fn`), as `tp_clear` gives back what CPython's
garbage held. A release is an ordinary one: a survivor that only a
stale stack word had kept reaches zero there and is torn down, `__drop__`
included. The exactness this relies on is the one the refcount-seeded
roots already need (§6.2).

One window needs care under both root sources: an object whose
refcount just reached zero is still registered while its release runs
— it frees children and fires `__drop__`, user code that can collect. Until
its `forget()` the heap keeps it a root and leaves its edges out of the
refcount accounting (`Heap::begin_teardown`, the role CPython's
`GC_UnTrack` plays at the top of `tp_dealloc`); otherwise a collection
from inside that `__drop__` would sweep the corpse under its own release,
or discount live children through edges it has already dropped.

**A suspended generator frame.** A generator's registers live on the
heap between resumes (`vm.md` §5.7), in a `JitGenFrame` that hangs off
the generator's iterator object (`JitObject::gen_frame`, the object
flagged `is_gen_frame`). The object is what the collector knows; the
frame is its payload, enumerated, released and freed with it. What a
suspended frame references is exact: the slots the chunk's stack map
lists for the suspension point it is at — a value slot's payload, a cell
slot's `JitCell` — its pending defers, the value `has_next()` pulled
ahead, and its closure. An effect body's frame is the same object, held
by the stack a continuation or a driver has (`vm.md` §5.8). Exactness is not an optimization here. A
refcount-seeded collection (§6.2) subtracts every enumerated edge from
its target's count, so an edge reported for a register the frame does
not own — a borrowed copy, a temporary that already died — would take
a reference away from whoever does own one, and free a live object;
and a cell slot rides `TAG_LONG`, so its edge cannot be read off the
tag at all. The trial deletion at a scope exit
(`culebra_runtime_owned_scope_exit`, §3) reads the same set, which is
how a cycle through a suspended frame resolves at the scope exit that
drops it.

**A running frame.** While a body runs its registers are in flux: on
the executor they are in a window on the machine stack, in lowered
code they are the frame's own memory, being written. For that stretch
the frame's object is on the heap's active list (`Heap::begin_active`,
held by `JitGenActive`): a root, left out of the refcount accounting
as an object in teardown is, and marked through with every register
payload as a candidate, by the stack scan's rule. Resumes nest, so the
list is a stack; a collection copies it into the headers
(`kFlagActive`) and clears the flags the previous one set. The guard
also holds a count on the object for the run, since a body can let go
of the last reference to its own iterator.

A frame dies with its object. The iterator's `__drop__` is bound when the
object goes out to the program, and it closes the frame: the body's
`defer`s run and its locals are released, as by a `return` (`vm.md`
§5.7). An object whose count reaches zero with its frame still
suspended — its `__drop__` was suppressed, as at program exit — releases
what the frame owns without running the body's defers. A swept one
only frees the frame, its references being the sweep's own to reclaim.

### 6.4 Why not a moving or fully precise collector

The collector is non-moving, because two of a moving collector's hard
prerequisites are unmet:

1. **Precise rooting.** A conservative root is, definitionally, "a
   word that might be a pointer" — such a root cannot be updated to
   point at an object's new location after a move, because the
   collector cannot be certain it was a pointer to begin with. Moving
   objects safely requires precise roots as a prerequisite, not
   something that can be added alongside conservatism.
2. **No raw pointers escaping to collector-uncooperative code.**
   Culebra hands raw pointers to C++ for Tensor and host
   interop, and the tagged-integer value representation (§4.5) stuffs
   pointers into plain integers — a representation LLVM's Statepoint
   mechanism, the standard way to make a JIT's roots precise, cannot
   track. This is the same reason CPython's, Lua's, and Ruby's
   default collectors all remain non-moving.

The throughput advantage moving *uniquely* provides — compaction, and
collection cost proportional to the number of survivors rather than
the size of the heap — is a second-order concern for Culebra today;
the slab allocator (§3) recovers most of a non-moving collector's
achievable throughput without paying either prerequisite. Moving
would require either measuring that heap fragmentation
is a real, material cost, or a separate redesign of raw-pointer
interop behind handles or pinning.

`CULEBRA_GC_PRECISE_ONLY=1` and `CULEBRA_GC_ORACLE=1` are development
modes for that question: the first collects from the precise
(non-stack) roots alone, the second measures how much of the
conservative live set the precise roots already cover.

### 6.5 Safepoints on wasm

On wasm the soundness argument of §6.2 is false: wasm locals — the
register file values actually live in — sit outside linear memory, and
no register flush spills them there. An allocation site is therefore never a
safe place to collect: the object just allocated, and any value a
runtime helper holds only in a local, are invisible to the scan.

Under `gc::kDeferToSafepoint` (on for `__EMSCRIPTEN__` only), no
collection runs inline. A threshold trip sets a pending flag, and the
bytecode executor polls `Heap::safepoint_collect()` at its instruction
boundaries, where every live value of every frame sits in a register
window — a linear-memory array the scan does see. One hazard survives
the move: a helper suspended *between* two VM frames (an iterator op
whose callback is running) may hold the only reference in its own
locals. The invariant is **no collection while any such frame is on
the stack**, enforced at one choke point: every helper-to-user call
passes through `_jit_invoke` (`rt/value.inc.h`), whose
`SafepointUnsafeScope` defers the poll for the call's duration. The
dispatch sites audited to keep callee, receiver and arguments in
registers for the whole call use `_jit_invoke_rooted` and stay
collectable — which is what keeps a `Canvas.run` game loop collecting
every tick. The marking is fail-safe by construction: an unaudited new
call path only defers collection until the next eligible poll; memory
grows, nothing is freed wrongly. Explicit collects (`GC.stat`) run only under the
same conditions. On native builds the whole protocol folds away.

### 6.6 Safety devices

- `CULEBRA_GC_STRESS=1` collects on every allocation (§5.4).
- `CULEBRA_GC_REFS=1` makes every collection refcount-seeded (§6.2).
  `just test` sweeps the test files under it with `CULEBRA_GC_STRESS=1`
  on both lanes, and runs the difftest corpus under it with each record
  carrying `rc_objects`, so the two engines are held to the same
  refcounts. A test file whose leading comment says
  `# gc-stress: skip — <why>` stays out of that sweep and runs on every
  other lane: a file that repeats paths the rest of the corpus already
  takes through the collector, at a cost the per-file timeout cannot
  hold when every allocation collects the whole heap. Each run in the
  sweep is also held to a CPU budget, so a file whose cost grows with
  its live heap fails by name before it reaches the timeout.
- `GC.stat()` exposes `live_objects`, `rc_objects` (refcounted objects
  only — the count the leak fuzzer watches) and `heap_bytes` for
  diagnostic use; `CULEBRA_GC_BIRTH_SITE=1` records an allocation
  backtrace per object for the leak audit's report.
- `CULEBRA_GC_TRACE=1` prints one line per collection to stderr, which
  `GC.stat()` cannot give since it collects itself. The fields, in order:
  the heap (one per runtime, so an isolate's collections are told from
  the main thread's), the collection's number on that heap, when it
  started on the clock `Time.monotonic()` reads, what set it off
  (`count` or `bytes`, the two triggers of §6.3, or `explicit`), the
  roots (§6.2: `conservative`, `refcounts`, or `precise` under
  `CULEBRA_GC_PRECISE_ONLY`), how long the program stopped and how much of that was
  marking, and the objects and bytes registered before and after:

  ```text
  [gc-trace] heap=1 n=2 t=0.0176s trigger=bytes roots=conservative pause=0.09ms mark=0.09ms objects=6->2 bytes=5242973->1048633
  ```
- The leak-regression checks of §5 form the memory acceptance check.

The collector's own C++ implementation follows the same discipline it
enforces on generated code: its teardown is an ordinary struct
destructor, stop-the-world coordination is a scope guard
(`CollectPause`), and global root registration is scope-lifetime — no
hand-paired setup/teardown calls anywhere in its own implementation
either.

### 6.7 A future generational layer

The current collector is non-generational and correct as it stands; a
generational layer (a young generation collected far more often than
an old one, with a remembered set bridging the two) is a pure
throughput optimization, worth adding only once the non-generational
baseline is measured to need it — not before. Its one hard
requirement, recorded here because it constrains any future
implementation rather than because it exists yet: every store of a
heap value into an already-old object's field must be recorded by a
write barrier in a remembered set. Without one, a minor collection
that only traces the young generation could free a young object that
is reachable solely through such an old-to-young edge.

## 7. Design lineage

The ownership discipline in §4 does not adopt any single existing
system wholesale — Culebra's codegen has no borrow checker of its
own, and it lowers a dynamically typed bytecode rather than a
functional IR with whole-program type inference, so none of the
systems below transfers directly. Each contributes one structural
idea:

| System | What this design takes from it |
|---|---|
| Rust (affine ownership, `Drop`) | Move-or-consume as the fundamental value discipline; a borrow is categorically never freed |
| C++ RAII | The implementation vehicle itself — a handle whose destructor emits the release, correct automatically across early returns and exceptions |
| Swift ARC | The idea of *deriving* retain/release placement from one uniform convention, rather than hand-placing each site |
| CPython (`gc_refs`) | The reference-accounting classifier of §5.1, and the pre-sweep finalization pass (PEP 442) |
| Perceus (Koka) | The closest structural match among precise, deterministic-drop reference-counting designs |
| Nim (ORC) | Validation that "RC plus a cycle-collecting backstop" is a viable combination to ship, not merely a theoretical compromise |
| Boehm, Ruby | The conservative root scan of §6.2 and the soundness argument behind it |
| MLIR / Swift SIL ownership | The end state this design is oriented toward: ownership as a property an intermediate representation can check, not a comment-level convention a reviewer has to enforce by inspection |

The converged shape — the compiler derives every retain/release
placement from a uniform convention, and no codegen path hand-writes
one — is what the bytecode compiler does for the instruction stream and
what §4 implements for the lowering, using C++ RAII handles layered over
LLVM IR generation.
