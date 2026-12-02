#pragma once

// The bytecode VM (docs/internals/vm.md): a register-based, RC-explicit,
// lowering-friendly bytecode; a compiler whose front end is the shared
// FnAnalysis (fn_analysis.h); and the executor — the default engine — running
// on the shared runtime value model (rt.h). The same bytecode's other
// consumer, the LLVM lowering that `--jit` and `culebra build` (AOT) compile,
// lives in vm_lowering.h; this header needs no LLVM, so it is the engine of a
// build without the JIT. `--vm` names the executor explicitly and `--vm-dump`
// prints the bytecode. The format is an in-memory contract only: a construct
// the compiler cannot express is a compile-time "VmError", never a fallback.

#include <vm/builtin_signatures.h>
#include <frontend/fn_analysis.h>
#include <frontend/scope_check.h>
#include <frontend/module_loader.h>
#include <frontend/parser.h>
#include <base/range_bounds.h>
#include <rt/rt.h>  // the shared value model and runtime helpers
#include <base/shared.h>
#include <stdlib/bindings.h>  // culebra_runtime_println + the rt::println decl hook

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace culebra::vm {

// The frame's slot budget. Nothing about the format needs one — an
// instruction's operands are int32, and both engines size their register
// window from the chunk's own `num_slots` — so this only bounds how much
// machine stack one executor frame may claim (16 bytes a slot). It was 256
// while the compiled lanes were opt-in, which measurement says is inside the
// range real programs use: the leak battery's pattern file wants 382 and the
// widest file in tests/ wants 253. A top level is what grows (its slots count
// its bindings and temps) and a top level does not recurse, so the frames that
// can approach this are the ones that only ever exist once; a recursive
// function's own frame stays small. Exceeding it is still a clean VmError
// rather than a stack overflow.
inline constexpr int32_t kMaxSlots = 8192;
// How deeply one frame may nest lexical scopes: each one takes an entry in
// the frame's owned-mark array (Op::OwnedMark).
// Now that each frame's mark array is sized from its own owned_depths (see
// run_frame), this bounds only the frame that actually nests that deep — and
// 64 was inside the range a program may ask for, which the interpreter accepts
// without a limit at all.
inline constexpr int32_t kMaxOwnedDepth = 1024;

// One fixed-width instruction. Registers are frame slots holding JitValue.
// RC is explicit in the stream (vm.md §5.2): the compiler emits the retaining
// copy and the Release; the VM and the LLVM lowering only execute them.
// Constants are scalars or chunk-owned strings — neither is refcounted — so
// LoadConst is a raw copy; Array is the slice's RC-real type, and its +1
// flows through the same Take/Release discipline as everything else.
enum class Op : uint8_t {
  LoadConst,   // regs[a] = consts[b]
  Move,        // regs[a] = regs[b] (raw copy; a borrow is MoveRetain)
  Take,        // regs[a] = regs[b]; regs[b] = nil (ownership transfer)
  Release,     // release regs[a]; regs[a] = nil — destructive, so every slot
               // has one owner and sweeps cannot double-release
  Neg,         // regs[a] = -regs[b]: Long inline, else num_neg (line/col)
  Not,         // regs[a] = !to_bool(regs[b]) — strict Bool truthiness
  Add,         // regs[a] = regs[b] + regs[c]; these five mirror the JIT's
  Sub,         // emit_binop_dispatch: both-Long inline (wrapping; Div/Mod
  Mul,         // zero-guarded), both-numeric via double, else the num_*
  Div,         // runtime helper (string concat, __op__ dispatch, TypeError)
  Mod,         // with the instruction's line/col from the position table.
               // d=1 marks a compound-assignment step: a Tensor lhs mutates
               // in place through the num_inplace_*_borrow twin (interp's
               // try_tensor_inplace / the JIT's emit_arith_step(inplace)),
               // observable through aliases. Mod has no in-place form.
  Pow,         // regs[a] = regs[b] ** regs[c] via num_pow_borrow — no inline
               // fast path (the AST JIT's generic tail is the same call; its
               // literal-exponent peepholes are numeric-guarded, so every
               // input agrees with the helper)
  JumpIfSame,  // jump to b when regs[a] is a Tensor and regs[c] holds the very
               // same handle: the compound step mutated its receiver in place
               // rather than producing a new value, so the assignment rebinds
               // nothing and the target's mutability does not gate it (the
               // interp returns before env->assign; the JIT branches around
               // its compound.rebind block on the same test).
  MatMul,      // regs[a] = regs[b] @ regs[c] via num_matmul_borrow. `@` has
               // no numeric meaning and no in-place form (the result's shape
               // is not the lhs's), so `@=` steps through this op too: it is
               // always a `__matmul__` dispatch, and a TypeError otherwise.
  BitAnd,      // regs[a] = regs[b] & regs[c]; the five bitwise ops are
  BitOr,       // Long-only — anything else raises the typed TypeError
  BitXor,      // ("expected Long, got X", lhs reported first), matching
  Shl,         // emit_bitwise_step. Shift counts mask to the low 6 bits;
  Shr,         // `<<` wraps (unsigned shift), `>>` is arithmetic.
  BitNot,      // regs[a] = ~regs[b], Long-only like the binary five
  Eq,          // regs[a] = Bool(regs[b] == regs[c]): both-Long inline,
  Ne,          // both-numeric via double (the helper's own promotion), else
  Lt,          // value_equal; the ordering ops below go the same three ways,
  Le,          // their helpers value_{less,leq,greater,geq} (line/col-
  Gt,          // carrying, matching the interp's nil-ordering and __lt__
  Ge,          // dispatch)
  ArrayNew,    // regs[a] = fresh empty Array (+1)
  ArrayAppend, // append regs[c] into array regs[a] at index b; regs[c] = nil
               // (the array absorbs the +1, mirroring compile_array)
  ArrayPush,   // append regs[b] to array regs[a] — a spread-mode literal's
               // non-spread element, where the running index no longer
               // aligns (compile_array's has_spread switch); the array
               // absorbs the +1, regs[b] = nil
  ArrayExtend, // splice regs[b]'s elements into array regs[a] (`...x`).
               // array_extend borrows the source (retaining each copied
               // element) — the register keeps its +1; a non-Array/Tuple/Set
               // source raises the typed TypeError with this instruction's
               // line/col (the spread element's position)
  ArrayResize, // sized-literal prefill: resize array regs[a] to regs[b]
               // (strict Long, else "expected Long"; a negative count is
               // ValueError) filling with regs[c], or nil when c == -1.
               // The default is borrowed — each filled slot retains its own
               // alias ref. Positioned at the count expression's node.
  TupleNew,    // regs[a] = fresh empty Tuple (+1) with room for b elements
  TuplePush,   // append regs[b] into tuple regs[a]; regs[b] = nil (absorbed)
  ObjectNew,   // regs[a] = fresh empty Object (+1)
  ObjectNewShaped, // regs[a] = fresh Object (+1) whose Shape and (nil,
               // immutable) slots are pre-built from
               // chunk.object_shape_specs[b]'s static key list — emitted
               // instead of ObjectNew only when every property of a literal
               // is a plain IDENTIFIER key (compile_object's eligibility
               // check), so the ObjectSet run that follows always finds its
               // slot already present and never calls transition_add. See
               // culebra_runtime_object_new_shaped.
  ObjectSet,   // an IDENTIFIER/shorthand property: regs[a].consts[c] =
               // regs[b] (absorbed), consts[c] mutable iff d — object_set
               // with is_init=true, so a duplicate key (or a later spread)
               // overwrites last-wins like the interp's initialize, rather
               // than tripping the immutable-entry guard meant for `o.x = v`.
               // A well-known name (next/has_next/iter/drop) validates the
               // contract and throws positionless; compile_object emits
               // SetOpPos with the literal's own position right before,
               // only for those four names (emit_object_set's condition).
  SlotInit,    // ObjectSet for a literal built by ObjectNewShaped: the
               // slot for consts[c] already exists at the index the same key
               // list gives, so regs[a].slots[index] = regs[b] (absorbed)
               // with the identical is_init semantics and no name lookup.
               // d packs index, mutability and the name-keyed checks
               // (Chunk::encode_slot_init).
  ObjectSetAny,// a non-IDENTIFIER literal key (String/Float/Number/Nil/Bool/
               // Tuple): regs[a][regs[b]] = regs[c] (both absorbed), mutable
               // iff d — object_set_any with is_init=true. Hashing an
               // unhashable key throws positionless; compile_object always
               // publishes SetOpPos with the literal's own position right
               // before (also covers a well-known String-literal key, e.g.
               // `{"next": 5}`, which routes through the same contract
               // check as the IDENTIFIER path).
  ObjectMerge, // `{...obj}`: merge regs[b]'s entries into regs[a] (later
               // keys win); object_merge borrows the source (retaining each
               // copied entry, is_init=true so it can override an already-
               // immutable key) — the register keeps its +1. A non-Object
               // source raises the typed TypeError at this instruction's
               // position, which compile_object stamps at the SPREAD_ELEM
               // node (compile_array's ArrayExtend precedent), not the
               // literal's own position.
  ModReg,      // hand the runtime module table regs[a] — a dependency
               // module's export Object — under the absolute path consts[b],
               // absorbing the register's +1 (module_register). The importing
               // module's ModGet reads it back out by the same key, which is
               // why both spell the path the way resolve_module_path does.
  ModGet,      // regs[a] = the export Object registered for the absolute path
               // consts[b], as a fresh +1 (module_get). A path nothing
               // registered is an ImportError at this instruction — the
               // loader makes that unreachable from a normal run, since it
               // walks every `import` before any of them compiles.
  RangeNew,    // regs[a] = fresh Range object (+1) from the contiguous run
               // regs[b..b+2] = start, end, step (start/end Long or Float —
               // ChkNum ran right after each compiled; step Long via ChkLong,
               // or a LoadConst 1). c packs has_start | has_end<<1 |
               // inclusive<<2 (an absent endpoint's slot is unread).
               // make_range only allocates — never throws.
  ChkLong,     // if regs[a].tag != Long, throw the typed TypeError
               // ("expected Long, got X") at this instruction's position —
               // a range step's check, and a counted for-in's endpoints',
               // emitted between compiles so `for i in 0.5..t()` throws
               // before t() runs (the JIT's value_to_long-after-each-compile
               // order).
  ChkNum,      // ChkLong's shape for a range endpoint: throws "expected
               // Long or Float, got X" unless regs[a] is numeric.
  NilChk,      // `expr!!`: if regs[a] is nil, throw NilError at this
               // instruction's position (the `!!` token — both backends'
               // anchor, unlike the index errors' chain-head). Usually
               // falls through; the value passes unchanged.
  Index,       // regs[a] = regs[b][regs[c]] (+1), culebra_runtime_index_get
               // on every lane. A range-valued key
               // (is_range — the full-shape gate) slices the receiver via
               // culebra_runtime_slice (Array copy / String view / Tuple
               // new tuple, else "expected Array"), checked before the
               // receiver dispatch. Otherwise the point read: Array/Tuple
               // by Long key (a negative index counts from the end), Object
               // by value key (object_get_any — KeyError on a plain-dict
               // miss), else "expected Array". The key stays register-owned
               // (a retain feeds the consuming Object helper).
  IndexWr,     // like Index, but the write-context read of `a[i] op= v`:
               // the JIT's compound set dispatch — Array-only (a Tuple is
               // not writable) with array_set's bounds rule (a negative
               // index is IndexError, never normalized), Object unchanged.
  IndexCo,     // regs[a] = current value for `a[i] ??= v`: the Array arm
               // reads like IndexWr; the Object arm passes the nc
               // receiver-kind rejects, then object_get_for_coalesce —
               // a plain-dict miss is nil (the write test), not KeyError.
  IndexSet,    // regs[a][regs[b]] = regs[c]: Array by Long via array_set,
               // Object via object_set_any (runtime-inserted slots default
               // mutable, is_init=false), else "expected Array". The value
               // stays register-owned (a retain feeds the consuming store),
               // so the assignment expression still reads it afterwards.
  PropSet,     // regs[a].prop_sites[c] = regs[b]: object_set with is_init=false
               // (an existing slot's mut flag decides; a fresh slot defaults
               // mutable). A non-Object receiver is the write reject's
               // TypeError ("cannot set 'k' on T", member_set_reject, both
               // backends'). The value stays register-owned
               // (IndexSet's retain-feeds-the-store rule). All throws carry
               // this instruction's position (the assignment statement)
               // except the well-known contract on insert, which is
               // positionless — compile emits SetOpPos right before, for
               // those four names only (the ObjectSet literal's condition) —
               // and a packed field's own error, which anchors at the DOT
               // node (packed line<<32|col in consts[d], as PropWr's miss).
  PropWr,      // regs[a] = property prop_sites[c] of regs[b], the write-context
               // read of `o.k op= v`: receiver gate as PropSet, then the
               // Shared-view ImmutableError (ahead of the existence check,
               // the interp's order), then the missing-property
               // AttributeError — anchored at the DOT node (every other
               // throw here uses the statement, this instruction's own
               // stamp). The hit is a raw retained view (+1), never bound.
               // `d` is Chunk::PropWrOperand.
  PropCo,      // regs[a] = current value for `o.k ??= v`: receiver gate,
               // then the nc receiver-kind rejects (Shared view / packed
               // field, at the statement), then a plain property read — a
               // miss is nil (the JumpIfNotNil write test), and a closed
               // namespace's unknown member raises its AttributeError at
               // the DOT node (consts[d], the interp's
               // reject_namespace_write anchor) before the RHS ever runs.
  NsWrChk,     // the plain `o.k = v` namespace-typo check: when regs[a] is
               // an Object, culebra_runtime_check_namespace_write raises
               // AttributeError at this instruction's position (the DOT
               // node) for a closed namespace's unknown member. A
               // non-Object receiver falls through silently — PropSet's
               // receiver gate reports it, same observable order.
  PropVal,     // regs[a] = property prop_sites[c] of regs[b], read AS A VALUE
               // (+1) — a bare `x.name`, the JIT's non-call DOT arm. Function
               // introspection on a Function receiver, otherwise
               // culebra_runtime_prop_value (own slot then proto on an
               // Object, a container's miss as nil, a scalar's TypeError,
               // then bind_method_value): a function-valued property comes
               // back bound to its receiver, a getter fires.
               // Stamped at the chain head, both backends' anchor for the
               // read's errors.
  BareMethChk, // the bare built-in method reject: when regs[a] is nil, let
               // culebra_runtime_bare_builtin_reject decide from the interp's
               // own tables whether regs[b] would have dispatched consts[c]
               // as a built-in method — `let m = 'ab'.size` is a TypeError
               // on every backend, any other miss (a property of that name
               // included, even nil-valued) stays nil.
               // Emitted only for a built-in method name, and not for a
               // declared scalar field, which is never nil; stamped at the
               // DOT node: the method name's own position, NOT the chain
               // head.
  MethGate,    // the gate a built-in method call passes before any argument
               // evaluates: regs[a] = the user-defined method shadowing the
               // built-in, or the TAG_NO_SELF sentinel when the built-in
               // itself answers. An Object receiver is asked first — the read
               // is emit_property_get's, so a namespace's unknown member
               // raises its AttributeError right here, and the shadow test is
               // compile_user_method_over_builtin's checkBB (a Function-valued
               // read, an own/proto slot of the name, or a Shared view of a
               // dict-builtin name). Every other receiver takes the built-in,
               // whose receiver gate (specs[d]'s tag mask, else the
               // resolution error) runs here too — ahead of the arguments,
               // both backends' order: `(5).repeat(boom())` never evaluates
               // boom(). prop_sites[c] names the method; positioned at the
               // chain head, where both backends anchor a receiver's failure.
  ChkParam,    // a built-in parameter's declared-type check: unless regs[b]
               // (MethGate's gate slot) still holds the sentinel — a user
               // method binds by its own signature, not the built-in's —
               // check regs[a] against parameter d of spec c and raise the
               // interp binder's wording at this instruction's position: the
               // argument's own node. A polymorphic built-in declares the
               // parameter per receiver arm, so the spec's own mask decides
               // whether the check covers regs[b+1] (the receiver) at all:
               // `'ab'.contains(x)` wants StringLike, `[1].contains(x)` takes
               // anything.
  CallRecv,    // the receiver a method call hands over, filtered through
               // culebra_runtime_call_receiver: a promoted body local named
               // by an own slot of a lowering's state object is storage, so
               // calling it passes no receiver. regs[a] is the run head,
               // consts[c] the property name; the drop releases in place.
  CbType,      // a callback parameter's declared `Function` type, checked on
               // its own so a keyword-only sibling's check cannot answer
               // first (`sorted_by(5, reverse: 5)` names `f`, the parameter
               // the binder reaches first). regs[a] is the callback, regs[b]
               // MethGate's gate slot, consts[c] the parameter name. The
               // arity half stays inside the sorter, where interp's own body
               // checks it. Positioned at the callback's argument.
  ArityChk,    // the count-based ArityError a receiver owes when it resolves
               // this name at a DIFFERENT arity than the one written — the
               // one case a miss must not report as "expected Function, got
               // Nil" (`'ab'.count()` is String.count(sub) called wrong, not
               // the iterator's count). regs[a] is MethGate's gate slot,
               // regs[a+1] the receiver, c the spec: only emitted where the
               // table itself holds a rival arity for the name, and it runs
               // BEFORE the arguments, where the interp's own check sits.
               // Positioned at the ARGUMENTS node, interp's anchor for every
               // count-based built-in ArityError.
  BMeth,       // regs[a] = the built-in of BMethSpec row c over the run at
               // b: regs[b] is MethGate's gate slot, regs[b+1] the receiver,
               // and regs[b+2..) the row's nargs arguments, defaults already
               // materialized. A gate slot holding anything but the sentinel
               // is the shadowing user method, called through the JitFn ABI
               // exactly as CallM does with only the argc the call wrote
               // (consuming receiver and args; a non-Function there is the
               // interp's "expected Function, got Long"). The built-in arm
               // BORROWS the receiver and the arguments — the statement sweep
               // stays their sole releaser — and yields a fresh +1.
  PropRaw,     // regs[a] = the raw property view of prop_sites[c] on regs[b],
               // retained (+1) — the callee half of `x.m(...)`. Unlike
               // PropVal it neither binds `self` into a wrapper nor runs the
               // bare-method reject: CallM passes the receiver as `self`
               // itself, compile_method_call's property tail.
  HasProp,     // regs[a] = Bool: does regs[b] resolve consts[c] as a property
               // of its own? The UFCS gate. `d` carries the static half
               // — the tags whose own built-in table binds the name, plus
               // kHasPropIterBit for an iterator-protocol name, or
               // kHasPropPlainObjBit in place of the Object tag bit for a name
               // a sequence lacks (`size`) — and the Object
               // arm is probed here: an own/proto slot, a conforming
               // instance's trait default, or a closed namespace (which
               // answers every name itself). Nothrow.
  UfcsTakes,   // regs[a] = Bool: is regs[b] a Function whose first parameter
               // accepts regs[c]? The second half of the UFCS gate
               // (culebra_runtime_ufcs_takes): a free function whose
               // annotation rejects the receiver is no candidate, so the
               // call is the ordinary method miss. Nothrow.
  Drop,        // regs[a] = nil, running regs[b]'s release hook through the
               // at-most-once guard (culebra_runtime_explicit_drop). The
               // receiver is borrowed. An explicit release only (DropChk
               // said yes) — the automatic one rides the scope ladder.
  DropChk,     // regs[a] = Bool: is `regs[b].__drop__()` (c = 0) or
               // `regs[b].drop()` (c = 1) the guard above? An instance with
               // a release hook says yes to the first, and to the second
               // when it resolves no `drop` of its own. What a declaration
               // binds (a class object, an enum's, a namespace) is no part
               // of the instance protocol, and everything that says no gets
               // an ordinary member call. Nothrow.
  ClsParamsChk,  // regs[a] = Bool: is regs[b] a class instance with no
               // `parameters` of its own (own/proto slot or trait default)?
               // That is exactly when the synthesized walker below answers,
               // and its negation hands the call to the ordinary gate.
  ClsParamsWalk,  // regs[a] = the synthesized `parameters()` of the class
               // instance regs[b] — a flat Array of the fields that hold
               // class instances (culebra_runtime_class_parameters_walk).
               // Borrows the receiver.
  SeqChk,      // destructuring gate: unless regs[a] is an Array or Tuple of
               // exactly c elements (d=0) — at least c, when the pattern has
               // a `...rest` (d=1) — pc = b. One JitArray backs both tags, so
               // either pattern form matches either value, the unification
               // interp's indexed_sequence applies. Never throws.
  SeqGet,      // regs[a] = element c of the sequence regs[b], retained (+1);
               // a negative c counts back from the end, which is where a
               // post-rest element sits. Not the language's `a[i]`: a SeqChk
               // has already fixed the shape and the length, so this reads a
               // slot that exists and raises nothing.
  SeqRest,     // regs[a] = a fresh Array (+1) holding regs[b]'s elements from
               // c up to size - d — a `...rest` tail, bounded by the same
               // SeqChk minimum.
  ObjGet,      // unless regs[c] is an Object holding key consts[d], pc = b;
               // otherwise regs[a] = that property (+1). One op for an object
               // pattern entry's presence test and its read.
  ObjPlain,    // unless regs[c] is a plain Object (not a class instance or a
               // handle), pc = b: an object pattern with a `...rest` tests
               // this, and builds nothing.
  ObjRest,     // regs[a] = a fresh Object (+1) of the plain Object regs[c]'s
               // entries whose key is not one of the names in consts[d]
               // (`;` separated) — an object pattern's `...rest`, after the
               // ObjPlain test.
  DestrErr,    // throw the destructure mismatch ValueError at this
               // instruction's position — stamped at the DESTRUCTURE_ASSIGN
               // node, where the other backends anchor it. Never falls
               // through.
  Jump,        // pc = a
  JumpIfFalse, // if !to_bool(regs[a]) pc = b (strict Bool truthiness)
  JumpIfTrue,  // if to_bool(regs[a]) pc = b
  JumpIfNotNil,// if regs[a].tag != TAG_NIL pc = b (`??` short-circuit)
  JumpIfNil,   // if regs[a].tag == TAG_NIL pc = b — a `?[` receiver guard:
               // the target is the chain's merge point, so a nil receiver
               // collapses the whole remaining postfix chain (key
               // expressions included) to nil, both backends' safe-nav
  JumpIfTag,   // if regs[a].tag == c pc = b — a pattern's tag gate; a
               // match test never throws, so it carries no position

  MakeClosure, // regs[a] = new closure (+1) over function chunk b. In the
               // executor its fn_ptr is Exec::trampoline, which finds the
               // chunk behind the closure's meta (VmChunkRef); in the
               // lowered module it is the chunk's native function. The
               // chunk's capture_src_slots fill the captures with retained
               // cell pointers from this frame.
  Call,        // regs[a] = call regs[b] with args regs[c..c+d). Publishes
               // the call site (set_call_site), checks TAG_FUNC (else the
               // interp's "expected Function" TypeError), and goes through
               // the JitFn ABI — the callee takes ownership of each arg, so
               // the arg slots are nil'd after the call.
  CallM,       // regs[a] = call regs[b] with self = regs[c] and args
               // regs[c+1..c+1+d) — one contiguous run whose head is the
               // receiver. Same JitFn ABI as Call (the callee consumes the
               // receiver and every arg, so the whole run is nil'd after),
               // and the same TAG_FUNC check — which is where a missing
               // method surfaces, as "expected Function, got Nil" and the
               // name the site read (Chunk::call_names).
  CallKw,      // regs[a] = call regs[b] with the keyword-carrying argument
               // list described by kwcalls[d] over the run at c: the
               // receiver (when the spec says so), then the positionals,
               // the keyword values and the `**` operands, each kind in its
               // own stretch. The runtime resolver binds names against the
               // callee's parameter metadata and consumes every value, so
               // the whole run is nil'd after — Call's contract, one
               // resolver deeper.
  RaiseErr,    // throw consts[b] (kind) / consts[c] (message) at this
               // instruction's position. For an error the compiler can see
               // but the language raises when control reaches it — a
               // repeated keyword argument, say — so it stays catchable.
  Ret,         // return regs[a] from the frame (+1 transfers to the caller)
  CellNew,     // regs[a] = new JitCell absorbing regs[b]'s +1; regs[b] = nil.
               // Releases the cell previously in regs[a] (null on first run —
               // a loop's per-iteration redeclaration).
               // The cell pointer rides the reg as a Long, so the plain
               // Release/MoveRetain ops are no-ops on it; only CellRelease
               // touches the cell's refcount.
  CellGet,     // regs[a] = cell(regs[b])->value, retained (+1) — load_slot
  CellSet,     // cell(regs[a])->value = regs[b] (absorbs the +1, releases the
               // old value after the store, like store_slot); regs[b] = nil
  CellRelease, // release cell regs[a]; regs[a] = nil — an owned cell slot's
               // scope exit (borrowed capture slots take the no-op Release)
  BindCapture, // regs[a] = closure's captures[b] as a borrowed cell pointer
  ImmutErr,    // throw ImmutableError for name consts[a] (runtime, after the
               // RHS evaluated — `if false { x = 1 }` stays silent, interp
               // parity); never falls through
  UnboundErr,  // if regs[a] is the unbound sentinel (TAG_NO_SELF), throw
               // NameError for name consts[b] — the read guard on a `fn
               // name` dispatcher cell read before its decl statement ran
               // (the JIT's emit_unbound_value_guard). Usually falls through.
               // c: regs[a] is the CELL, so the sentinel to test is the
               // value inside it (a borrowed callee, which never copies).
  MultifnReg,  // regs[a] = dispatcher (+1) after registering closure regs[b]
               // as one of its overloads. regs[c] (c >= 0) is the dispatcher
               // an earlier arm of this same declaration installed, borrowed —
               // c = -1 mints a fresh dispatcher over a fresh table, which is
               // what makes a re-run declaration keep its own overloads. d =
               // the body's chunk index, supplying the display name and the
               // param_names the registry records (types stay null — arity-only
               // dispatch in the slice). The registry absorbs the body's +1;
               // regs[b] = nil.
  MfSelf,      // regs[a] = this frame's multifn self-handle: the dispatcher
               // the executing body was registered into (+1), or the unbound
               // sentinel if it outlived it (culebra_runtime_multifn_self).
               // Prologue-only; the binding it feeds is lazy, so reads guard
               // the sentinel with the usual NameError.
  ClsSelf,     // regs[a] = the class a member frame runs for: the receiver
               // regs[b]'s class object (an instance's JitObject::cls, or
               // the receiver itself when a static's), +1, or the unbound
               // sentinel with no receiver of the kind
               // (culebra_runtime_class_self). Prologue-only, like MfSelf.
  WkErr,       // throw the well-known-property contract error for name
               // consts[a] — a class member or a trait default that breaks
               // the contract. Positionless, so a SetOpPos at the member's
               // name precedes it. Never falls through.
  ClassMeta,   // regs[a] = the shared class meta Object (+1) built from the
               // method closures in the run regs[b .. b+c), named by the
               // chunk's name table d (build_class_meta). object_set
               // consumes every closure's +1 — including on the
               // well-known-contract throw, which is positionless, so a
               // SetOpPos stamped at the CLASS_DECL precedes it — so the
               // whole run is nil'd.
  DeriveFn,    // regs[a] = a captureless closure (+1) over the shared runtime
               // thunk for @derive kind b (0=eq/1=hash/2=to_s/3=cmp —
               // culebra_runtime_make_derived_method). Emitted into the class
               // meta's method run alongside the user methods, so dispatch
               // and Set/Object key lookup find it the same way. nothrow.
  RegPack,     // register the @packable byte layout of class consts[a] from
               // the "name:Type;…" spec consts[b] (culebra_runtime_register_
               // packable), at the declaration — the layout must land in the
               // running process, which under AOT is not the compiling one —
               // and on the class object regs[c] (borrowed), whose meta keeps
               // its own copy. The field types are lint-validated, so
               // nothrow. d=1 reads the spec as an enum's tagged union
               // instead (no c).
  EnumVariant, // bind one variant of enum consts[d], named consts[c], on
               // the enum namespace regs[a], immutable: with arity b=0 the
               // singleton instance it always is, otherwise the constructor
               // closure that builds one from b positional payload fields
               // (culebra_runtime_enum_define_variant). Either way the
               // variant's meta names the namespace weakly, for `class_of`.
  TypeMatch,   // a pattern's type test: unless regs[a] satisfies the type
               // name consts[c] (culebra_runtime_type_matches — a class tag,
               // an enum's variant or parent, a trait's conformance, `T?`,
               // `fn(…) -> R`), jump to b. With d set it is a constructor
               // pattern's head instead (culebra_runtime_ctor_matches): the
               // class or variant that built an Object the pattern gated
               // on, which a built-in type's name (`Long(n)`) can name too.
  DeclMatch,   // unless regs[a] is an instance of a class the declaration
               // VmProgram::class_decls[c] built (its meta's
               // JitSpecialTable::class_decl), holding d fields
               // (culebra_runtime_is_of_decl), jump to b. What code compiled
               // against one declaration asks before it treats a value as
               // that declaration's instance; a different class of the same
               // name, nil, or one a second compile of the declaration
               // built all jump. Never throws, so it carries no position.
  ClassObj,    // regs[a] = fresh Object (+1) marked `is_class`, so `C(args)`
               // finds its `new`, holding the instance meta regs[b] (absorbs
               // its +1; regs[b] = nil) — object_new + mark_class
  BindStatic,  // bind regs[c] into class object regs[a] under name consts[b]
               // (object_bind_static — the raw emplace the class namespace
               // uses, so a member named `__drop__` stays an ordinary function
               // and the well-known contract does not apply). The slot
               // absorbs the +1; regs[c] = nil.
  MakeInst,    // regs[a] = a fresh instance (+1) of class consts[c]:
               // build_class_instance over the borrowed {meta, field-init,
               // new-body} triple at regs[b .. b+3), the constructor's
               // receiver regs[d] — the class object, which the instance
               // keeps a +1 on (JitObject::cls) — and the frame's own
               // argument run. The helper consumes every argument's +1 on
               // every exit (the body absorbs them, a default ctor releases
               // them), so the argument run is nil'd. Emitted as the whole
               // body of a synthetic constructor chunk.
  ValueBox,    // regs[a] = a fresh, frozen instance (+1) reboxing the run
               // at regs[b .. b+N) — N from value_box_specs[c]'s key count —
               // as that site's Chunk::ValueBoxSpec, built by the class
               // object regs[d] (borrowed), which the instance keeps a +1
               // on like one `new` made.
               // culebra_runtime_materialize_value; no `new`, no field-init,
               // nothing to run — the fields are already-computed scalars.
               // The run's own slots are a snapshot read: neither consumed
               // nor invalidated, so the binding keeps running afterward.
               // Emitted by Compiler::materialize_run at a boundary
               // value_ref_ok could not classify as run-native (an
               // ordinary call's argument, a container-literal element, a
               // container store) but could still keep unboxed everywhere
               // else — spec §15.8 "reboxing at boundaries".
  PropPeek,    // regs[a] = what regs[d] keeps as its own data property
               // prop_sites[c] (+1), or jump to b with regs[a] untouched: a
               // read that runs nothing — no getter, proto, trait default or
               // error (culebra_runtime_prop_peek). How a statement compiled
               // against a field's value class reads the field before it
               // settles which of its two versions runs (§5.3.6).
  ValueUnbox,  // regs[a .. a+c) = the c fields of the instance regs[b], its
               // slots in declaration order: the flat layout of the
               // declaration a DeclMatch just vouched for. Each is a scalar,
               // so no refcount moves.
  ValueStore,  // regs[a] = what the field holds after the store (+1): the run
               // regs[b .. b+s.n) written to regs[s.recv].prop_sites[c] as an
               // instance of the class of regs[s.box], the field's instance
               // the statement began with, laid out as it is,
               // s = value_store_specs[d] — culebra_runtime_value_store.
               // PropSet's checks and errors, at this instruction's position
               // (the member's at s.dot).
  FieldsInit,  // the declared, initializer-less fields of regs[a]'s class
               // (chunk.field_layout_specs[b]) appended in one step, each
               // holding its type's zero — the run of `self.x = zero` stores
               // a `new` body's prologue used to make one at a time. See
               // culebra_runtime_object_fields_init.
  FieldInit,   // run the field-init closure regs[a] on receiver regs[b]
               // (run_field_init; both borrowed). Emitted at the top of a
               // `new` body, after parameter binding — interp's timing, so
               // an arity error fires with no field side effects.
  SelfMerge,   // regs[a] = the frame's `self`: the ABI receiver regs[b]
               // when the call supplied one, else the value in the captured
               // cell regs[c] (rt::self_merge, +1 either way; regs[b] keeps
               // its own). Only a frame that captured an enclosing `self`
               // emits it — a method's own receiver arrives through the
               // chunk's self_slot.
  TraitReset,  // drop every registered default of trait consts[a]
               // (culebra_runtime_trait_defaults_reset). First instruction
               // of a trait declaration, so a re-declaration that drops a
               // default really drops it (the interp's defaults.clear()).
  TraitDefault,  // register closure regs[c] as trait consts[a]'s default
               // for method consts[b]
               // (culebra_runtime_register_trait_default). The registry
               // absorbs the +1; regs[c] = nil.
  TraitReg,    // install the contract of trait consts[a] from its
               // `name:arity:has_default;…` spec consts[b] and `Super;…`
               // list consts[c] (culebra_runtime_register_trait). Last
               // instruction of the declaration, where the interp's
               // register_trait sits: a well-known contract throw above
               // leaves the previous declaration's contract standing.
  PosSnap,     // regs[a] = the position a type error on argument index c
               // reports (c = -1: the return value), packed line<<32|col —
               // the call site, or the declaration position consts[b] when
               // the caller published none (culebra_runtime_param_pos).
               // Taken in the prologue: the body's own calls (and a default
               // expression's) overwrite the caller's position long before
               // the check runs.
  ChkTypeAt,   // check regs[a] against the type type_sites[b] in the context
               // consts[c] ("return value", "parameter 'x'"), reporting at
               // the position in regs[d] (PosSnap's snapshot) — or, with
               // d < 0, at this instruction's own position, which is what an
               // assignment's `x: T = e` annotation wants. The return check
               // is emitted before the frame's defers run, as the JIT's is.
  ChkArg,      // check regs[a] against the declared type type_sites[b] for
               // parameter consts[c] at argument index d, resolving the
               // report position on the FAILURE path
               // (culebra_runtime_type_check_param: the argument's own
               // expression, or the call site for a default-filled slot).
               // The eager form above is what a param after the first
               // default takes instead — user code has run by then.
  ArgTag,      // regs[a]'s tag is settled: b is the tag set (CulebraTagSet)
               // the entry check just accepted for this parameter (§14), so
               // every read below may take it as given. Emitted past the
               // check AND past the gate that skips it, so both routes reach
               // it. The executor reads tags off values and has nothing to
               // do; the JIT substitutes constants, which is what folds a
               // chain of built-in calls on the parameter
               // (`s.trim().size()`).
  JumpIfFilled,  // jump to b when regs[a] is a supplied argument; falls
               // through to the default expression when the prologue left
               // the slot TAG_UNFILLED.
  ArgsRest,    // regs[a] = the overflow arguments as a fresh Array: what the
               // caller passed past the last regular parameter. Their `+1`s
               // are the caller's transfer, taken over here (the prologue
               // leaves them alone for chunks that reach them), so the Array
               // is the sole owner. Backs `__ARGS__` and a named `*args`.
  KwRest,      // bind the `**rest` slot regs[a]: the keyword resolver's own
               // Object when it marked the slot (TAG_KWREST, retagged here),
               // and a fresh empty one otherwise. No positional can fill it —
               // whatever a plain call left at that index is an overflow
               // argument, already released by the prologue.
  RecEnter,    // count a frame (culebra_runtime_recursion_enter). a=1 is
               // this frame's own, emitted after the parameters bind so a
               // typed-param TypeError outranks RecursionError (the JIT
               // prologue's order); it also stashes the depth the frame's
               // handlers restore to. a=0 brackets a default expression,
               // which runs before the frame is counted and would otherwise
               // recurse uncounted — paired with RecLeave.
  RecLeave,    // uncount the default expression's frame. Skipped by a throw,
               // like the JIT's; the enclosing frame's restore corrects it.
  NsGet,       // regs[a] = stdlib global consts[b] (+1), resolved through
               // culebra_runtime_namespace_get — the per-Runtime cached
               // closure the JIT's emit_builtin_var_get slow path returns,
               // so `f == to_string` holds across reads. Compile-time
               // allowlisted; the resolver's NameError path is unreachable.
  SetOpPos,    // publish this instruction's line/col as the pending op
               // position (culebra_runtime_set_op_pos). Emitted before an
               // interpolation piece renders — stamped at the string
               // literal, so a positionless throw in the display walk
               // (nesting too deep) backfills there, the JIT's emit order.
  BoundPos,    // publish this instruction's line/col as the NEXT call's
               // boundary (culebra_runtime_set_call_boundary) — where a
               // positionless error escaping that call lands, the interp's
               // eval() boundary. Emitted at a UFCS site, stamped at the
               // postfix chain node, right before the Call (whose
               // set_call_site consumes the pending pair); every other call
               // shape leaves the boundary at its call site.
  Disp,        // regs[a] = display string of regs[b] (value_to_display,
               // borrow) — a bare `{expr}` piece. The result is a fresh
               // heap string: TAG_STRING, so outside RC entirely.
  Fmt,         // regs[a] = format_value(regs[b], spec) with this instruction's
               // line/col (the piece node's position — spec errors report
               // there) — a `{expr:spec}` piece. The spec is consts[c], or
               // regs[c] when d=1: a spec carrying its own `{field}`
               // (`"{s:>{w}}"`) is assembled at run time out of the same
               // literal/display pieces the other engines concatenate.
  StrCat,      // regs[a] = str_concat(regs[b], regs[c]); both operands are
               // Strings by construction (interpolation pieces)
  Throw,       // user `throw`: regs[a]'s +1 transfers to the thrown-value
               // carrier (culebra_runtime_throw); regs[a] is nil'd BEFORE the
               // raise so a handler's release ladder cannot double-release
               // the payload. Never falls through.
  Rethrow,     // a `catch` passing on what none of its clauses took: regs[a]
               // leaves as it was raised (culebra_runtime_rethrow_caught),
               // which regs[b] says — a user throw as the same value at its
               // position, an engine error as that error, an interrupt as
               // an interrupt. Hands over the `+1` and never falls through,
               // like Throw.
  CaughtPos,   // regs[a] = how the value this handler received was raised
               // (culebra_runtime_get_thrown_pos): a user throw's position,
               // packed line<<32|col, or the mark of an engine error. Taken
               // as the handler opens: a clause's guard can throw and catch
               // of its own before Rethrow reads it.
  DeferMark,   // regs[a] = defer-stack mark (a Long; culebra_runtime_
               // defer_mark). Frame marks are the chunk's first insn, so a
               // throw at any pc finds the slot populated.
  DeferPush,   // push closure regs[a] onto the global defer stack (borrow;
               // the runtime retains — compile_defer's push-then-drop)
  DeferRunTo,  // culebra_runtime_defer_run_to(regs[a]): pop and run every
               // defer above the mark, LIFO. A defer body that throws drops
               // the rest to the mark and propagates (interp/Swift order).
  ForOpen,     // open a for-in over the iterable in regs[a+kForIterable]:
               // switch on its tag, fill the cursor run at a, and park what
               // the protocol derives from and the iterator `iter()` returns
               // in the run's own slots (so every exit path releases them).
               // Throws for a non-iterable and for a broken protocol, both at
               // the iterable expression — this instruction's position.
  ForNext,     // advance the cursor at a: on a step, regs[a+kForElem] takes
               // the element's +1 and execution falls through; on a drained
               // iterator, jump to b. c/d carry the statement's line/col as
               // immediates (the step runs per iteration; no table search).
               // The element sits in that slot only until the binding below
               // takes it over, which is what makes the unwind ladder's
               // release of it exactly-once.
  ForDispose,  // close the iterator at a+kForIter if it carries `dispose`,
               // once (a's kForDisposed slot is the latch every exit path
               // shares). d=1 swallows a throwing dispose — docs §18.5 only
               // does that while an exception is already unwinding. Emitted
               // by the release ladders, at the rung that frees the iterator.
  ForPrep,     // control quad at base=a: {cur, end, step, exhausted}. Rejects
               // a zero step (ValueError at the range expression's position,
               // like rt::range_step_check), zeroes the exhausted slot, jumps
               // to the ForLoop at b.
  ForLoop,     // quad at a: constructs RangeBounds (range_bounds.h — the
               // sequence oracle all backends share; inclusive rides `d` as
               // a per-loop immediate); if !done(): take(), write back
               // cur/exhausted, release + rebind the loop var slot c, jump
               // to the body at b; else fall through.
  Println,     // culebra_runtime_println(regs[a])
  ToFloat,     // regs[a] = to_float(regs[b]), borrowing b: the two numeric
               // tags inline (a Float passes through, a Long widens), and
               // every other input — a String to parse, anything else to
               // reject — goes to to_float_any with the instruction's
               // line/col, so the parse and the TypeError stay identical
  NsCall,      // regs[a] = namespace function c (an NsFn) over the d
               // arguments in the run at b, all borrowed — the direct
               // `Math.f(args)` shape (compile_ns_call), reaching the
               // helper straight through culebra_runtime_ns_call with this
               // instruction's line/col; the lowering inlines the Float
               // family where the tag is numeric (emit_ns_call)
  Safepoint,   // interrupt poll — every loop back edge carries one
  DropSuppress,  // culebra_runtime_set_drop_suppressed(a): brackets the top
                 // level's own release ladder, whose bindings leak
                 // un-dropped at program exit (docs §17)
  BArity,        // the diagnostic a built-in method name owes when the table
                 // that resolves it on regs[a] would not bind this argument
                 // shape — one arm per receiver, baked from the interp's own
                 // parameter lists (builtin_call_verdict). Falls through
                 // for a receiver that does not resolve the name at all: the
                 // property read after it answers that one.
  LazyNsReg,     // record regs[b] as the builder of the lazy stdlib module
                 // named consts[c] — the `_lazy_ns_register` intrinsic the
                 // preamble splice emits, which is how a compiled lane
                 // reaches `Time` / `assert_eq` / `__Eff` at all
  FnHandle,      // regs[a] = the value-read of `fn` in a receiver frame: the
                 // wrapper binding regs[b] to the frame's own closure
                 // (regs[c] holds it), cached in regs[d]
  OwnedMark,     // marks[a] = the owned stack's next id, taken at scope
                 // entry. The marks are a small frame array of their own,
                 // indexed by the scope's static depth, NOT registers: a
                 // register a scope leaves behind gets reused, and a later
                 // generation of that index may be a cell — whose CellNew
                 // releases the previous generation blindly and would read
                 // this Long as a pointer. (Defer marks dodge that by being
                 // named slots their own ladder nils; there is no room for
                 // that here, since the exit reads its mark AFTER the ladder.)
  OwnedExit,     // resolve the owned region above marks[a] (deterministic
                 // drop for what refcounting alone cannot reclaim: escaped
                 // or cyclic resources). Emitted after the scope's release
                 // ladder, so anything held only by its bindings has
                 // already died the ordinary way.
  ReplCell,      // regs[a] = the REPL session's cell for name consts[b], as
                 // a Long. Minted holding the unbound sentinel on first
                 // reference, so reading a name no line has declared raises
                 // the same NameError a forward reference does. Borrowed:
                 // the session owns the cell for the whole session, which is
                 // what lets the closure one line builds and the line that
                 // later fills the name share it — and why the slot takes
                 // the ladder's plain (no-op) Release, like a capture's.
  ReplBind,      // record what name consts[b] means in the session now.
                 // a = 0 / 1: the declaration that just stored bound it
                 // `let` / `mut`, so a later line can take a `mut` back.
                 // a = 2: a plain `x = v` is about to store — the name's own
                 // mutability decides (ImmutableError when it has none), and
                 // an undeclared name is simply declared by the store that
                 // follows, unless c says the name is a built-in root
                 // binding, which is immutable (`println = 5`).
  DbgStmt,       // a statement boundary in user source, emitted only when the
                 // unit was compiled for debugging. a = 1 for the `debugger`
                 // statement, which breaks whether or not anything asked to
                 // stop here. With a debug session attached the instruction
                 // hands it this frame; with none (a plain `--debug` run) a
                 // forced one drops into the same minimal break the JIT's
                 // `debugger` compiles to.
  Halt,
  MoveRetain,    // regs[a] = regs[b]; retain it. A borrowed copy with a +1
                 // of its own (store_into's not-owned arm): the only way a
                 // retain reaches the stream. The elision pass turns it into
                 // a plain Move where the value cannot be refcounted.
  ReleaseMany,   // release and nil release_slots[a .. a+b), in that order.
                 // A scope's release ladder is one decision the compiler
                 // already made as a unit (docs §5.2.1). Emitted by the shape
                 // pass, never by the compiler, which keeps each Release
                 // readable in the source it comes from.
  // Generators, which keep their frame between resumes. `c` numbers the chunk's
  // suspension points from 1: the frame's state while it is suspended there,
  // and its run in the chunk's stack map (Chunk::gen_owned).
  GenStart,      // a generator fn's prologue ends here: the frame, parameters
                 // bound, moves to the heap and the call returns the object
                 // that resumes it (rt/gen.inc.h). On resume regs[b] says
                 // whether the generator is being closed, as Yield's does.
  Yield,         // suspend the frame: regs[a]'s +1 goes to whoever resumed it.
                 // On resume regs[b] = Bool, true when the generator is being
                 // closed: the compiler follows it with the frame's exit
                 // (Compiler::emit_gen_suspend)
};

struct Insn {
  Op op;
  int32_t a = 0, b = 0, c = 0, d = 0;
};

// --- What each op does to the frame's registers ------------------------------
//
// One row per op, in the enum's order (checked below), so a new op cannot
// exist without saying what it does. The bytecode passes read their answers
// here rather than keeping lists of their own: the refcount elision's
// transfer, liveness and edges (rc_apply, rc_reads, rc_successors), the
// coalescing that redirects a result, the version splice's purity check
// (calls_nothing_since), the JIT lowering's block leaders, and the dump's
// prop-site operand.
//
// Safety is in the conservative rows, not in coverage: an op whose effect was
// not read off Exec's switch says Clobber (every slot may hold anything after
// it) and kReadsAll (it may read every slot). Refine a row only after reading
// what both lanes do for that op.

// Where control goes after the op.
enum class OpFlow : uint8_t {
  Fall,     // the next instruction
  Jump,     // a, never the next
  Branch,   // b, or the next
  Enter,    // b only (ForPrep: the loop's own test)
  Exit,     // neither: the frame returns or throws
  Suspend,  // leaves the function; a resume continues at the next
};

// What the op leaves in its destination, for the refcount elision's forward
// half: whether a slot may hold a refcounted value.
enum class OpOut : uint8_t {
  Clobber,    // any slot may hold anything
  None,       // no register is written
  Scalar,     // a: a Bool, Long or Float (or the nil a Release leaves)
  ScalarRun,  // a .. a+c: a flat layout's fields
  Const,      // a: consts[b]
  Copy,       // a: what b holds
  Take,       // a: what b holds, b left nil
  Arith,      // a: a number when b and c are not refcounted
  Call,       // a: the result; the argument run left nil
  Any,        // a: anything (+1); no other register moves
  Field,      // a: a field read; a scalar of tag d when d names one
  Checked,    // nothing written; a past the check holds what
              // type_sites[b] admits
  Settled,    // nothing written; a holds one of the tag set b
  Cell,       // a: a cell pointer, as a Long; b left nil
  Consume,    // b left nil; nothing else written
};

// The registers the op reads, for the liveness half.
enum : uint16_t {
  kReadsNone = 0,
  kReadsA = 1,
  kReadsB = 2,
  kReadsC = 4,
  kReadsD = 8,
  kReadsForRun = 16,   // the for-in cursor run at a (kForSlots)
  kReadsCallRun = 32,  // the callee b and the argument run at c
  kReadsStoreRun = 64,  // ValueStore's spec: receiver, box, the run at b
  kReadsArgRun = 128,   // the d arguments at b, borrowed
  kReadsBoxRun = 256,   // ValueBox's run at b, one slot per spec key
  kReadsAll = 1 << 15,
};

enum : uint8_t {
  kWritesA = 1,   // a is written whatever happens (liveness may end there)
  kDestOnly = 2,  // a is only written, so its result can go elsewhere
  kRunsCode = 4,  // can run code the program wrote, whatever its operands
  kPropSite = 8,  // c names a Chunk::PropSite rather than a const
};

struct OpEffect {
  Op op;
  OpFlow flow;
  OpOut out;
  uint16_t reads;
  uint8_t flags;
};

inline constexpr OpEffect kOpEffects[] = {
    {Op::LoadConst,        OpFlow::Fall,    OpOut::Const,     kReadsNone, kWritesA | kDestOnly},
    {Op::Move,             OpFlow::Fall,    OpOut::Copy,      kReadsB, kWritesA | kDestOnly},
    {Op::Take,             OpFlow::Fall,    OpOut::Take,      kReadsB, kWritesA},
    {Op::Release,          OpFlow::Fall,    OpOut::Scalar,    kReadsA, kWritesA},
    {Op::Neg,              OpFlow::Fall,    OpOut::Copy,      kReadsB, kWritesA | kDestOnly},
    {Op::Not,              OpFlow::Fall,    OpOut::Scalar,    kReadsB, kWritesA | kDestOnly},
    {Op::Add,              OpFlow::Fall,    OpOut::Arith,     kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Sub,              OpFlow::Fall,    OpOut::Arith,     kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Mul,              OpFlow::Fall,    OpOut::Arith,     kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Div,              OpFlow::Fall,    OpOut::Arith,     kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Mod,              OpFlow::Fall,    OpOut::Arith,     kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Pow,              OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::JumpIfSame,       OpFlow::Branch,  OpOut::None,      kReadsA | kReadsC, 0},
    {Op::MatMul,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::BitAnd,           OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::BitOr,            OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::BitXor,           OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Shl,              OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Shr,              OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::BitNot,           OpFlow::Fall,    OpOut::Scalar,    kReadsB, kWritesA | kDestOnly},
    {Op::Eq,               OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Ne,               OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Lt,               OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Le,               OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Gt,               OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Ge,               OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::ArrayNew,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ArrayAppend,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ArrayPush,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ArrayExtend,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ArrayResize,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::TupleNew,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::TuplePush,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjectNew,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjectNewShaped,  OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjectSet,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::SlotInit,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjectSetAny,     OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjectMerge,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ModReg,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ModGet,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::RangeNew,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ChkLong,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ChkNum,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::NilChk,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::Index,            OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::IndexWr,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::IndexCo,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::IndexSet,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::PropSet,          OpFlow::Fall,    OpOut::None,      kReadsA | kReadsB, kRunsCode | kPropSite},
    {Op::PropWr,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode | kPropSite},
    {Op::PropCo,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode | kPropSite},
    {Op::NsWrChk,          OpFlow::Fall,    OpOut::None,      kReadsA, 0},
    {Op::PropVal,          OpFlow::Fall,    OpOut::Field,     kReadsB, kWritesA | kRunsCode | kPropSite},
    {Op::BareMethChk,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::MethGate,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode | kPropSite},
    {Op::ChkParam,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::CallRecv,         OpFlow::Fall,    OpOut::Any,       kReadsA, kWritesA | kRunsCode},
    {Op::CbType,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ArityChk,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::BMeth,            OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::PropRaw,          OpFlow::Fall,    OpOut::Any,       kReadsB, kWritesA | kRunsCode | kPropSite},
    {Op::HasProp,          OpFlow::Fall,    OpOut::Scalar,    kReadsB, kWritesA | kDestOnly},
    {Op::UfcsTakes,        OpFlow::Fall,    OpOut::Scalar,    kReadsB | kReadsC, kWritesA | kDestOnly},
    {Op::Drop,             OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::DropChk,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ClsParamsChk,     OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ClsParamsWalk,    OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::SeqChk,           OpFlow::Branch,  OpOut::Clobber,   kReadsAll, 0},
    {Op::SeqGet,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::SeqRest,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjGet,           OpFlow::Branch,  OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjPlain,         OpFlow::Branch,  OpOut::Clobber,   kReadsAll, 0},
    {Op::ObjRest,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::DestrErr,         OpFlow::Exit,    OpOut::None,      kReadsAll, 0},
    {Op::Jump,             OpFlow::Jump,    OpOut::None,      kReadsNone, 0},
    {Op::JumpIfFalse,      OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::JumpIfTrue,       OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::JumpIfNotNil,     OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::JumpIfNil,        OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::JumpIfTag,        OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::MakeClosure,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::Call,             OpFlow::Fall,    OpOut::Call,      kReadsCallRun, kDestOnly | kRunsCode},
    {Op::CallM,            OpFlow::Fall,    OpOut::Call,      kReadsCallRun, kDestOnly | kRunsCode},
    {Op::CallKw,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::RaiseErr,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::Ret,              OpFlow::Exit,    OpOut::None,      kReadsA, 0},
    {Op::CellNew,          OpFlow::Fall,    OpOut::Cell,      kReadsA | kReadsB, kWritesA},
    {Op::CellGet,          OpFlow::Fall,    OpOut::Any,       kReadsB, kWritesA | kDestOnly},
    {Op::CellSet,          OpFlow::Fall,    OpOut::Consume,   kReadsA | kReadsB, 0},
    {Op::CellRelease,      OpFlow::Fall,    OpOut::Scalar,    kReadsA, kWritesA},
    {Op::BindCapture,      OpFlow::Fall,    OpOut::Scalar,    kReadsNone, kWritesA},
    {Op::ImmutErr,         OpFlow::Exit,    OpOut::None,      kReadsAll, 0},
    {Op::UnboundErr,       OpFlow::Fall,    OpOut::None,      kReadsA, 0},
    {Op::MultifnReg,       OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::MfSelf,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ClsSelf,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::WkErr,            OpFlow::Exit,    OpOut::None,      kReadsAll, 0},
    {Op::ClassMeta,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::DeriveFn,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::RegPack,          OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::EnumVariant,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::TypeMatch,        OpFlow::Branch,  OpOut::Clobber,   kReadsAll, 0},
    {Op::DeclMatch,        OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::ClassObj,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::BindStatic,       OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::MakeInst,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ValueBox,         OpFlow::Fall,    OpOut::Any,       kReadsBoxRun | kReadsD, kRunsCode},
    {Op::PropPeek,         OpFlow::Branch,  OpOut::Any,       kReadsD, kPropSite},
    {Op::ValueUnbox,       OpFlow::Fall,    OpOut::ScalarRun, kReadsB, 0},
    {Op::ValueStore,       OpFlow::Fall,    OpOut::Any,       kReadsStoreRun, kPropSite},
    {Op::FieldsInit,       OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::FieldInit,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::SelfMerge,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::TraitReset,       OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::TraitDefault,     OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::TraitReg,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::PosSnap,          OpFlow::Fall,    OpOut::Scalar,    kReadsNone, kWritesA},
    {Op::ChkTypeAt,        OpFlow::Fall,    OpOut::Checked,   kReadsA | kReadsD, 0},
    {Op::ChkArg,           OpFlow::Fall,    OpOut::Checked,   kReadsA, 0},
    {Op::ArgTag,           OpFlow::Fall,    OpOut::Settled,   kReadsA, 0},
    {Op::JumpIfFilled,     OpFlow::Branch,  OpOut::None,      kReadsA, 0},
    {Op::ArgsRest,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::KwRest,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::RecEnter,         OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::RecLeave,         OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::NsGet,            OpFlow::Fall,    OpOut::Clobber,   kReadsNone, kWritesA | kDestOnly},
    {Op::SetOpPos,         OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::BoundPos,         OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::Disp,             OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::Fmt,              OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::StrCat,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, kRunsCode},
    {Op::Throw,            OpFlow::Exit,    OpOut::None,      kReadsAll, 0},
    {Op::Rethrow,          OpFlow::Exit,    OpOut::None,      kReadsAll, 0},
    {Op::CaughtPos,        OpFlow::Fall,    OpOut::Scalar,    kReadsNone, kWritesA},
    {Op::DeferMark,        OpFlow::Fall,    OpOut::Scalar,    kReadsNone, kWritesA},
    {Op::DeferPush,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::DeferRunTo,       OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ForOpen,          OpFlow::Fall,    OpOut::Clobber,   kReadsForRun, 0},
    {Op::ForNext,          OpFlow::Branch,  OpOut::Clobber,   kReadsForRun, 0},
    {Op::ForDispose,       OpFlow::Fall,    OpOut::Clobber,   kReadsForRun, 0},
    {Op::ForPrep,          OpFlow::Enter,   OpOut::Clobber,   kReadsForRun, 0},
    {Op::ForLoop,          OpFlow::Branch,  OpOut::Clobber,   kReadsForRun, 0},
    {Op::Println,          OpFlow::Fall,    OpOut::None,      kReadsA, kRunsCode},
    {Op::ToFloat,          OpFlow::Fall,    OpOut::Scalar,    kReadsB, kWritesA | kDestOnly},
    {Op::NsCall,           OpFlow::Fall,    OpOut::Any,       kReadsArgRun, kWritesA},
    {Op::Safepoint,        OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::DropSuppress,     OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::BArity,           OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::LazyNsReg,        OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::FnHandle,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::OwnedMark,        OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::OwnedExit,        OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::ReplCell,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::ReplBind,         OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::DbgStmt,          OpFlow::Fall,    OpOut::None,      kReadsNone, 0},
    {Op::Halt,             OpFlow::Exit,    OpOut::None,      kReadsNone, 0},
    {Op::MoveRetain,       OpFlow::Fall,    OpOut::Copy,      kReadsB, kWritesA},
    {Op::ReleaseMany,      OpFlow::Fall,    OpOut::Clobber,   kReadsAll, 0},
    {Op::GenStart,         OpFlow::Suspend, OpOut::Clobber,   kReadsAll, 0},
    {Op::Yield,            OpFlow::Suspend, OpOut::Clobber,   kReadsAll, 0},
};

static_assert(std::size(kOpEffects) == static_cast<size_t>(Op::Yield) + 1,
              "one kOpEffects row per op");
static_assert(
    [] {
      for (size_t i = 0; i < std::size(kOpEffects); ++i)
        if (kOpEffects[i].op != static_cast<Op>(i)) return false;
      return true;
    }(),
    "kOpEffects rows follow the Op enum's order");

constexpr const OpEffect& op_effect(Op op) {
  return kOpEffects[static_cast<size_t>(op)];
}

// A generic for-in's cursor: one contiguous slot run, allocated by
// compile_for_generic and addressed by these offsets from its base. The
// leading five hold Values the loop's scope owns, so the ordinary release
// ladder frees them on every exit; the rest are plain Longs the walk keeps
// its place in, whose release is a no-op. `kForIter` is the rung the ladder
// disposes at — after the element, before the value it was derived from,
// which is the order the other two backends tear a loop down in.
enum ForSlot : int32_t {
  // The latch sits at the base so the ladder — which walks the run downwards
  // — clears it AFTER the dispose that sets it. Anywhere above kForIter and
  // the write would outlive its own release, leaving a stale Long for
  // whatever the slot index becomes next.
  kForDisposed = 0,  // 1 once dispose ran: no exit path repeats it
  kForIterable = 1,  // the iterable expression's result
  kForSetArr = 2,    // a Set's materialised member Array (nil otherwise)
  kForSrc = 3,       // what the protocol derives from, or a Shared view's
                     // cursor reads through (nil for array/string)
  kForIter = 4,      // the iterator `iter()` returned (nil for array/string)
  kForElem = 5,      // this iteration's element, nil outside the hand-over
  kForKind = 6,      // ForKind: which cursor walks this iterable
  kForPos = 7,       // element index / byte offset
  kForCount = 8,     // element count / byte length
  kForPtr = 9,       // array storage / string bytes / a Shared view's walk
  // +1 each: the iterator may replace its own under the walk.
  kForHasNext = 10,  // the hoisted has_next closure
  kForNext = 11,     // the hoisted next closure
  kForSlots = 12,
};

// --- Value-type built-in methods -------------------------------------------
//
// The slice answers a named set of built-in methods, keyed by (name, argc) —
// compile_builtin_method's own dispatch granularity. A shape outside the table
// (`'ab'.repeat()`, the 0-arg `it.count()`) is a compile-time reject rather
// than a half-answer, because which receiver resolves a name at which arity is
// what decides between an ArityError and a method miss, and only the tables
// know. One table drives all three lanes: the compiler reads the receiver gate
// and the parameter checks out of it, the executor and the lowering switch on
// the id.
enum class BMeth : uint8_t {
  Size, Empty, Presence,                        // any sized receiver
  Upper, Lower, Capitalize, Trim, Lines, View,  // String/StringView, no args
  Repeat, Truncate, TrimStart, TrimEnd, Tr, Split, StartsWith, EndsWith,
  // String, added alongside the rest of the String surface: `reverse` and
  // `index_of` are not here because an Array binds those names too — they
  // share one spec whose arm dispatches on the receiver's tag.
  Title, Normalize, EqIgnoreCase, LastIndexOf, StripPrefix, StripSuffix,
  // `index_of(sub, start)` is String-only where the 1-arg form is also an
  // Array's, and MethGate reads a gate's receiver mask from the id alone —
  // so the two arities cannot share one.
  IndexOfFrom,
  RSplit, SplitWhitespace, IsDigit, IsAlpha, IsAlnum, IsSpace, IsAscii,
  Push, Pop, Insert, RemoveAt, Extend, Reverse, IndexOf,  // Array
  Slice, Contains, ToString,                    // polymorphic, eager
  Join, Sum, Product, Min, Max, ToSet,  // Array(+Tensor)+iterator, eager
  Sorted,                                // Array only, eager
  Distinct, Flatten,                    // iterator-shaped Object only
  // Array(+iterator)-dual, callback-taking: the eager arm drains an Array in
  // place, the lazy arm (Map/Filter/FlatMap) hands back a new iterator
  // instead of draining. The callback's own type/arity check lives inside
  // the runtime helper (JitHofCallback / _culebra_capture_callback), so no
  // param is declared here — see the BMethSpec rows below.
  // `AnyOf` (not `Any`): BMethSpec rows below bring both this enum and
  // BParam into scope with `using enum`, and BParam::Any would collide.
  Map, Filter, ForEach, AnyOf, All, Find, FlatMap, MinBy, MaxBy, Reduce,
  GroupBy, Partition,
  SortBy, SortedBy,                     // Array only, mutates / eager
  Union, Intersect, Diff, SymDiff, Subset, Superset, Add,
  Remove,                               // Set element, or an Object's dict key
  ToArray,                              // Set only
  Keys, Has, GetOrPut,                   // Object (dict) only
  Get,                                    // Array or Object (dual, eager)
  // The iterator sources: every spelling that turns a value into a fresh
  // iterator object. `Iter` is the general one; the String walkers and
  // SplitIter answer a String's own; Enumerate/ToObject/Unzip are
  // Array-or-iterator duals like ToSet.
  Iter, CodePoints, Bytes, Graphemes, Words, Sentences, SplitIter, StrCount,
  Enumerate, ToObject, Unzip,
  // Iterator-only, on an iterator-shaped Object: the lazy adapters that wrap
  // one iterator in another, and the terminals that drive one to its end.
  Take, Skip, TakeWhile, SkipWhile, Tap, ChunkBy, StepBy, Scan, Chunks,
  Windows, Chain, Zip,
  Collect, IterCount, First, Last, Nth, Position,
  // Tensor-only. The autograd five and the activations are no-arg; the four
  // axis reductions share tensor_reduce_axis and differ only by their op.
  Shape, Pow, Transpose, Clone, RequiresGrad, Grad, Backward, ZeroGrad,
  Detach, Relu, Sigmoid, Softmax, TensorLog, Reshape, Mean,
  SumAxis, MeanAxis, MaxAxis, Argmax, Dot, LinearSigmoid, Item, IndexSelect,
  // softmax_cross_entropy(targets): the fused loss, one row-loss per row.
  // Two Tensors in, same shape as Dot/IndexSelect above.
  SoftmaxCrossEntropy,
  Narrow,
  // Comparisons: y = (self OP other) ? 1 : 0, same {Any} scalar-or-Tensor
  // arg shape as Pow. Not differentiable (tensor.h's VJP throws).
  TGt, TLt, TGe, TLe, TEq, TNe,
  // No-arg unary, same tensor_unary dispatcher as Relu/Sigmoid/Softmax/
  // TensorLog above (bmeth_unary_op adds the Op::Tanh/Sin/Cos cases).
  Tanh, Sin, Cos,
  // clip(lo, hi): the one Tensor unary needing two scalar params, hence
  // its own runtime function rather than tensor_unary's op-id dispatch.
  Clip,
  // rope(pos, base): rotary position embedding, same two-scalar-param
  // shape as Clip above (its own runtime function, not tensor_unary's
  // op-id dispatch). Forward-only (tensor.h's VJP throws).
  Rope,
  // causal_attention(k, v): fused causal attention over [H, T, D], two
  // Tensor params like LinearSigmoid (its own runtime function).
  CausalAttention,
  // layer_norm(gamma, beta): fused layer norm over the last axis, two Tensor
  // params like CausalAttention (its own runtime function).
  LayerNorm,
  // im2col's own building blocks. Each takes one params Array ([axis, win,
  // step] / [axis, before, after] / [axis, orig_size, step]) rather than 3
  // positional Longs, same reason Reshape takes a dims Array: BMethSpec's
  // own arg-passing caps at 2.
  Unfold, Pad, Fold,
  // General axis reorder — a distinct name from Transpose (which only
  // reverses every axis) rather than an overload of it, matching PyTorch's
  // own transpose()/permute() split. One axes Array, same reason as above.
  Permute,
  Sort,                                 // Array only, in place, returns nil
  Values,                               // Object (dict) only
};

// The reduction each axis-ful id asks tensor_reduce_axis for.
inline int64_t bmeth_reduce_op(BMeth id) {
  switch (id) {
    case BMeth::MeanAxis: return static_cast<int64_t>(culebra::Op::Mean);
    case BMeth::MaxAxis: return static_cast<int64_t>(culebra::Op::Max);
    case BMeth::Argmax: return static_cast<int64_t>(culebra::Op::Argmax);
    default: return static_cast<int64_t>(culebra::Op::Sum);
  }
}

// The `which` selector culebra_runtime_str_is_class switches on, in its
// order — the JIT's kClasses table reads the same one.
inline int64_t bmeth_str_class(BMeth id) {
  switch (id) {
    case BMeth::IsDigit: return 0;
    case BMeth::IsAlpha: return 1;
    case BMeth::IsAlnum: return 2;
    case BMeth::IsSpace: return 3;
    default:             return 4;  // IsAscii
  }
}

// The elementwise unary each activation id asks tensor_unary for.
inline int64_t bmeth_unary_op(BMeth id) {
  switch (id) {
    case BMeth::Sigmoid: return static_cast<int64_t>(culebra::Op::Sigmoid);
    case BMeth::Softmax: return static_cast<int64_t>(culebra::Op::Softmax);
    case BMeth::TensorLog: return static_cast<int64_t>(culebra::Op::Log);
    case BMeth::Tanh: return static_cast<int64_t>(culebra::Op::Tanh);
    case BMeth::Sin: return static_cast<int64_t>(culebra::Op::Sin);
    case BMeth::Cos: return static_cast<int64_t>(culebra::Op::Cos);
    default: return static_cast<int64_t>(culebra::Op::Relu);
  }
}

// The receivers a built-in resolves on, one bit per value tag. A gate's set
// must be exactly the set of receivers whose built-in table holds the name at
// this arity, because everything else is told the method is missing outright
// ("expected Function, got Nil ('m' is not a method of T)": at the gate for
// a scalar, after the arguments otherwise) instead of asking the tables again.
using BRecvMask = CulebraTagSet;

inline constexpr BRecvMask bmeth_tag_bit(int8_t tag) {
  return _culebra_tag_bit(tag);
}

inline constexpr BRecvMask kRecvStrLike =
    bmeth_tag_bit(TAG_STRING) | bmeth_tag_bit(TAG_STRINGVIEW);
inline constexpr BRecvMask kRecvArray = bmeth_tag_bit(TAG_ARRAY);
// union/intersect/diff/sym_diff/subset/superset/add/remove: Set is the only
// receiver a value table binds these names on at this arity (an Object's own
// `remove` — dict key deletion, a different signature entirely — resolves
// through MethGate's object arm, which reads the object's own property
// before this gate is ever tested, so the two never collide).
inline constexpr BRecvMask kRecvSet = bmeth_tag_bit(TAG_SET);
// remove: a Set drops a member, an Object drops a dict key — two unrelated
// signatures (Bool vs nil) under one name, so the Object arm is as much a
// receiver of it as the Set arm. MethGate's own read of the receiver's
// property still wins first, which is how a class's own `remove` method (or a
// Shared view's frozen-tree read) shadows both.
inline constexpr BRecvMask kRecvSetOrObject =
    kRecvSet | bmeth_tag_bit(TAG_OBJECT);
// to_array: three unrelated value tables bind it — Set, Tuple, and Tensor
// (the canon tables' method rows), each with
// its own conversion. No Array arm exists (an Array already is one).
inline constexpr BRecvMask kRecvToArray =
    kRecvSet | bmeth_tag_bit(TAG_TUPLE) | bmeth_tag_bit(TAG_TENSOR);
// emit_size_probe's set. `contains` resolves on the same six tags today, but
// the two are spelled out separately so that changing one cannot move the
// other: they are equal by coincidence, not by construction.
inline constexpr BRecvMask kRecvSized =
    kRecvStrLike | kRecvArray | bmeth_tag_bit(TAG_TUPLE) |
    bmeth_tag_bit(TAG_OBJECT) | bmeth_tag_bit(TAG_SET);
inline constexpr BRecvMask kRecvContains =
    kRecvStrLike | kRecvArray | bmeth_tag_bit(TAG_TUPLE) |
    bmeth_tag_bit(TAG_OBJECT) | bmeth_tag_bit(TAG_SET);
inline constexpr BRecvMask kRecvSliceable =
    kRecvStrLike | kRecvArray | bmeth_tag_bit(TAG_TENSOR);
// The Array(+Tensor)-or-iterator-shaped-Object receiver gate join/sum/
// product/min/max/to_set/distinct/flatten all share: an Array (plus Tensor
// for sum/max) resolves the name from its own value table, and an
// iterator-shaped Object resolves it by running the iterator_builtins()
// version on it (a Terminal drains, a Lazy one — distinct/flatten — hands
// back a new iterator instead) — two arms sharing one gate, split by
// obj_iter_shaped the same way `contains` splits its five.
inline constexpr BRecvMask kRecvArrayIter =
    kRecvArray | bmeth_tag_bit(TAG_OBJECT);
inline constexpr BRecvMask kRecvArrayTensorIter =
    kRecvArray | bmeth_tag_bit(TAG_TENSOR) | bmeth_tag_bit(TAG_OBJECT);
// distinct/flatten have no eager Array arm at all (no such spelling exists in
// any value table) — only an iterator-shaped Object resolves them, so an
// Array receiver takes the ordinary method-miss path, same as any name it
// doesn't have.
inline constexpr BRecvMask kRecvIterOnly = bmeth_tag_bit(TAG_OBJECT);
// keys/has/get_or_put: any plain dict, not just an iterator-shaped one —
// unlike kRecvIterOnly's distinct/flatten, ObjectValue::builtins() answers
// for every Object regardless of an own/proto `next`.
inline constexpr BRecvMask kRecvObject = bmeth_tag_bit(TAG_OBJECT);
// get: Array indexes by Long, Object looks up by key — both read-only,
// neither requiring the iterator shape.
inline constexpr BRecvMask kRecvArrayOrObject = kRecvArray | kRecvObject;
// `iter`: five value tables bind it (Object, Array, String, Set, Tuple) and
// each answers a different walker. Unlike the iterator-only names this one
// needs no iterator shape on an Object — every dict has it, and it yields the
// (key, value) pairs unless the object defines an `iter` of its own.
inline constexpr BRecvMask kRecvIterSource =
    kRecvStrLike | kRecvArray | bmeth_tag_bit(TAG_TUPLE) |
    bmeth_tag_bit(TAG_OBJECT) | bmeth_tag_bit(TAG_SET);
// No gate at all: `to_string` is the display conversion every value has, so
// no receiver can fail to resolve it.
// TensorValue::builtins() is the only table binding shape/pow/transpose/
// clone/the autograd five/the activations/reshape/mean/argmax/dot/
// linear_sigmoid/item, so a Tensor is the only receiver that resolves them.
inline constexpr BRecvMask kRecvTensor = bmeth_tag_bit(TAG_TENSOR);
inline constexpr BRecvMask kRecvAny = 0xFFFF;

// A parameter's declared type, checked with the interp binder's wording at the
// argument's own position. `Any` is an undeclared parameter — no check at all,
// so the compiler emits no ChkParam for it. `String` takes a StringView, as
// StrLike does; it differs in the name the error gives — `join`'s `sep` is
// declared plain "String" in the interp table, not the StringLike trait.
enum class BParam : uint8_t {
  Any, Long, StrLike, Array, String, Set, Tensor,
  // `Long?` — the reduction axis, optional in the interp signature, so an
  // explicit nil is as good as omitting it.
  LongOpt,
  // The sort family's `reverse:`, the one declared type a keyword-only
  // parameter carries. Strict: `nil` is as wrong as a Long.
  Bool,
};

struct BMethSpec {
  std::string_view name;
  int8_t argc;           // positional arguments written at the call site
  BMeth id;
  BRecvMask recv;
  int8_t nargs;          // arguments the op reads: argc, or argc + 1 with `def`
  const char* def;       // the trailing optional parameter's default literal
  BParam params[2];
  const char* pnames[2];  // the interp's parameter names, for the type error
  // The receivers each check applies to: a polymorphic built-in declares its
  // parameter per arm (`'ab'.contains(x)` wants StringLike; the Array/Set/
  // Tuple/iterator arms take anything). 0 is "every receiver".
  BRecvMask param_when[2];
  // Whether the same-named stdlib global computes the same thing, so the call
  // needs no UFCS fallback to reach it (`to_string` alone).
  bool subsumes_global;
  // Whether an Object receiver must be iterator-shaped to resolve the name at
  // all. `contains` is an iterator-protocol method as well as a container one,
  // so a plain dict simply lacks it (interp's is_iterator_shaped, the JIT's
  // iterator receiver gate — both reduce to an own/proto `next`, since `iter`
  // is a dict builtin every Object "has").
  bool obj_iter_shaped;
  // The keyword-only parameter this built-in declares, or null. It occupies
  // the trailing slot the way `def`'s optional positional does — the call
  // site fills it from the keyword of that name, and the compiler loads the
  // interp's default (`false`, the only one any built-in declares) when the
  // call leaves it out. `builtin_method_accepts_keyword` is the rule this
  // mirrors: a keyword may name a keyword-only parameter and nothing else.
  const char* kw = nullptr;
  // The positional parameter whose declared type is `Function`, if the
  // keyword shares the signature with one. Its check comes first — the binder
  // walks parameters in order — and the sorter's own would be too late.
  int8_t callback_param = -1;
  // Whether a Range passes the iterator-shape gate too: `contains` on a range
  // is interval membership, answered without walking a sequence.
  bool range_recv = false;
  // The inverse of obj_iter_shaped: an Object resolves the name only if it is
  // NOT a sequence (an iterator or a Range). `size`/`empty`/`presence` measure
  // an Object by its property count, which for a sequence is its protocol
  // slots, not its length — so the name is a method miss there, and the UFCS
  // arm (a user's own `size`) is free to answer instead.
  bool obj_plain_only = false;
};

inline std::span<const BMethSpec> bmeth_specs() {
  using enum BMeth;
  using enum BParam;
  static constexpr BMethSpec kSpecs[] = {
      {"size", 0, Size, kRecvSized, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/nullptr,
       /*callback_param=*/-1, /*range_recv=*/false, /*obj_plain_only=*/true},
      {"empty", 0, Empty, kRecvSized, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/nullptr,
       /*callback_param=*/-1, /*range_recv=*/false, /*obj_plain_only=*/true},
      {"presence", 0, Presence, kRecvSized, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/nullptr,
       /*callback_param=*/-1, /*range_recv=*/false, /*obj_plain_only=*/true},
      {"upper", 0, Upper, kRecvStrLike, 0, nullptr, {}, {}},
      {"lower", 0, Lower, kRecvStrLike, 0, nullptr, {}, {}},
      {"capitalize", 0, Capitalize, kRecvStrLike, 0, nullptr, {}, {}},
      {"trim", 0, Trim, kRecvStrLike, 0, nullptr, {}, {}},
      {"lines", 0, Lines, kRecvStrLike, 0, nullptr, {}, {}},
      {"view", 0, View, kRecvStrLike, 0, nullptr, {}, {}},
      {"repeat", 1, Repeat, kRecvStrLike, 1, nullptr, {Long}, {"n"}},
      // The optional tail is filled by the compiler with the interp's own
      // default, so the op sees one fixed arity per id.
      {"truncate", 1, Truncate, kRecvStrLike, 2, "...",
       {Long, StrLike}, {"max", "ellipsis"}},
      {"truncate", 2, Truncate, kRecvStrLike, 2, nullptr,
       {Long, StrLike}, {"max", "ellipsis"}},
      {"trim_start", 0, TrimStart, kRecvStrLike, 1, "",
       {StrLike}, {"chars"}},
      {"trim_start", 1, TrimStart, kRecvStrLike, 1, nullptr,
       {StrLike}, {"chars"}},
      {"trim_end", 0, TrimEnd, kRecvStrLike, 1, "", {StrLike}, {"chars"}},
      {"trim_end", 1, TrimEnd, kRecvStrLike, 1, nullptr,
       {StrLike}, {"chars"}},
      {"tr", 2, Tr, kRecvStrLike, 2, nullptr,
       {StrLike, StrLike}, {"from", "to"}},
      {"split", 1, Split, kRecvStrLike, 2, "0", {StrLike, Long},
       {"sep", "limit"}},
      {"starts_with", 1, StartsWith, kRecvStrLike, 1, nullptr,
       {StrLike}, {"prefix"}},
      {"ends_with", 1, EndsWith, kRecvStrLike, 1, nullptr,
       {StrLike}, {"suffix"}},
      {"split", 2, Split, kRecvStrLike, 2, nullptr,
       {StrLike, Long}, {"sep", "limit"}},
      {"rsplit", 1, RSplit, kRecvStrLike, 2, "0", {StrLike, Long},
       {"sep", "limit"}},
      {"rsplit", 2, RSplit, kRecvStrLike, 2, nullptr, {StrLike, Long},
       {"sep", "limit"}},
      {"split_whitespace", 0, SplitWhitespace, kRecvStrLike, 0, nullptr,
       {}, {}},
      {"title", 0, Title, kRecvStrLike, 0, nullptr, {}, {}},
      {"normalize", 0, Normalize, kRecvStrLike, 1, "NFC", {StrLike},
       {"form"}},
      {"normalize", 1, Normalize, kRecvStrLike, 1, nullptr, {StrLike},
       {"form"}},
      {"eq_ignore_case", 1, EqIgnoreCase, kRecvStrLike, 1, nullptr,
       {StrLike}, {"other"}},
      {"index_of", 2, IndexOfFrom, kRecvStrLike, 2, nullptr, {StrLike, Long},
       {"sub", "start"}},
      {"last_index_of", 1, LastIndexOf, kRecvStrLike, 1, nullptr,
       {StrLike}, {"sub"}},
      {"strip_prefix", 1, StripPrefix, kRecvStrLike, 1, nullptr,
       {StrLike}, {"prefix"}},
      {"strip_suffix", 1, StripSuffix, kRecvStrLike, 1, nullptr,
       {StrLike}, {"suffix"}},
      // The is_* family: one selector apart, the order
      // culebra_runtime_str_is_class switches on.
      {"is_digit", 0, IsDigit, kRecvStrLike, 0, nullptr, {}, {}},
      {"is_alpha", 0, IsAlpha, kRecvStrLike, 0, nullptr, {}, {}},
      {"is_alnum", 0, IsAlnum, kRecvStrLike, 0, nullptr, {}, {}},
      {"is_space", 0, IsSpace, kRecvStrLike, 0, nullptr, {}, {}},
      {"is_ascii", 0, IsAscii, kRecvStrLike, 0, nullptr, {}, {}},
      // Array. `push`/`insert` take the value's +1 off the register, so the
      // compiler nils the run before the call (see bmeth_consumes_args);
      // `pop`/`remove_at` hand one back the other way.
      {"push", 1, Push, kRecvArray, 1, nullptr, {Any}, {"arg"}},
      {"pop", 0, Pop, kRecvArray, 0, nullptr, {}, {}},
      {"insert", 2, Insert, kRecvArray, 2, nullptr, {Long, Any}, {"i", "x"}},
      {"remove_at", 1, RemoveAt, kRecvArray, 1, nullptr, {Long}, {"i"}},
      {"extend", 1, Extend, kRecvArray, 1, nullptr, {Array}, {"other"}},
      // Two receivers, two meanings under one name: an Array reverses itself
      // in place and answers nil, a String hands back a fresh reversed one.
      // `index_of` likewise — an Array searches by value equality (Any), a
      // String by substring (StringLike), which is what param_when says.
      {"reverse", 0, Reverse, kRecvArray | kRecvStrLike, 0, nullptr, {}, {}},
      {"index_of", 1, IndexOf, kRecvArray | kRecvStrLike, 2, "0",
       {StrLike, Long}, {"sub", "start"}, {kRecvStrLike, kRecvStrLike}},
      // Polymorphic: one name, several receivers, and — for `contains` — a
      // declared parameter on the String arm alone.
      {"slice", 2, Slice, kRecvSliceable, 2, nullptr, {Long, Long},
       {"start", "end"}},
      {"contains", 1, Contains, kRecvContains, 1, nullptr, {StrLike}, {"sub"},
       {kRecvStrLike}, /*subsumes_global=*/false, /*obj_iter_shaped=*/true,
       /*kw=*/nullptr, /*callback_param=*/-1, /*range_recv=*/true},
      {"to_string", 0, ToString, kRecvAny, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/true},
      // join/sum/product/min/max/to_set: Array's own value table plus an
      // iterator-shaped Object (each is Terminal — it drains), Tensor
      // joining only where a reduction method exists for it (sum/max, not
      // product/min — no such spelling in TensorValue::builtins()). `sep`
      // is checked on every receiver alike (param_when 0), since it is not
      // itself polymorphic.
      {"join", 1, Join, kRecvArrayIter, 1, nullptr, {String}, {"sep"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"sum", 0, Sum, kRecvArrayTensorIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"product", 0, Product, kRecvArrayIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"min", 0, Min, kRecvArrayIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"max", 0, Max, kRecvArrayTensorIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"to_set", 0, ToSet, kRecvArrayIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      // sorted: Array only — no iterator arm, no Tensor (both probed misses).
      // `reverse:` is the keyword-only parameter, so the op reads one slot
      // more than the call writes positionally: the keyword's value, or the
      // declared default when the call omits it.
      {"sorted", 0, Sorted, kRecvArray, 1, nullptr, {Bool}, {"reverse"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"reverse"},
      {"distinct", 0, Distinct, kRecvIterOnly, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"flatten", 0, Flatten, kRecvIterOnly, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      // Higher-order: Array(+iterator)-dual, one callback. `Any` param here
      // means no ChkParam — the callback's own type/arity error comes from
      // inside the runtime helper (JitHofCallback), already worded and
      // positioned identically to a hand-written check would be.
      {"map", 1, Map, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"filter", 1, Filter, kRecvArrayIter, 1, nullptr, {Any}, {"p"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"for_each", 1, ForEach, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"any", 1, AnyOf, kRecvArrayIter, 1, nullptr, {Any}, {"p"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"all", 1, All, kRecvArrayIter, 1, nullptr, {Any}, {"p"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"find", 1, Find, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"flat_map", 1, FlatMap, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"min_by", 1, MinBy, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"max_by", 1, MaxBy, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"reduce", 2, Reduce, kRecvArrayIter, 2, nullptr, {Any, Any},
       {"init", "f"}, {}, /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"group_by", 1, GroupBy, kRecvArrayIter, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"partition", 1, Partition, kRecvArrayIter, 1, nullptr, {Any}, {"p"},
       {}, /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      // sort_by/sorted_by: Array only (no iterator arm exists). `reverse:`
      // is kw-only in the interp/JIT signature; the spec's kw field is what
      // keeps a keyword call on this arm (resolved_call's spec->kw gate).
      {"sort_by", 1, SortBy, kRecvArray, 2, nullptr, {Any, Bool},
       {"f", "reverse"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"reverse",
       /*callback_param=*/0},
      {"sorted_by", 1, SortedBy, kRecvArray, 2, nullptr, {Any, Bool},
       {"f", "reverse"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"reverse",
       /*callback_param=*/0},
      // Set: no polymorphism, so no param_when narrowing — `other` is
      // declared plain "Set" in the interp table, checked on the one
      // receiver that ever reaches here. `add`/`remove`'s element is `Any`
      // (undeclared in the interp table); an unhashable element's error
      // comes from inside the runtime helper's insert/erase, not ChkParam.
      {"union", 1, Union, kRecvSet, 1, nullptr, {Set}, {"other"}},
      {"intersect", 1, Intersect, kRecvSet, 1, nullptr, {Set}, {"other"}},
      {"diff", 1, Diff, kRecvSet, 1, nullptr, {Set}, {"other"}},
      {"sym_diff", 1, SymDiff, kRecvSet, 1, nullptr, {Set}, {"other"}},
      {"subset", 1, Subset, kRecvSet, 1, nullptr, {Set}, {"other"}},
      {"superset", 1, Superset, kRecvSet, 1, nullptr, {Set}, {"other"}},
      {"add", 1, Add, kRecvSet, 1, nullptr, {Any}, {"x"}},
      {"remove", 1, Remove, kRecvSetOrObject, 1, nullptr, {Any}, {"x"}},
      {"to_array", 0, ToArray, kRecvToArray, 0, nullptr, {}, {}},
      // Object (dict): keys/has/get_or_put resolve on any plain Object, not
      // just an iterator-shaped one — MethGate's Object arm already reads the
      // receiver's own property first, so an own `get_or_put` field (or a
      // Shared.new view, which the interp routes to the same "not a Function"
      // miss) shadows the builtin before this gate is ever tested, same as
      // Set's `add`/`remove`. `has`/`get_or_put`'s key and `get_or_put`'s
      // init are undeclared in the interp table (`Any`) — an unhashable key's
      // error comes from inside the runtime store, not ChkParam.
      {"keys", 0, Keys, kRecvObject, 0, nullptr, {}, {}},
      {"has", 1, Has, kRecvObject, 1, nullptr, {Any}, {"key"}},
      {"get_or_put", 2, GetOrPut, kRecvObject, 2, nullptr, {Any, Any},
       {"key", "init"}},
      // get: Array indexes by Long (interp's own param name is "i" there,
      // not "key" — the two receivers use unrelated interp tables), Object
      // looks up by any key. The index check applies to the Array arm only;
      // Object's key is never type-checked (an unhashable one just misses).
      {"get", 2, Get, kRecvArrayOrObject, 2, nullptr, {Long, Any},
       {"i", "fallback"}, {kRecvArray}},
      // The iterator sources. `iter` walks whichever of the five receivers it
      // is handed; the String walkers take one apiece. `split_iter` is the
      // eager `split` wrapped in an Array walker, so it shares split's `sep`.
      {"iter", 0, Iter, kRecvIterSource, 0, nullptr, {}, {}},
      {"code_points", 0, CodePoints, kRecvStrLike, 0, nullptr, {}, {}},
      {"bytes", 0, Bytes, kRecvStrLike, 0, nullptr, {}, {}},
      {"graphemes", 0, Graphemes, kRecvStrLike, 0, nullptr, {}, {}},
      {"words", 0, Words, kRecvStrLike, 0, nullptr, {}, {}},
      {"sentences", 0, Sentences, kRecvStrLike, 0, nullptr, {}, {}},
      {"split_iter", 1, SplitIter, kRecvStrLike, 1, nullptr, {StrLike},
       {"sep"}},
      // `count` is the one name two tables bind at DIFFERENT arities — a
      // String counts a substring, an iterator counts what it yields — so the
      // (name, argc) key alone keeps the two apart.
      {"count", 1, StrCount, kRecvStrLike, 1, nullptr, {StrLike}, {"sub"}},
      {"count", 0, IterCount, kRecvIterOnly, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      // Array-or-iterator duals, like ToSet: `enumerate` normalises both
      // receivers through one runtime entry, to_object/unzip keep an arm each.
      {"enumerate", 0, Enumerate, kRecvArrayIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"to_object", 0, ToObject, kRecvArrayIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"unzip", 0, Unzip, kRecvArrayIter, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      // Iterator-only. The `n` of take/skip/step_by/chunks/windows/nth is
      // declared Long in the interp table and rejected by its binder, so it
      // takes a ChkParam; a callback is `Any` here for the same reason the
      // higher-order group's is (its own check lives in the runtime helper,
      // already worded and positioned identically), and so is chain/zip's
      // iterable (the "not iterable" error comes from the factory's own
      // coercion, anchored at the call).
      {"take", 1, Take, kRecvIterOnly, 1, nullptr, {Long}, {"n"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"skip", 1, Skip, kRecvIterOnly, 1, nullptr, {Long}, {"n"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"step_by", 1, StepBy, kRecvIterOnly, 1, nullptr, {Long}, {"n"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"chunks", 1, Chunks, kRecvIterOnly, 1, nullptr, {Long}, {"n"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"windows", 1, Windows, kRecvIterOnly, 1, nullptr, {Long}, {"n"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"nth", 1, Nth, kRecvIterOnly, 1, nullptr, {Long}, {"n"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"take_while", 1, TakeWhile, kRecvIterOnly, 1, nullptr, {Any}, {"p"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"skip_while", 1, SkipWhile, kRecvIterOnly, 1, nullptr, {Any}, {"p"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"tap", 1, Tap, kRecvIterOnly, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"chunk_by", 1, ChunkBy, kRecvIterOnly, 1, nullptr, {Any}, {"f"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"position", 1, Position, kRecvIterOnly, 1, nullptr, {Any}, {"p"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"scan", 2, Scan, kRecvIterOnly, 2, nullptr, {Any, Any}, {"init", "f"},
       {}, /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"chain", 1, Chain, kRecvIterOnly, 1, nullptr, {Any}, {"other"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"zip", 1, Zip, kRecvIterOnly, 1, nullptr, {Any}, {"other"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"collect", 0, Collect, kRecvIterOnly, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"first", 0, First, kRecvIterOnly, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      {"last", 0, Last, kRecvIterOnly, 0, nullptr, {}, {}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/true},
      // Tensor-only. Each of these names appears in exactly one built-in
      // table (TensorValue::builtins()), so the gate is the one tag and every
      // other receiver takes the flat resolution answer.
      {"shape", 0, Shape, kRecvTensor, 0, nullptr, {}, {}},
      // `exp` is undeclared in the interp table — a Tensor or any number
      // lifts, anything else is the generic type error from inside the binop.
      {"pow", 1, Pow, kRecvTensor, 1, nullptr, {Any}, {"exp"}},
      // Comparisons: same {Any} scalar-or-Tensor arg shape as `pow` above,
      // same reason `exp` is undeclared there.
      {"gt", 1, TGt, kRecvTensor, 1, nullptr, {Any}, {"other"}},
      {"lt", 1, TLt, kRecvTensor, 1, nullptr, {Any}, {"other"}},
      {"ge", 1, TGe, kRecvTensor, 1, nullptr, {Any}, {"other"}},
      {"le", 1, TLe, kRecvTensor, 1, nullptr, {Any}, {"other"}},
      {"eq", 1, TEq, kRecvTensor, 1, nullptr, {Any}, {"other"}},
      {"ne", 1, TNe, kRecvTensor, 1, nullptr, {Any}, {"other"}},
      {"transpose", 0, Transpose, kRecvTensor, 0, nullptr, {}, {}},
      {"clone", 0, Clone, kRecvTensor, 0, nullptr, {}, {}},
      {"requires_grad", 0, RequiresGrad, kRecvTensor, 0, nullptr, {}, {}},
      {"grad", 0, Grad, kRecvTensor, 0, nullptr, {}, {}},
      {"backward", 0, Backward, kRecvTensor, 0, nullptr, {}, {}},
      {"zero_grad", 0, ZeroGrad, kRecvTensor, 0, nullptr, {}, {}},
      {"detach", 0, Detach, kRecvTensor, 0, nullptr, {}, {}},
      {"relu", 0, Relu, kRecvTensor, 0, nullptr, {}, {}},
      {"sigmoid", 0, Sigmoid, kRecvTensor, 0, nullptr, {}, {}},
      {"softmax", 0, Softmax, kRecvTensor, 0, nullptr, {}, {}},
      {"log", 0, TensorLog, kRecvTensor, 0, nullptr, {}, {}},
      {"tanh", 0, Tanh, kRecvTensor, 0, nullptr, {}, {}},
      {"sin", 0, Sin, kRecvTensor, 0, nullptr, {}, {}},
      {"cos", 0, Cos, kRecvTensor, 0, nullptr, {}, {}},
      {"clamp", 2, Clip, kRecvTensor, 2, nullptr, {Any, Any}, {"lo", "hi"}},
      {"rope", 2, Rope, kRecvTensor, 2, nullptr, {Long, Any}, {"pos", "base"}},
      {"causal_attention", 2, CausalAttention, kRecvTensor, 2, nullptr,
       {Tensor, Tensor}, {"k", "v"}},
      {"layer_norm", 2, LayerNorm, kRecvTensor, 2, nullptr, {Tensor, Tensor},
       {"gamma", "beta"}},
      {"reshape", 1, Reshape, kRecvTensor, 1, nullptr, {Array}, {"dims"}},
      // The reductions. `sum` and `max` already have an axis-less row above
      // (Array / Tensor / iterator); `mean` has no such spelling outside
      // Tensor, so both of its rows live here. The axis is `Long?` on the
      // three that may omit it and plain `Long` on argmax, which may not —
      // the interp's own signatures, so the wording follows.
      {"mean", 0, Mean, kRecvTensor, 0, nullptr, {}, {}},
      // Axis reductions take `keepdims:` keyword-only (numpy's), the reduced
      // axis kept as size 1 so the result broadcasts back over its input
      // without a reshape: `x - x.mean(1, keepdims: true)`.
      {"sum", 1, SumAxis, kRecvTensor, 2, nullptr, {LongOpt, Bool},
       {"axis", "keepdims"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"keepdims"},
      {"mean", 1, MeanAxis, kRecvTensor, 2, nullptr, {LongOpt, Bool},
       {"axis", "keepdims"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"keepdims"},
      {"max", 1, MaxAxis, kRecvTensor, 2, nullptr, {LongOpt, Bool},
       {"axis", "keepdims"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"keepdims"},
      {"argmax", 1, Argmax, kRecvTensor, 2, nullptr, {Long, Bool},
       {"axis", "keepdims"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"keepdims"},
      {"dot", 1, Dot, kRecvTensor, 1, nullptr, {Tensor}, {"other"}},
      {"index_select", 1, IndexSelect, kRecvTensor, 1, nullptr, {Tensor},
       {"indices"}},
      // One row-loss per logits row, not a batch mean — the caller reduces.
      {"softmax_cross_entropy", 1, SoftmaxCrossEntropy, kRecvTensor, 1,
       nullptr, {Tensor}, {"targets"}},
      {"linear_sigmoid", 2, LinearSigmoid, kRecvTensor, 2, nullptr,
       {Tensor, Tensor}, {"x", "b"}},
      {"item", 0, Item, kRecvTensor, 0, nullptr, {}, {}},
      // im2col's building blocks: one params Array each ([axis, win, step] /
      // [axis, before, after] / [axis, orig_size, step]), same reason
      // reshape takes a dims Array above — nargs caps at 2.
      {"unfold", 1, Unfold, kRecvTensor, 1, nullptr, {Array}, {"params"}},
      {"pad", 1, Pad, kRecvTensor, 1, nullptr, {Array}, {"params"}},
      {"fold", 1, Fold, kRecvTensor, 1, nullptr, {Array}, {"params"}},
      // General axis reorder — a distinct name from transpose (0-arg,
      // reverses every axis) rather than an overload of it.
      {"permute", 1, Permute, kRecvTensor, 1, nullptr, {Array}, {"axes"}},
      {"narrow", 1, Narrow, kRecvTensor, 1, nullptr, {Array}, {"params"}},
      // sort: Array's in-place, nil-returning twin of `sorted`, keyword-only
      // `reverse:` in the same way.
      {"sort", 0, Sort, kRecvArray, 1, nullptr, {Bool}, {"reverse"}, {},
       /*subsumes_global=*/false, /*obj_iter_shaped=*/false, /*kw=*/"reverse"},
      // values: the value-only view of an Object's `iter()`, a dict builtin
      // like `keys` (so a namespace resolves it too).
      {"values", 0, Values, kRecvObject, 0, nullptr, {}, {}},
  };
  return kSpecs;
}

// The namespace functions a direct `Ns.f(args)` call compiles to Op::NsCall
// instead of NsGet + PropRaw + CallRecv + CallM (compile_ns_call): the call
// reaches the helper the namespace closure's adapter would, minus the
// resolver, the closure and the argument slab — and the lowering inlines
// the Float family where the tag is known. A row carries only the name and
// the id; arity and the declared parameter types are the canonical
// signature's (canon_sigs_table.h), so the op cannot drift from the binder.
struct NsFnSpec {
  std::string_view ns;
  std::string_view name;
  NsFn id;
};

inline std::span<const NsFnSpec> nsfn_specs() {
  using enum NsFn;
  static constexpr NsFnSpec kSpecs[] = {
      {"Math", "abs", MathAbs},     {"Math", "min", MathMin},
      {"Math", "max", MathMax},     {"Math", "pow", MathPow},
      {"Math", "sign", MathSign},   {"Math", "clamp", MathClamp},
      {"Math", "wrap", MathWrap},   {"Math", "log", MathLog},
      {"Math", "exp", MathExp},     {"Math", "sqrt", MathSqrt},
      {"Math", "sin", MathSin},     {"Math", "cos", MathCos},
      {"Math", "tan", MathTan},     {"Math", "asin", MathAsin},
      {"Math", "acos", MathAcos},   {"Math", "atan", MathAtan},
      {"Math", "atan2", MathAtan2}, {"Math", "floor", MathFloor},
      {"Math", "ceil", MathCeil},   {"Math", "round", MathRound},
      {"Math", "f32", MathF32},
  };
  return kSpecs;
}

inline const NsFnSpec* nsfn_lookup(std::string_view ns,
                                   std::string_view name) {
  for (const auto& s : nsfn_specs())
    if (s.ns == ns && s.name == name) return &s;
  return nullptr;
}

// The row's canonical signature — its arity bounds and parameter types —
// out of its namespace's group (the same table the runtime binder reads).
inline const culebra::CanonSig* nsfn_sig(const NsFnSpec& s) {
  for (const auto& g : ns_groups()) {
    if (g.ns != s.ns || !g.group) continue;
    for (const auto& c : g.group->sigs)
      if (c.name == s.name) return &c;
  }
  return nullptr;
}

// The name an id prints as in a chunk dump.
inline std::string nsfn_name(int32_t id) {
  for (const auto& s : nsfn_specs())
    if (static_cast<int32_t>(s.id) == id)
      return std::string(s.ns) + "." + std::string(s.name);
  return "?";
}

// The static half of the UFCS gate: the
// tags whose own built-in table binds this name. Read from the very tables
// method calls bind from (bmeth_specs), so the lanes cannot disagree about which
// receiver owns a name. The Object arm is a
// runtime probe and lives in the op itself; `kHasPropIterBit` rides along in
// the same operand to say the name is an iterator-protocol one, which an
// iterator-shaped Object resolves as well.
inline constexpr int32_t kHasPropIterBit = 1 << 16;
// The inverse: the name is one an Object resolves only when it is NOT a
// sequence (BMethSpec::obj_plain_only), so the Object tag bit stays clear and
// this one stands in for it, tested at run time.
inline constexpr int32_t kHasPropPlainObjBit = 1 << 17;

// Whether the built-in rows for `name` resolve it on plain Objects only.
inline bool bmeth_name_plain_only(std::string_view name) {
  for (const auto& s : bmeth_specs())
    if (s.name == name && s.obj_plain_only) return true;
  return false;
}

inline const BMethSpec* bmeth_lookup(std::string_view name, size_t argc) {
  for (const auto& s : bmeth_specs())
    if (s.name == name && s.argc == static_cast<int8_t>(argc)) return &s;
  return nullptr;
}

// The spec's own position, the name ChkParam carries: the check's type, its
// parameter name and the receivers it applies to all come back out of the
// table, so the instruction holds no copy of any of them.
inline int32_t bmeth_spec_index(const BMethSpec& s) {
  return static_cast<int32_t>(&s - bmeth_specs().data());
}

// Whether `tag` is a receiver the gate lets through.
inline bool bmeth_receiver_ok(BRecvMask recv, int8_t tag) {
  if (recv == kRecvAny) return true;  // no gate: every receiver resolves it
  return _culebra_tag_set_has(recv, tag);
}

// The UFCS gate's answer, executor-side. `tags` is the operand the compiler baked from
// the static half's tables. The Object arm is a
// runtime probe, since own/proto membership needs the pointer.
inline bool has_prop_apply(int32_t tags, const JitValue& recv,
                           const char* key) {
  if (bmeth_receiver_ok(static_cast<BRecvMask>(tags & 0xFFFF),
                        static_cast<int8_t>(recv.tag)))
    return true;
  if (recv.tag != TAG_OBJECT) return false;
  auto* obj = reinterpret_cast<JitObject*>(recv.data);
  // A namespace has a closed member set, so it answers every name itself —
  // as a member, or as eval_property's AttributeError. An own/proto property
  // wins even holding a non-Function, and a conforming trait's default counts
  // as a property too (both inside object_has_or_trait_default).
  if (culebra_runtime_is_namespace(recv.data) ||
      culebra_runtime_object_has_or_trait_default(obj, key))
    return true;
  // An iterator-shaped Object resolves the whole lazy method set through
  // eval_property's duck-typed fallback; `next` is what shapes it — a
  // concrete slot, like interp's is_iterator_shaped reads.
  if ((tags & kHasPropIterBit) != 0 &&
      culebra_runtime_is_iterator_shaped(obj))
    return true;
  // A name only a non-sequence Object resolves (`size`): the Object tag bit
  // was left clear for it, so this is where a plain dict answers.
  return (tags & kHasPropPlainObjBit) != 0 &&
         !culebra_runtime_is_sequence_object(obj);
}

// The name a parameter's declared type carries into the error message.
inline const char* bmeth_param_type(BParam p) {
  switch (p) {
    case BParam::Long: return "Long";
    case BParam::Array: return "Array";
    case BParam::String: return "String";
    case BParam::Set: return "Set";
    case BParam::Tensor: return "Tensor";
    case BParam::LongOpt: return "Long?";
    case BParam::Bool: return "Bool";
    default: return "StringLike";
  }
}

// Whether the built-in takes its arguments' `+1` off the registers.
// The higher-order group, listed once: built-ins whose callback (declared
// LAST — reduce and scan put their seed first) the runtime helper owns from
// entry on every exit, like a JIT AST callsite's hof_owned list. The sort
// family sits outside it: its callback is not the last slot (the
// keyword-only `reverse:` rides behind it, see BMethSpec::callback_param).
inline bool bmeth_is_hof(BMeth id) {
  switch (id) {
    case BMeth::Map: case BMeth::Filter: case BMeth::ForEach:
    case BMeth::AnyOf: case BMeth::All: case BMeth::Find:
    case BMeth::FlatMap: case BMeth::MinBy: case BMeth::MaxBy:
    case BMeth::Reduce: case BMeth::GroupBy: case BMeth::Partition:
    // The iterator adapters that capture a callback (and scan's seed): the
    // factory owns it from entry, exactly as the AST arms' own
    // `f.consume()` before the call hands it over.
    case BMeth::TakeWhile: case BMeth::SkipWhile: case BMeth::Tap:
    case BMeth::ChunkBy: case BMeth::Position: case BMeth::Scan:
      return true;
    default:
      return false;
  }
}

inline bool bmeth_consumes_args(BMeth id) {
  return bmeth_is_hof(id) || id == BMeth::SortBy || id == BMeth::SortedBy ||
         id == BMeth::Push || id == BMeth::Insert || id == BMeth::Add ||
         // has/get/get_or_put: the runtime store takes the key's (and, on a
         // hit or a String key aside, the fallback/init's) `+1` off the
         // registers, mirroring the JIT AST arms' own Owned-consuming
         // discipline (object_has_value / array_get_default /
         // object_get_default / object_get_or_put all consume what they are
         // handed).
         id == BMeth::Has || id == BMeth::Get || id == BMeth::GetOrPut;
}

// The argument index a built-in's callback sits at, or -1 when it takes
// none. A non-Function there reports at that argument, not at the call —
// the runtime helper reads the site this publishes
// (culebra_runtime_set_callback_arg_site), the way the AST arms publish it
// just before handing the callback over.
inline int8_t bmeth_callback_arg(const BMethSpec& s) {
  if (s.id == BMeth::SortBy || s.id == BMeth::SortedBy) return 0;
  return bmeth_is_hof(s.id) ? static_cast<int8_t>(s.nargs - 1)
                            : static_cast<int8_t>(-1);
}

// Whether some OTHER row binds the same name — i.e. whether a receiver can
// resolve this name at an arity the call did not write. `count` is the only
// such name today (a String counts a substring, an iterator counts what it
// yields), and it is why a miss cannot always take the flat resolution error.
inline bool bmeth_has_rival_arity(const BMethSpec& s) {
  for (const auto& o : bmeth_specs())
    if (o.name == s.name && o.argc != s.argc) return true;
  return false;
}

// The count-based ArityError this receiver owes: the arities the OTHER rows
// of the name resolve on its tag, if any. Empty when the receiver simply
// lacks the name, which is bmeth_miss_error's method miss instead.
inline std::string bmeth_rival_arity_message(const BMethSpec& s, int8_t tag,
                                             bool iter_shaped) {
  int8_t lo = -1, hi = -1;
  for (const auto& o : bmeth_specs()) {
    if (o.name != s.name || o.argc == s.argc) continue;
    if (!bmeth_receiver_ok(o.recv, tag)) continue;
    if (o.obj_iter_shaped && tag == TAG_OBJECT && !iter_shaped) continue;
    if (lo < 0 || o.argc < lo) lo = o.argc;
    if (o.argc > hi) hi = o.argc;
  }
  if (lo < 0) return {};
  return culebra::builtin_arity_error_message(s.name, lo, hi, s.argc);
}

// Whether the call publishes its own position before the arguments run.
// A terminal that drives a broken upstream raises the iterator-protocol
// error without a position of its own — the chain was built elsewhere — and
// the interp reports such a throw at the expression it is evaluating, i.e.
// this call: after the receiver gate, before the arguments.
inline bool bmeth_publishes_call_pos(BMeth id) {
  return id == BMeth::Collect || id == BMeth::IterCount ||
         id == BMeth::Take || id == BMeth::Skip || id == BMeth::TakeWhile ||
         id == BMeth::Chunks || id == BMeth::Windows || id == BMeth::Chain ||
         id == BMeth::Zip;
}

// The accepted tags, tested inline like the JIT arms' own gates
// (coerce_strlike_cstr, emit_builtin_long_arg). The test cannot be left to
// culebra_runtime_type_check alone: `StringLike` is a built-in TRAIT, and its
// registry entry comes from the preamble the VM lanes do not splice, so the
// runtime check would reject a perfectly good String there.
//
// One mask drives both lanes — the executor's test below and the lowering's
// branch. Writing the tags out twice is how a new kind ends up silently
// swallowed by the other lane's `default` arm (a String param once read as
// StringLike, a Set param once rejected outright); with the set itself
// shared, the two cannot drift.
inline constexpr BRecvMask bmeth_param_tags(BParam p) {
  switch (p) {
    case BParam::Any: return kRecvAny;
    case BParam::Long: return bmeth_tag_bit(TAG_LONG);
    case BParam::Array: return bmeth_tag_bit(TAG_ARRAY);
    case BParam::StrLike: return kRecvStrLike;
    case BParam::String: {
      constexpr BRecvMask kString = _culebra_type_tags("String").set;
      return kString;
    }
    case BParam::Set: return kRecvSet;
    case BParam::Tensor: return kRecvTensor;
    case BParam::LongOpt:
      return bmeth_tag_bit(TAG_LONG) | bmeth_tag_bit(TAG_NIL);
    case BParam::Bool: return bmeth_tag_bit(TAG_BOOL);
  }
  return 0;
}

inline bool bmeth_param_ok(BParam p, int8_t tag) {
  return bmeth_receiver_ok(bmeth_param_tags(p), tag);
}

// Whether a parameter's check covers this receiver. A polymorphic built-in
// declares its parameter per arm, so the same argument is checked on the
// String receiver and waved through on the Array one.
inline bool bmeth_param_applies(const BMethSpec& s, int32_t i, int8_t tag) {
  return s.param_when[i] == 0 || bmeth_receiver_ok(s.param_when[i], tag);
}

// The message a rejected argument carries, in the interp binder's wording.
inline std::string bmeth_param_message(const BMethSpec& s, int32_t i) {
  return culebra::param_type_error_message(s.pnames[i],
                                           bmeth_param_type(s.params[i]));
}

// A receiver the built-in's gate rejects lacks the method either way, but
// when the miss is raised differs. A scalar cannot carry members at all, so
// its property read fails before the arguments run and MethGate raises the
// miss on the spot. Anything else merely lacks the method, which is only
// known once the arguments have run: MethGate marks the gate slot and BMeth
// raises it at the far end.
inline bool bmeth_scalar_tag(int8_t tag) {
  return tag == TAG_NIL || tag == TAG_BOOL || tag == TAG_LONG ||
         tag == TAG_FLOAT;
}

// No receiver resolves the name: the missing method, told by the name the
// site wrote (Chunk::call_names).
[[noreturn]] inline void bmeth_miss_error(int64_t line, int64_t col,
                                          const char* name,
                                          const JitValue& recv) {
  culebra_runtime_method_not_callable(
      line, col, static_cast<int8_t>(TAG_NIL), name,
      static_cast<int8_t>(recv.tag), recv.data);
}

// The gate slot's two sentinels: `{TAG_NO_SELF, 0}` is "the built-in
// answers" (make_no_self), `{TAG_NO_SELF, 1}` is "no receiver resolves this
// name". Anything else is the shadowing user method itself.
inline constexpr int64_t kBMethGateBuiltin = 0;
inline constexpr int64_t kBMethGateMiss = 1;

// emit_size_probe's arms, executor-side. The receiver gate ran first, so
// every tag reaching here has a length.
inline int64_t bmeth_size(const JitValue& v) {
  switch (v.tag) {
    case TAG_ARRAY:
    case TAG_TUPLE:
      return culebra_runtime_array_size(
          reinterpret_cast<JitArray*>(v.data));
    case TAG_OBJECT:
      return culebra_runtime_object_size(
          reinterpret_cast<JitObject*>(v.data));
    case TAG_STRING:
      return culebra_runtime_str_size(reinterpret_cast<const char*>(v.data));
    case TAG_STRINGVIEW:
      return static_cast<int64_t>(
          reinterpret_cast<JitStringView*>(v.data)->len);
    default:
      return culebra_runtime_set_size(reinterpret_cast<JitSet*>(v.data));
  }
}

// The built-in itself: receiver and arguments are already gated and
// type-checked, so each arm is the runtime call the JIT's own arm makes.
// Both operands stay borrowed; the result is a fresh +1.
inline JitValue bmeth_apply(BMeth id, const JitValue& recv,
                            const JitValue* args, int64_t line, int64_t col) {
  auto cstr = [](const JitValue& v) {
    return culebra_runtime_strlike_to_cstr(static_cast<int8_t>(v.tag), v.data);
  };
  auto str = [](const char* s) {
    return JitValue{TAG_STRING, reinterpret_cast<int64_t>(s)};
  };
  // A keyword-only slot: the type check ran before the call, so the value is
  // a Bool (or the compiler's own default) by the time it lands here.
  auto kw_flag = [](const JitValue& v) { return v.data != 0; };
  auto arr = [](const JitValue& v) {
    return reinterpret_cast<JitArray*>(v.data);
  };
  auto st = [](const JitValue& v) { return reinterpret_cast<JitSet*>(v.data); };
  auto ten = [](const JitValue& v) {
    return reinterpret_cast<JitTensor*>(v.data);
  };
  auto obj = [](JitObject* o) {
    return JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(o)};
  };
  switch (id) {
    case BMeth::Size:
      return JitValue{TAG_LONG, bmeth_size(recv)};
    case BMeth::Empty:
      return JitValue{TAG_BOOL, bmeth_size(recv) == 0 ? 1 : 0};
    case BMeth::Presence:
      // The receiver itself when non-empty — a second owner hands it out.
      if (bmeth_size(recv) == 0) return JitValue{TAG_NIL, 0};
      _culebra_value_retain_impl(static_cast<int8_t>(recv.tag), recv.data);
      return recv;
    case BMeth::Upper:
      return str(culebra_runtime_str_upper(cstr(recv)));
    case BMeth::Lower:
      return str(culebra_runtime_str_lower(cstr(recv)));
    case BMeth::Capitalize:
      return str(culebra_runtime_str_capitalize(cstr(recv)));
    case BMeth::Trim:
      return str(culebra_runtime_str_trim(cstr(recv)));
    case BMeth::Lines:
      return JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(
                                     culebra_runtime_str_lines(cstr(recv)))};
    case BMeth::View:
      return JitValue{TAG_STRINGVIEW,
                      reinterpret_cast<int64_t>(culebra_runtime_strlike_view(
                          static_cast<int8_t>(recv.tag), recv.data))};
    case BMeth::Repeat:
      return str(culebra_runtime_str_repeat(cstr(recv), args[0].data, line,
                                            col));
    case BMeth::Truncate:
      return str(culebra_runtime_str_truncate(cstr(recv), args[0].data,
                                              cstr(args[1]), line, col));
    case BMeth::TrimStart:
      return str(culebra_runtime_str_trim_start(cstr(recv), cstr(args[0])));
    case BMeth::TrimEnd:
      return str(culebra_runtime_str_trim_end(cstr(recv), cstr(args[0])));
    case BMeth::Tr:
      return str(culebra_runtime_str_tr(cstr(recv), cstr(args[0]),
                                        cstr(args[1])));
    case BMeth::Split:
      return JitValue{TAG_ARRAY,
                      reinterpret_cast<int64_t>(culebra_runtime_str_split(
                          cstr(recv), cstr(args[0]), args[1].data,
                          /*from_right=*/false, line, col))};
    case BMeth::StartsWith:
      return JitValue{TAG_BOOL, culebra_runtime_str_starts_with(
                                    cstr(recv), cstr(args[0])) ? 1 : 0};
    case BMeth::EndsWith:
      return JitValue{TAG_BOOL, culebra_runtime_str_ends_with(
                                    cstr(recv), cstr(args[0])) ? 1 : 0};
    case BMeth::Push:
      culebra_runtime_array_push(arr(recv), static_cast<int8_t>(args[0].tag),
                                 args[0].data);
      return JitValue{TAG_NIL, 0};
    case BMeth::Pop:
    case BMeth::RemoveAt: {
      // The removed element's +1 moves out through the out-params; an empty
      // array pops nil, and a bad index throws from inside remove_at.
      int8_t tag = TAG_NIL;
      int64_t data = 0;
      if (id == BMeth::Pop)
        culebra_runtime_array_pop(arr(recv), &tag, &data);
      else
        culebra_runtime_array_remove_at(arr(recv), args[0].data, &tag, &data,
                                        line, col);
      return JitValue{tag, data};
    }
    case BMeth::Insert:
      culebra_runtime_array_insert(arr(recv), args[0].data,
                                   static_cast<int8_t>(args[1].tag),
                                   args[1].data, line, col);
      return JitValue{TAG_NIL, 0};
    case BMeth::Extend:
      culebra_runtime_array_extend(arr(recv), static_cast<int8_t>(args[0].tag),
                                   args[0].data, line, col);
      return JitValue{TAG_NIL, 0};
    case BMeth::Reverse:
      if (recv.tag != TAG_ARRAY) return str(culebra_runtime_str_reverse(cstr(recv)));
      culebra_runtime_array_reverse(arr(recv));
      return JitValue{TAG_NIL, 0};
    case BMeth::IndexOfFrom:
    case BMeth::IndexOf:
      if (recv.tag != TAG_ARRAY) {
        return JitValue{TAG_LONG,
                        culebra_runtime_str_index_of(
                            cstr(recv), cstr(args[0]), args[1].data)};
      }
      // A too-deep element raises a positionless ValueError from the compare.
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_LONG, culebra_runtime_array_index_of(
                                    arr(recv), static_cast<int8_t>(args[0].tag),
                                    args[0].data)};
    case BMeth::Title:
      return str(culebra_runtime_str_title(cstr(recv)));
    case BMeth::Normalize:
      return str(culebra_runtime_str_normalize(cstr(recv), cstr(args[0]), line,
                                               col));
    case BMeth::EqIgnoreCase:
      return JitValue{TAG_BOOL, culebra_runtime_str_eq_ignore_case(
                                    cstr(recv), cstr(args[0])) ? 1 : 0};
    case BMeth::LastIndexOf:
      return JitValue{TAG_LONG, culebra_runtime_str_last_index_of(
                                    cstr(recv), cstr(args[0]))};
    case BMeth::StripPrefix:
      return str(culebra_runtime_str_strip_prefix(cstr(recv), cstr(args[0])));
    case BMeth::StripSuffix:
      return str(culebra_runtime_str_strip_suffix(cstr(recv), cstr(args[0])));
    case BMeth::RSplit:
      return JitValue{TAG_ARRAY,
                      reinterpret_cast<int64_t>(culebra_runtime_str_split(
                          cstr(recv), cstr(args[0]), args[1].data,
                          /*from_right=*/true, line, col))};
    case BMeth::SplitWhitespace:
      return JitValue{TAG_ARRAY,
                      reinterpret_cast<int64_t>(
                          culebra_runtime_str_split_whitespace(cstr(recv)))};
    case BMeth::IsDigit:
    case BMeth::IsAlpha:
    case BMeth::IsAlnum:
    case BMeth::IsSpace:
    case BMeth::IsAscii:
      return JitValue{TAG_BOOL,
                      culebra_runtime_str_is_class(cstr(recv),
                                                   bmeth_str_class(id))
                          ? 1 : 0};
    // The polymorphic arms dispatch on the receiver the gate let through.
    // String/StringView is the default arm here and in the lowering's switch,
    // so the two lanes read the same way.
    case BMeth::Slice:
      if (recv.tag == TAG_ARRAY)
        return JitValue{TAG_ARRAY,
                        reinterpret_cast<int64_t>(culebra_runtime_array_slice2(
                            arr(recv), args[0].data, args[1].data))};
      if (recv.tag == TAG_TENSOR) {
        // The engine's out-of-bounds IndexError arrives positionless.
        culebra_runtime_set_op_pos(line, col);
        return JitValue{TAG_TENSOR,
                        reinterpret_cast<int64_t>(culebra_runtime_tensor_slice(
                            reinterpret_cast<JitTensor*>(recv.data),
                            args[0].data, args[1].data))};
      }
      return JitValue{
          TAG_STRINGVIEW,
          reinterpret_cast<int64_t>(culebra_runtime_strlike_slice_view(
              static_cast<int8_t>(recv.tag), recv.data, args[0].data,
              args[1].data))};
    case BMeth::Contains: {
      auto found = [&]() -> bool {
        switch (recv.tag) {
          case TAG_ARRAY:
            // A too-deep element raises a positionless ValueError.
            culebra_runtime_set_op_pos(line, col);
            return culebra_runtime_array_contains(
                arr(recv), static_cast<int8_t>(args[0].tag), args[0].data);
          case TAG_SET:
            return culebra_runtime_set_contains(
                reinterpret_cast<JitSet*>(recv.data),
                static_cast<int8_t>(args[0].tag), args[0].data, line, col);
          case TAG_TUPLE:
            culebra_runtime_set_op_pos(line, col);
            return culebra_runtime_tuple_contains(
                       arr(recv), static_cast<int8_t>(args[0].tag),
                       args[0].data) != 0;
          case TAG_OBJECT:
            // A range answers by interval rather than by walking.
            if (culebra_runtime_is_range(TAG_OBJECT, recv.data)) {
              return culebra_runtime_range_contains(
                         recv.data, static_cast<int8_t>(args[0].tag),
                         args[0].data, line, col) != 0;
            }
            // The iterator protocol itself: an object that does not carry it
            // fails inside the drive, the same error interp reports.
            culebra_runtime_set_op_pos(line, col);
            return culebra_runtime_iter_contains(
                       static_cast<int8_t>(recv.tag), recv.data,
                       static_cast<int8_t>(args[0].tag), args[0].data) != 0;
          default:
            return culebra_runtime_str_contains(cstr(recv), cstr(args[0]));
        }
      }();
      return JitValue{TAG_BOOL, found ? 1 : 0};
    }
    case BMeth::ToString:
      // The display form of any value — a too-deep one raises positionless.
      culebra_runtime_set_op_pos(line, col);
      return str(culebra_runtime_value_to_display(
          static_cast<int8_t>(recv.tag), recv.data));
    // join/sum/product/min/max/to_set/sorted/distinct/flatten: the gate
    // already let through only Array/Tensor/an iterator-shaped Object, so
    // each arm is a straight dispatch on the tag the gate proved.
    case BMeth::Join:
      // A non-String element's display can raise the too-deep ValueError,
      // positionless like ToString's.
      culebra_runtime_set_op_pos(line, col);
      if (recv.tag == TAG_ARRAY)
        return str(culebra_runtime_array_join(arr(recv), cstr(args[0])));
      return str(culebra_runtime_iter_join(static_cast<int8_t>(recv.tag),
                                           recv.data, cstr(args[0])));
    case BMeth::Sum:
      if (recv.tag == TAG_ARRAY)
        return culebra_runtime_array_sum(arr(recv), line, col);
      if (recv.tag == TAG_TENSOR)
        return culebra_runtime_tensor_reduce_all(
            reinterpret_cast<JitTensor*>(recv.data),
            static_cast<int64_t>(culebra::Op::Sum));
      return culebra_runtime_iter_sum(static_cast<int8_t>(recv.tag), recv.data,
                                      line, col);
    case BMeth::Product:
      if (recv.tag == TAG_ARRAY) return culebra_runtime_array_product(arr(recv), line, col);
      return culebra_runtime_iter_product(static_cast<int8_t>(recv.tag),
                                          recv.data, line, col);
    case BMeth::Min:
      if (recv.tag == TAG_ARRAY) return culebra_runtime_array_min(arr(recv), line, col);
      return culebra_runtime_iter_min(static_cast<int8_t>(recv.tag), recv.data,
                                      line, col);
    case BMeth::Max:
      if (recv.tag == TAG_ARRAY)
        return culebra_runtime_array_max(arr(recv), line, col);
      if (recv.tag == TAG_TENSOR)
        return culebra_runtime_tensor_reduce_all(
            reinterpret_cast<JitTensor*>(recv.data),
            static_cast<int64_t>(culebra::Op::Max));
      return culebra_runtime_iter_max(static_cast<int8_t>(recv.tag), recv.data,
                                      line, col);
    case BMeth::ToSet:
      if (recv.tag == TAG_ARRAY)
        return JitValue{TAG_SET, reinterpret_cast<int64_t>(
                                     culebra_runtime_array_to_set(
                                         arr(recv), line, col))};
      return JitValue{
          TAG_SET,
          reinterpret_cast<int64_t>(culebra_runtime_iter_to_set(
              static_cast<int8_t>(recv.tag), recv.data, line, col))};
    case BMeth::Sorted:
      return JitValue{TAG_ARRAY,
                      reinterpret_cast<int64_t>(culebra_runtime_array_sorted(
                          arr(recv), kw_flag(args[0]), line, col))};
    case BMeth::Distinct:
      // The gate proved TAG_OBJECT (iterator-shaped) — no other tag reaches
      // here.
      return JitValue{
          TAG_OBJECT,
          reinterpret_cast<int64_t>(culebra_runtime_iter_distinct(
              static_cast<int8_t>(recv.tag), recv.data, line, col))};
    case BMeth::Flatten:
      return JitValue{
          TAG_OBJECT,
          reinterpret_cast<int64_t>(culebra_runtime_iter_flatten(
              static_cast<int8_t>(recv.tag), recv.data, line, col))};
    // Higher-order group: the gate already let through only Array or an
    // iterator-shaped Object, so each arm dispatches on the tag the gate
    // proved — the callback itself stays borrowed to the runtime helper,
    // which is its sole owner from the call on (bmeth_consumes_args nils
    // the slot before this runs).
    case BMeth::Map:
      if (recv.tag == TAG_ARRAY)
        return JitValue{TAG_ARRAY,
                        reinterpret_cast<int64_t>(culebra_runtime_array_map(
                            arr(recv), static_cast<int8_t>(args[0].tag),
                            args[0].data, line, col))};
      return JitValue{TAG_OBJECT,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_map(
                          static_cast<int8_t>(recv.tag), recv.data,
                          static_cast<int8_t>(args[0].tag), args[0].data,
                          line, col))};
    case BMeth::Filter:
      if (recv.tag == TAG_ARRAY)
        return JitValue{TAG_ARRAY,
                        reinterpret_cast<int64_t>(culebra_runtime_array_filter(
                            arr(recv), static_cast<int8_t>(args[0].tag),
                            args[0].data, line, col))};
      return JitValue{TAG_OBJECT,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_filter(
                          static_cast<int8_t>(recv.tag), recv.data,
                          static_cast<int8_t>(args[0].tag), args[0].data,
                          line, col))};
    case BMeth::ForEach:
      if (recv.tag == TAG_ARRAY)
        culebra_runtime_array_for_each(arr(recv),
                                       static_cast<int8_t>(args[0].tag),
                                       args[0].data, line, col);
      else
        culebra_runtime_iter_for_each(static_cast<int8_t>(recv.tag),
                                      recv.data,
                                      static_cast<int8_t>(args[0].tag),
                                      args[0].data, line, col);
      return JitValue{TAG_NIL, 0};
    case BMeth::AnyOf:
    case BMeth::All: {
      bool is_any = id == BMeth::AnyOf;
      int64_t r;
      if (recv.tag == TAG_ARRAY)
        r = is_any ? culebra_runtime_array_any(arr(recv),
                                               static_cast<int8_t>(args[0].tag),
                                               args[0].data, line, col)
                  : culebra_runtime_array_all(
                        arr(recv), static_cast<int8_t>(args[0].tag),
                        args[0].data, line, col);
      else
        r = is_any
                ? culebra_runtime_iter_any(
                      static_cast<int8_t>(recv.tag), recv.data,
                      static_cast<int8_t>(args[0].tag), args[0].data, line,
                      col)
                : culebra_runtime_iter_all(
                      static_cast<int8_t>(recv.tag), recv.data,
                      static_cast<int8_t>(args[0].tag), args[0].data, line,
                      col);
      return JitValue{TAG_BOOL, r != 0 ? 1 : 0};
    }
    case BMeth::Find: {
      // The winning element's +1 arrives through out-params; nothing found
      // answers nil.
      int8_t tag = TAG_NIL;
      int64_t data = 0;
      if (recv.tag == TAG_ARRAY)
        culebra_runtime_array_find(arr(recv), static_cast<int8_t>(args[0].tag),
                                   args[0].data, line, col, &tag, &data);
      else
        culebra_runtime_iter_find(static_cast<int8_t>(recv.tag), recv.data,
                                  static_cast<int8_t>(args[0].tag),
                                  args[0].data, line, col, &tag, &data);
      return JitValue{tag, data};
    }
    case BMeth::FlatMap:
      if (recv.tag == TAG_ARRAY)
        return JitValue{
            TAG_ARRAY,
            reinterpret_cast<int64_t>(culebra_runtime_array_flat_map(
                arr(recv), static_cast<int8_t>(args[0].tag), args[0].data,
                line, col))};
      return JitValue{TAG_OBJECT,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_flat_map(
                          static_cast<int8_t>(recv.tag), recv.data,
                          static_cast<int8_t>(args[0].tag), args[0].data,
                          line, col))};
    case BMeth::MinBy:
      if (recv.tag == TAG_ARRAY)
        return culebra_runtime_array_min_by(
            arr(recv), static_cast<int8_t>(args[0].tag), args[0].data, line,
            col);
      return culebra_runtime_iter_min_by(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col);
    case BMeth::MaxBy:
      if (recv.tag == TAG_ARRAY)
        return culebra_runtime_array_max_by(
            arr(recv), static_cast<int8_t>(args[0].tag), args[0].data, line,
            col);
      return culebra_runtime_iter_max_by(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col);
    case BMeth::Reduce: {
      int8_t tag = TAG_NIL;
      int64_t data = 0;
      if (recv.tag == TAG_ARRAY)
        culebra_runtime_array_reduce(
            arr(recv), static_cast<int8_t>(args[0].tag), args[0].data,
            static_cast<int8_t>(args[1].tag), args[1].data, line, col, &tag,
            &data);
      else
        culebra_runtime_iter_reduce(
            static_cast<int8_t>(recv.tag), recv.data,
            static_cast<int8_t>(args[0].tag), args[0].data,
            static_cast<int8_t>(args[1].tag), args[1].data, line, col, &tag,
            &data);
      return JitValue{tag, data};
    }
    case BMeth::GroupBy:
      if (recv.tag == TAG_ARRAY)
        return JitValue{
            TAG_OBJECT,
            reinterpret_cast<int64_t>(culebra_runtime_array_group_by(
                arr(recv), static_cast<int8_t>(args[0].tag), args[0].data,
                line, col))};
      return JitValue{TAG_OBJECT,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_group_by(
                          static_cast<int8_t>(recv.tag), recv.data,
                          static_cast<int8_t>(args[0].tag), args[0].data,
                          line, col))};
    case BMeth::Partition:
      // A Tuple is a JitArray under a different tag (make_tuple's own
      // reading) — the runtime helper already returns the pair that way.
      if (recv.tag == TAG_ARRAY)
        return JitValue{
            TAG_TUPLE,
            reinterpret_cast<int64_t>(culebra_runtime_array_partition(
                arr(recv), static_cast<int8_t>(args[0].tag), args[0].data,
                line, col))};
      return JitValue{TAG_TUPLE,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_partition(
                          static_cast<int8_t>(recv.tag), recv.data,
                          static_cast<int8_t>(args[0].tag), args[0].data,
                          line, col))};
    case BMeth::SortBy:
      culebra_runtime_array_sort_by(arr(recv), static_cast<int8_t>(args[0].tag),
                                    args[0].data, kw_flag(args[1]), line, col);
      return JitValue{TAG_NIL, 0};
    case BMeth::SortedBy:
      return JitValue{
          TAG_ARRAY,
          reinterpret_cast<int64_t>(culebra_runtime_array_sorted_by(
              arr(recv), static_cast<int8_t>(args[0].tag), args[0].data,
              kw_flag(args[1]), line, col))};
    // Set-only: union/intersect/diff/sym_diff/subset/superset borrow both
    // operands (the runtime helper retains fresh copies into a new Set, or
    // just compares), so `args[0]` stays register-owned like Contains'.
    case BMeth::Union:
      return JitValue{TAG_SET, reinterpret_cast<int64_t>(
                                   culebra_runtime_set_union(st(recv),
                                                             st(args[0])))};
    case BMeth::Intersect:
      return JitValue{
          TAG_SET, reinterpret_cast<int64_t>(culebra_runtime_set_intersect(
                       st(recv), st(args[0])))};
    case BMeth::Diff:
      return JitValue{TAG_SET, reinterpret_cast<int64_t>(
                                   culebra_runtime_set_diff(st(recv),
                                                            st(args[0])))};
    case BMeth::SymDiff:
      return JitValue{
          TAG_SET, reinterpret_cast<int64_t>(culebra_runtime_set_sym_diff(
                       st(recv), st(args[0])))};
    case BMeth::Subset:
      return JitValue{TAG_BOOL,
                      culebra_runtime_set_subset(st(recv), st(args[0]))};
    case BMeth::Superset:
      return JitValue{TAG_BOOL,
                      culebra_runtime_set_superset(st(recv), st(args[0]))};
    // `add` absorbs the argument's `+1` (bmeth_consumes_args); `remove` only
    // hashes it for lookup, same as Contains.
    case BMeth::Add:
      return JitValue{TAG_BOOL, culebra_runtime_set_add_method(
                                    st(recv), static_cast<int8_t>(args[0].tag),
                                    args[0].data, line, col)};
    case BMeth::Remove:
      if (recv.tag == TAG_OBJECT) {
        // Dict key deletion, a different signature under the same name: it
        // answers nil, and the store takes the key's `+1`. The argument stays
        // register-owned like the Set arm's, so mint the reference the store
        // consumes rather than handing over the slot's. (A Shared view never
        // reaches here — MethGate routes its every built-in name to the user
        // arm — so the helper's own release-then-reject path is unreachable.)
        _culebra_value_retain_impl(static_cast<int8_t>(args[0].tag),
                                     args[0].data);
        culebra_runtime_object_remove_any(
            reinterpret_cast<JitObject*>(recv.data),
            static_cast<int8_t>(args[0].tag), args[0].data, line, col);
        return JitValue{TAG_NIL, 0};
      }
      return JitValue{TAG_BOOL, culebra_runtime_set_remove(
                                    st(recv), static_cast<int8_t>(args[0].tag),
                                    args[0].data, line, col)};
    // Three unrelated value tables bind this name — Set, Tuple, Tensor.
    case BMeth::ToArray:
      switch (recv.tag) {
        case TAG_TUPLE:
          return JitValue{TAG_ARRAY,
                          reinterpret_cast<int64_t>(
                              culebra_runtime_tuple_to_array(arr(recv)))};
        case TAG_TENSOR:
          // Above rank 2 the conversion raises positionless.
          culebra_runtime_set_op_pos(line, col);
          return JitValue{
              TAG_ARRAY,
              reinterpret_cast<int64_t>(culebra_runtime_tensor_to_array(
                  reinterpret_cast<JitTensor*>(recv.data)))};
        default:  // TAG_SET, the gate's remaining case
          return JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(
                                         culebra_runtime_set_to_array(
                                             st(recv)))};
      }
    case BMeth::Keys:
      return JitValue{
          TAG_ARRAY,
          reinterpret_cast<int64_t>(culebra_runtime_object_keys(
              reinterpret_cast<JitObject*>(recv.data)))};
    case BMeth::Has:
      return JitValue{
          TAG_BOOL,
          culebra_runtime_object_has_value(
              reinterpret_cast<JitObject*>(recv.data),
              static_cast<int8_t>(args[0].tag), args[0].data) ? 1 : 0};
    // Array indexes by Long, Object looks up by key — the gate proved the
    // tag is one of the two.
    case BMeth::Get:
      if (recv.tag == TAG_ARRAY)
        return culebra_runtime_array_get_default(
            arr(recv), args[0].data, static_cast<int8_t>(args[1].tag),
            args[1].data);
      return culebra_runtime_object_get_default(
          reinterpret_cast<JitObject*>(recv.data),
          static_cast<int8_t>(args[0].tag), args[0].data,
          static_cast<int8_t>(args[1].tag), args[1].data, line, col);
    case BMeth::GetOrPut:
      return culebra_runtime_object_get_or_put(
          reinterpret_cast<JitObject*>(recv.data),
          static_cast<int8_t>(args[0].tag), args[0].data,
          static_cast<int8_t>(args[1].tag), args[1].data, line, col);
    // --- The iterator sources ---------------------------------------------
    case BMeth::Iter:
      switch (recv.tag) {
        case TAG_ARRAY:
        case TAG_TUPLE:  // a Tuple is a JitArray under another tag
          return obj(culebra_runtime_array_iter(arr(recv)));
        case TAG_SET:
          return obj(culebra_runtime_set_iter(st(recv)));
        case TAG_OBJECT:
          // A Range walks its start..end sequence — split it out before the
          // generic Object path, which would walk the Range object's own
          // key/value pairs.
          if (culebra_runtime_is_range(static_cast<int8_t>(recv.tag),
                                       recv.data))
            return obj(culebra_runtime_range_iter(recv.data, line, col));
          // An `iter` of the receiver's own is what MethGate would have found;
          // reaching here means the dict builtin, which walks (key, value) —
          // the dispatch still asks, matching the AST arm's own call.
          return obj(culebra_runtime_object_iter_dispatch(
              reinterpret_cast<JitObject*>(recv.data)));
        default:  // TAG_STRING / TAG_STRINGVIEW, the gate's remaining cases
          return obj(culebra_runtime_str_scalars(cstr(recv)));
      }
    case BMeth::CodePoints:
      return obj(culebra_runtime_str_code_points(cstr(recv)));
    case BMeth::Bytes:
      return obj(culebra_runtime_str_bytes(cstr(recv)));
    case BMeth::Graphemes:
      return obj(culebra_runtime_str_graphemes(cstr(recv)));
    case BMeth::Words:
      return obj(culebra_runtime_str_words(cstr(recv)));
    case BMeth::Sentences:
      return obj(culebra_runtime_str_sentences(cstr(recv)));
    case BMeth::SplitIter: {
      // "Lazy in API, eager underneath": split first, then walk the pieces.
      // array_iter takes its own `+1` on the Array, so split's fresh one is
      // released here and the snapshot lives exactly as long as the iterator.
      auto* pieces = culebra_runtime_str_split(cstr(recv), cstr(args[0]),
                                              /*limit=*/0,
                                              /*from_right=*/false, line, col);
      auto* it = culebra_runtime_array_iter(pieces);
      _culebra_value_release_impl(TAG_ARRAY,
                                    reinterpret_cast<int64_t>(pieces));
      return obj(it);
    }
    case BMeth::StrCount:
      return JitValue{TAG_LONG,
                      culebra_runtime_str_count(cstr(recv), cstr(args[0]))};
    case BMeth::Enumerate:
      // One runtime entry for both receivers: it normalises an Array into a
      // walker itself, then yields `(index, value)` tuples.
      return obj(culebra_runtime_enumerate_any(static_cast<int8_t>(recv.tag),
                                               recv.data));
    case BMeth::ToObject:
      if (recv.tag == TAG_ARRAY)
        return obj(culebra_runtime_array_to_object(arr(recv), line, col));
      culebra_runtime_set_op_pos(line, col);  // the drive's protocol error
      return obj(culebra_runtime_iter_to_object(static_cast<int8_t>(recv.tag),
                                                recv.data, line, col));
    case BMeth::Unzip:
      if (recv.tag == TAG_ARRAY)
        return JitValue{TAG_TUPLE,
                        reinterpret_cast<int64_t>(
                            culebra_runtime_array_unzip(arr(recv), line, col))};
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TUPLE,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_unzip(
                          static_cast<int8_t>(recv.tag), recv.data, line,
                          col))};
    // --- Iterator-only: the gate proved an iterator-shaped Object ----------
    case BMeth::Take:
      return obj(culebra_runtime_iter_take(static_cast<int8_t>(recv.tag),
                                           recv.data, args[0].data));
    case BMeth::Skip:
      return obj(culebra_runtime_iter_skip(static_cast<int8_t>(recv.tag),
                                           recv.data, args[0].data));
    case BMeth::StepBy:
      return obj(culebra_runtime_iter_step_by(static_cast<int8_t>(recv.tag),
                                              recv.data, args[0].data, line,
                                              col));
    case BMeth::Chunks:
      return obj(culebra_runtime_iter_chunks(static_cast<int8_t>(recv.tag),
                                             recv.data, args[0].data, line,
                                             col));
    case BMeth::Windows:
      return obj(culebra_runtime_iter_windows(static_cast<int8_t>(recv.tag),
                                              recv.data, args[0].data, line,
                                              col));
    case BMeth::TakeWhile:
      return obj(culebra_runtime_iter_take_while(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col));
    case BMeth::SkipWhile:
      return obj(culebra_runtime_iter_skip_while(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col));
    case BMeth::Tap:
      return obj(culebra_runtime_iter_tap(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col));
    case BMeth::ChunkBy:
      return obj(culebra_runtime_iter_chunk_by(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col));
    case BMeth::Scan:
      return obj(culebra_runtime_iter_scan(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data,
          static_cast<int8_t>(args[1].tag), args[1].data, line, col));
    case BMeth::Chain:
      return obj(culebra_runtime_iter_chain(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col));
    case BMeth::Zip:
      return obj(culebra_runtime_iter_zip(
          static_cast<int8_t>(recv.tag), recv.data,
          static_cast<int8_t>(args[0].tag), args[0].data, line, col));
    case BMeth::Collect:
      return JitValue{TAG_ARRAY,
                      reinterpret_cast<int64_t>(culebra_runtime_iter_collect(
                          static_cast<int8_t>(recv.tag), recv.data))};
    case BMeth::IterCount:
      return JitValue{TAG_LONG,
                      culebra_runtime_iter_count(static_cast<int8_t>(recv.tag),
                                                 recv.data)};
    case BMeth::First:
    case BMeth::Last:
    case BMeth::Nth:
    case BMeth::Position: {
      // An exhausted iterator answers nil, so the element's `+1` arrives
      // through out-params like Find's.
      int8_t tag = TAG_NIL;
      int64_t data = 0;
      auto it = static_cast<int8_t>(recv.tag);
      if (id == BMeth::First)
        culebra_runtime_iter_first(it, recv.data, &tag, &data);
      else if (id == BMeth::Last)
        culebra_runtime_iter_last(it, recv.data, &tag, &data);
      else if (id == BMeth::Nth)
        culebra_runtime_iter_nth(it, recv.data, args[0].data, line, col, &tag,
                                 &data);
      else
        culebra_runtime_iter_position(it, recv.data,
                                      static_cast<int8_t>(args[0].tag),
                                      args[0].data, line, col, &tag, &data);
      return JitValue{tag, data};
    }
    // Tensor-only. The gate proved TAG_TENSOR, so every arm reads the
    // receiver as one. Each helper that can raise does so positionless (the
    // engine has no notion of source), hence the stamp before the call.
    case BMeth::Shape:
      return JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(
                                     culebra_runtime_tensor_shape(ten(recv)))};
    case BMeth::Pow:
      culebra_runtime_set_op_pos(line, col);
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_binop(
              static_cast<int8_t>(recv.tag), recv.data,
              static_cast<int8_t>(args[0].tag), args[0].data,
              static_cast<int64_t>(culebra::Op::Pow)))};
    case BMeth::TGt:
    case BMeth::TLt:
    case BMeth::TGe:
    case BMeth::TLe:
    case BMeth::TEq:
    case BMeth::TNe: {
      culebra::Op op;
      switch (id) {
        case BMeth::TGt: op = culebra::Op::Gt; break;
        case BMeth::TLt: op = culebra::Op::Lt; break;
        case BMeth::TGe: op = culebra::Op::Ge; break;
        case BMeth::TLe: op = culebra::Op::Le; break;
        case BMeth::TEq: op = culebra::Op::Eq; break;
        default: op = culebra::Op::Ne; break;
      }
      culebra_runtime_set_op_pos(line, col);
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_binop(
              static_cast<int8_t>(recv.tag), recv.data,
              static_cast<int8_t>(args[0].tag), args[0].data,
              static_cast<int64_t>(op)))};
    }
    case BMeth::Clip:
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_clamp(
              ten(recv), static_cast<int8_t>(args[0].tag), args[0].data,
              static_cast<int8_t>(args[1].tag), args[1].data))};
    case BMeth::Rope:
      // pos is Long-typed (arg[0].data is already the raw int64), base is
      // Any (coerced Long-or-Float) same as clamp's lo/hi above.
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_rope(
              ten(recv), args[0].data, static_cast<int8_t>(args[1].tag),
              args[1].data))};
    case BMeth::CausalAttention:
    case BMeth::LayerNorm: {  // two Tensor params, a shape check
      auto* fn = id == BMeth::CausalAttention
                     ? culebra_runtime_tensor_causal_attention
                     : culebra_runtime_tensor_layer_norm;
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR, reinterpret_cast<int64_t>(fn(
                                      ten(recv), ten(args[0]), ten(args[1])))};
    }
    case BMeth::Transpose:
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(
                          culebra_runtime_tensor_transpose(ten(recv)))};
    case BMeth::Clone:
      return JitValue{TAG_TENSOR, reinterpret_cast<int64_t>(
                                      culebra_runtime_tensor_clone(ten(recv)))};
    case BMeth::RequiresGrad:
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(
                          culebra_runtime_tensor_requires_grad(ten(recv)))};
    case BMeth::Grad:
      return JitValue{TAG_TENSOR, reinterpret_cast<int64_t>(
                                      culebra_runtime_tensor_grad(ten(recv)))};
    case BMeth::Backward:
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(
                          culebra_runtime_tensor_backward(ten(recv)))};
    case BMeth::ZeroGrad:
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(
                          culebra_runtime_tensor_zero_grad(ten(recv)))};
    case BMeth::Detach:
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(
                          culebra_runtime_tensor_detach(ten(recv)))};
    case BMeth::Relu:
    case BMeth::Sigmoid:
    case BMeth::Softmax:
    case BMeth::TensorLog:
    case BMeth::Tanh:
    case BMeth::Sin:
    case BMeth::Cos:
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_unary(
                          ten(recv), bmeth_unary_op(id)))};
    case BMeth::Reshape:
      // A bad element type, a count mismatch and a negative dim all arrive
      // positionless.
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_reshape(
                          ten(recv), arr(args[0])))};
    case BMeth::Mean:
      return culebra_runtime_tensor_reduce_all(
          ten(recv), static_cast<int64_t>(culebra::Op::Mean));
    case BMeth::SumAxis:
    case BMeth::MeanAxis:
    case BMeth::MaxAxis:
    case BMeth::Argmax:
      // The axis is `Long?` on all but argmax, so an explicit nil means the
      // axis-less reduction — the same reading the interp's binder gives it.
      if (args[0].tag == TAG_NIL)
        return culebra_runtime_tensor_reduce_all(ten(recv),
                                                 bmeth_reduce_op(id));
      culebra_runtime_set_op_pos(line, col);  // out-of-range axis
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_reduce_axis(
              ten(recv), bmeth_reduce_op(id), args[0].data, kw_flag(args[1])))};
    case BMeth::Dot:
      culebra_runtime_set_op_pos(line, col);  // rank check
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_dot(
                          ten(recv), ten(args[0])))};
    case BMeth::IndexSelect:
      culebra_runtime_set_op_pos(line, col);
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_index_select(
              ten(recv), ten(args[0])))};
    case BMeth::SoftmaxCrossEntropy:
      // A non-rank-2 receiver, or a targets length that doesn't match the
      // row count, arrives positionless.
      culebra_runtime_set_op_pos(line, col);
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(
              culebra_runtime_tensor_softmax_cross_entropy(ten(recv),
                                                           ten(args[0])))};
    case BMeth::LinearSigmoid:
      culebra_runtime_set_op_pos(line, col);
      return JitValue{
          TAG_TENSOR,
          reinterpret_cast<int64_t>(culebra_runtime_tensor_linear_sigmoid(
              ten(recv), ten(args[0]), ten(args[1])))};
    case BMeth::Item:
      culebra_runtime_set_op_pos(line, col);  // multi-element check
      return culebra_runtime_tensor_item(ten(recv));
    case BMeth::Unfold:
      // A bad param count/type, a negative axis out of range, or a bad
      // win/step all arrive positionless.
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_unfold(
                          ten(recv), arr(args[0])))};
    case BMeth::Pad:
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_pad(
                          ten(recv), arr(args[0])))};
    case BMeth::Fold:
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_fold(
                          ten(recv), arr(args[0])))};
    case BMeth::Permute:
      // A bad axes count/type, or axes that aren't a genuine permutation,
      // arrive positionless.
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_permute(
                          ten(recv), arr(args[0])))};
    case BMeth::Narrow:
      // A bad param count/type, or an out-of-range axis/start/end, all
      // arrive positionless.
      culebra_runtime_set_op_pos(line, col);
      return JitValue{TAG_TENSOR,
                      reinterpret_cast<int64_t>(culebra_runtime_tensor_narrow(
                          ten(recv), arr(args[0])))};
    case BMeth::Sort:
      // In place, answering nil.
      culebra_runtime_array_sort(arr(recv), kw_flag(args[0]), line, col);
      return JitValue{TAG_NIL, 0};
    case BMeth::Values:
      return JitValue{TAG_OBJECT,
                      reinterpret_cast<int64_t>(culebra_runtime_object_values(
                          reinterpret_cast<JitObject*>(recv.data)))};
  }
  return JitValue{TAG_NIL, 0};  // unreachable: every id has an arm
}

// Run-length position side table: entry covers [first_insn, next.first_insn).
// This is what makes error positions structural instead of hand-threaded.
struct PosEntry {
  uint32_t first_insn;
  uint32_t line, col;
};

struct Chunk {
  std::vector<Insn> code;
  std::vector<JitValue> consts;  // scalars, or TAG_STRING into str_arena
  // Owns the string constants' bytes in the runtime string layout
  // ({i64 len} then NUL-terminated bytes; TAG_STRING data points at the
  // bytes, len at data[-8]) — the same shape the JIT bakes into .rodata,
  // so every helper reads them identically. Strings are not refcounted
  // (the conservative GC owns heap strings); these live as long as the
  // chunk, like the JIT module's globals.
  std::vector<std::unique_ptr<char[]>> str_arena;
  // One entry per Op::ObjectNewShaped site (compile_object's eligibility
  // check — every key a plain IDENTIFIER, dedup'd in first-occurrence
  // order). `keys` is baked once at compile time (raw pointers into
  // `str_arena`, stable for the chunk's lifetime); `shape` starts null and
  // is resolved on the site's first execution, then reused forever — every
  // execution of the same literal walks the identical name sequence, so the
  // Shape it resolves to is always the same canonical pointer
  // (ShapeRegistry::transition_add interns, which already makes that
  // resolution idempotent; _jit_resolve_cached_shape reads and writes the
  // word atomically, as isolates share the chunk). A Shape* is a
  // per-PROCESS pointer, not a per-program one — the JIT lowering must
  // resolve it the same lazy way, never bake it at AOT-compile time.
  // `mutable`: the executor reaches this through a `const Chunk&` (the
  // bytecode is logically immutable during a run), but the cache is a
  // physical detail of execution, not part of the compiled program.
  struct ObjectShapeSpec {
    mutable void* shape = nullptr;
    std::vector<const char*> keys;
  };
  std::vector<ObjectShapeSpec> object_shape_specs;
  // One entry per Op::ValueBox site (Compiler::materialize_run). `keys`
  // is the SAME kind of baked, dedup-free key array ObjectShapeSpec keeps
  // (raw pointers into `str_arena`): the flat layout's field names in
  // declaration order, so resolving `shape` once (lazily, exactly like
  // ObjectShapeSpec — a Shape* is a per-process pointer, not a per-program
  // one) reproduces the identical Shape a boxed construction of the same
  // class resolves to.
  struct ValueBoxSpec {
    mutable void* shape = nullptr;
    std::vector<const char*> keys;
  };
  std::vector<ValueBoxSpec> value_box_specs;
  // One entry per Op::ValueStore site: the receiver's register, the one
  // holding the field's instance the statement began with (whose class and
  // layout the stored one has), the run's length, and the member's
  // position, packed (culebra::unpack_pos).
  struct ValueStoreSpec {
    int32_t recv;
    int32_t box;
    int32_t n;
    int64_t dot;
  };
  std::vector<ValueStoreSpec> value_store_specs;
  // One entry per Op::FieldsInit site (emit_declared_field_layout): the
  // declared field names in declaration order, each one's zero value
  // (a scalar, or the borrowed `''` literal out of `consts`), and the Shape
  // the site moves an instance to — resolved lazily on the first execution,
  // like ObjectShapeSpec's, and for the same reason (see
  // culebra_runtime_object_fields_init).
  struct FieldLayoutSpec {
    mutable void* shape = nullptr;
    std::vector<const char*> keys;
    std::vector<JitValue> zeros;
    // Each field's declared type (culebra::FieldType), which the slot the
    // site creates carries from then on, and a Named one's annotation (a
    // `consts` string; null for the others).
    std::vector<uint8_t> types;
    std::vector<const char*> annotations;
  };
  std::vector<FieldLayoutSpec> field_layout_specs;
  // Every Op::ReleaseMany site's slots end to end, each site naming its own
  // stretch by (first, count). One array rather than an array per site: a
  // ladder is usually two or three rungs, and at that length a second
  // indirection costs more than the dispatches the fusion saved.
  std::vector<int32_t> release_slots;
  // Op::SlotInit's `d`: the slot index, whether the property is mutable,
  // and the name-keyed checks (culebra::prop_key_kind) — everything the
  // store needs that the compiler already knows.
  struct SlotInitOperand {
    int32_t index;
    bool mut;
    int8_t key_kind;
  };
  static int32_t encode_slot_init(SlotInitOperand so) {
    return (so.index << 3) | (so.key_kind << 1) | (so.mut ? 1 : 0);
  }
  static SlotInitOperand decode_slot_init(int32_t d) {
    return {d >> 3, (d & 1) != 0, static_cast<int8_t>((d >> 1) & 3)};
  }
  // Op::PropWr's `d`: the const holding the DOT node's packed position, and
  // PropVal's `d` — the tag a declared field promises its read (0 for none).
  struct PropWrOperand {
    int32_t pos_const;
    int8_t tag;
  };
  static int32_t encode_prop_wr(PropWrOperand po) {
    assert(po.pos_const < (1 << 23));
    return (po.pos_const << 8) | static_cast<uint8_t>(po.tag);
  }
  static PropWrOperand decode_prop_wr(int32_t d) {
    return {d >> 8, static_cast<int8_t>(d & 0xff)};
  }
  // One per property-access instruction (PropVal, PropRaw, PropSet, PropWr,
  // PropCo, MethGate), named by its `c`: the property's name (a `consts`
  // string's bytes, as ObjectShapeSpec's keys), the name-keyed checks a
  // write owes (culebra::prop_key_kind), and the site's own inline caches —
  // the JitPropIC / JitPropSetIC the lowering keeps in a global per site, so
  // a warm access in the executor is a shape compare rather than a scan of
  // the shape's names. `mutable` like ObjectShapeSpec::shape: a physical
  // detail of execution reached through a const Chunk&, which the isolates
  // running the chunk prime together (each cache word is stored and loaded
  // whole).
  struct PropSite {
    const char* key;
    int8_t key_kind;
    mutable JitPropIC get;
    mutable JitPropSetIC set;
  };
  std::vector<PropSite> prop_sites;
  // The annotations ChkArg / ChkTypeAt check against (their `b`), interned
  // when compiled; the lowering reads only the text.
  std::vector<const culebra::TypeAnnotation*> type_sites;
  int32_t num_slots = 0;
  // Cell slots in creation order: a slot's rank, against a cleanup step's
  // `cells_before`, says whether it already owned a cell at that point in the
  // code. The plain "is this slot a cell" question has no chunk-wide answer —
  // an index can be a temporary early on and a captured binding's cell later,
  // and the ladders' Release / CellRelease choice differs between the two.
  static constexpr uint32_t kNotACell = 0xffffffffu;
  std::vector<uint32_t> slot_cell_rank;
  // Declaration order of each slot's binding: the release ladders walk a
  // scope's slots newest-declaration first, which is slot order everywhere
  // except a forward-ref pre-declaration (its cell is minted at the head of
  // the statement list, its binding lands later).
  std::vector<uint32_t> slot_rank;
  std::vector<PosEntry> positions;
  // pc -> 1 + the `positions` row covering it, 0 where no row does; derived
  // from `positions` by build_pos_index, empty until it has run.
  std::vector<uint32_t> pos_ix;
  std::vector<std::string> slot_names;  // debug table, always emitted
  // One binding's live range, which is what a debugger's scope enumeration
  // asks for: the names a frame paused at pc can see, and where their values
  // are. A slot alone cannot answer it — the same index is a temporary in one
  // scope and a binding in the next — so each binding records the instruction
  // its declaration landed at and the one its scope closed at. Emitted only
  // for a unit compiled for debugging (see UnitOpts::debug).
  struct SlotDebug {
    int32_t slot;
    uint32_t start, end;  // [start, end): where the name is in scope
    bool is_mut;
    bool is_cell;  // the slot holds the cell, not the value
    std::string name;
  };
  std::vector<SlotDebug> slot_debug;
  // Does this chunk carry statement boundaries? A frame whose chunk has
  // none is not user code (a constructor thunk, a stdlib module's body):
  // it has no line to show and nowhere to stop, so a call stack folds it
  // away the way the interpreter's folds its internal delegations.
  bool has_dbg = false;
  // Function-chunk metadata (chunk 0 — the module top level — has none).
  // Params occupy slots [0, arity); `fn_slot` holds the frame's own closure
  // when the body reads it — as the `fn` recursion handle
  // (FuncInfo::uses_fn) or as the `let` name a literal initializes
  // (FuncInfo::own_name) — and is -1 otherwise.
  int32_t arity = 0;
  std::vector<std::string> param_names;  // for the ArityError message
  // Effective parameter types (empty = untyped), parallel to param_names —
  // the overload signature MultifnReg registers. Dispatch reads them; the
  // per-entry checks are ChkArg / ChkTypeAt instructions. A Generic class's
  // type params are neutralized to Any here, so `param_declared_types` keeps
  // the annotation as written for `f.params[i].type` to report.
  std::vector<std::string> param_types;
  std::vector<std::string> param_declared_types;
  // Parameters that must be supplied: the leading run without a default
  // (defaults are trailing). The prologue's arity guard counts against this
  // and leaves each unsupplied slot TAG_UNFILLED for JumpIfFilled.
  int32_t required = 0;
  // Which parameters carry a default, parallel to param_names: the resolver
  // needs it to tell an unfilled middle slot (defaulted, so TAG_UNFILLED)
  // from a missing required one. `**rest` counts as defaulted — its default
  // is the empty Object the prologue builds.
  std::vector<uint8_t> param_has_default;
  // The `**rest` catch-all's ABI index, and the first keyword-only slot's
  // (after a `*` separator), or -1. Both are what a keyword call resolves
  // names against — see the JitParamMeta the program builds per chunk.
  int32_t kwargs_rest_idx = -1;
  int32_t first_kw_only_idx = -1;
  // The first keyword-only parameter's name, which a surplus positional's
  // error names. Empty when a `**rest` follows the `*` directly.
  std::string_view kw_only_name() const {
    auto i = static_cast<size_t>(first_kw_only_idx);
    if (first_kw_only_idx < 0 || first_kw_only_idx == kwargs_rest_idx ||
        i >= param_names.size())
      return {};
    return param_names[i];
  }
  // Positional callback-arity bounds (cb_max = -1 when a `*args` catch-all
  // removes the upper bound), the same pair the JIT hands the HOF gate.
  int32_t cb_min = 0;
  int32_t cb_max = 0;
  // Whether the body reaches the overflow arguments (`__ARGS__`, or a named
  // `*args`): the prologue keeps their `+1`s for the Array it builds instead
  // of releasing them.
  bool keeps_args = false;
  // Whether a `*args` catch-all removes this overload's upper arity bound.
  bool variadic = false;
  int32_t fn_slot = -1;
  // Where a receiver frame caches the receiver-bound wrapper a value-read of
  // `fn` yields (-1 without a receiver, where the raw closure is the answer).
  // Owned, so the frame ladder releases the single +1 the cache holds.
  int32_t fn_bound_slot = -1;
  // Source name of an overload body (`fn name`, a class member, `new`), read
  // by MultifnReg: it is the user-facing half of the registry key, so a
  // DispatchError names the declaration rather than the internal id. It is
  // also what `f.name` reports, so a plain `fn f` carries it too. An effect
  // fn's maker carries the effect fn's name (FuncInfo::fn_from).
  std::string multifn_name;
  // What `f.params[i].mut` and `f.return_type` report, parallel to
  // param_names for the first (a declared type is param_types').
  std::vector<uint8_t> param_mut;
  std::string return_type;
  // Receiver frames (a class method, a `new` body, the synthetic field-init
  // thunk) bind the JitFn ABI's receiver here; -1 means the frame takes no
  // receiver, and the incoming +1 is released on entry (the JIT's ctor thunk
  // does the same with the class object it is called on). A frame that
  // captured an enclosing `self` also takes the slot, but raw: SelfMerge
  // needs to see the NO_SELF sentinel to know a plain call from a receiver
  // call, so the prologue skips the nil rewrite there. Either way the slot
  // holds what the call delivered for the whole frame: a promotion to a
  // cell and a SelfMerge take copies, never the slot's own +1.
  int32_t self_slot = -1;
  bool self_raw = false;
  // A getter body (`get x() { … }`): a bare `obj.x` read invokes a closure
  // over this chunk rather than yielding a bound method. Read at MakeClosure
  // by both lanes (chunk_closure_flags).
  bool is_getter = false;
  // No `self` among a plain function's free vars (JIT_CLOSURE_SELFLESS).
  bool selfless = false;
  // Method-name tables for ClassMeta, indexed by its `d` operand. Stable
  // storage: the executor hands build_class_meta an array of these c_str()s.
  std::vector<std::vector<std::string>> name_tables;
  // Parallel to name_tables: whether that class is a lowering's state class,
  // whose own slots are promoted body locals rather than methods (the flag
  // build_class_meta stores on the meta, and the receiver rule reads back).
  std::vector<uint8_t> name_table_flags;
  // Parallel to name_tables: the class's own name, which build_class_meta
  // interns onto the meta. ClassMeta's four operands are already spoken for
  // (dest, run, count, table), so it rides the table index like the flags.
  std::vector<std::string> name_table_class;
  // Parallel to name_tables: the declaration's index in
  // VmProgram::class_decls, whose id build_class_meta stamps on the meta.
  std::vector<int32_t> name_table_decl;
  // Capture list: for each free var, the slot (in the CREATING frame's
  // numbering) holding its cell pointer. A fn literal has exactly one
  // creation site — its MakeClosure — so the list lives with the callee
  // chunk instead of being encoded into the instruction.
  std::vector<int32_t> capture_src_slots;
  // Names of the `mut` bindings this chunk closes over, in capture order.
  // `Isolate.spawn` rejects a closure that captures one (the child's copy
  // would silently diverge from the parent's), and the check needs the
  // name for its message. The lowering keys the same fact by fn_ptr; the
  // executor's closures all share one, so the chunk carries it instead.
  std::vector<std::string> mut_capture_names;
  // Does this frame count itself against the recursion limit? Every body
  // does, in its prologue; a constructor thunk forwards its arguments and
  // has no prologue, so it must not uncount on the way out either. It did,
  // and the drift was observable: one `C.new()` left the counter at -1, so
  // a method chain after it got one frame more than the other backends.
  bool counts_frame = false;
  // A generator fn compiled as written (Op::GenStart / Op::Yield).
  bool is_generator = false;
  // Its stack map, by suspension point (chunk_gen_owned_table): what a
  // suspended frame owns, for the collector.
  std::vector<int32_t> gen_owned;
  // One lexical scope's unwind step. A throw at pc runs, from the innermost
  // scope containing it outward: that scope's pending defers, then its own
  // named slots in reverse declaration order — the interpreter's per-scope
  // unwind, which the JIT emits as one cleanup pad per region
  // (finish_scope_cleanup). Chaining the steps rather than releasing the
  // whole frame at once is what keeps `defer` and `drop` interleaved the way
  // the other two backends interleave them.
  //
  // A try body's scope carries `handler`: reaching it ends the unwind, with
  // the caught value in `caught_slot` (written by the dispatcher / the
  // lowered landingpad prelude before the jump). Entries are recorded as
  // scopes close, hence innermost-first: the first one containing pc is the
  // innermost, and `parent` walks outward until -1 ends at the frame.
  // Releasing a range is sound even where an inner step already emptied part
  // of it — Release/CellRelease are destructive and nil-safe, and under the
  // borrow operand contract a throw leaves every register frame-owned.
  static constexpr uint32_t kNoHandler = 0xffffffffu;
  struct Cleanup {
    uint32_t start, end;
    int32_t parent;
    int32_t defer_mark_slot;   // -1: the scope declares no defer
    int32_t slot_lo, slot_hi;  // its named slots, released hi-1 down to lo
    uint32_t cells_before;     // cells that existed here (see slot_cell_rank)
    uint32_t handler = kNoHandler;
    int32_t caught_slot = -1;
    // A for-in's cursor base when this step is that loop's own scope: the
    // ladder closes the iterator as it reaches `dispose_base + kForIter`,
    // so the iteration's bindings — released by the inner steps already
    // walked — die before it, as they do on every other exit.
    int32_t dispose_base = -1;
    // A library frame's step: its entering call site (vm.md §6.2), or -1.
    int32_t site_slot = -1;
  };
  std::vector<Cleanup> cleanups;
  // The statement temporaries live at each pc, delta-coded (an entry only
  // where the set changes; the last one at or before the faulting pc
  // applies). They hold the in-flight `+1`s of the expression that threw and
  // die before the innermost scope's defers — the JIT's release_unwind_temps,
  // whose pool this table stands in for.
  struct TempPoint {
    uint32_t pc, off, len;
  };
  std::vector<TempPoint> temp_points;
  std::vector<int32_t> temp_slots;  // flat backing for TempPoint
  // Program exit releases the top level's own bindings without firing their
  // `drop` (docs §17, and the JIT's suppressed __culebra_main exit): true for
  // chunk 0 only, read by the frame step of both the normal and throw paths.
  bool suppress_frame_drop = false;
  // The frame's own entry in the mark array (-1 for chunk 0, whose exit
  // drops nothing), and how many entries the array needs. `return` and the
  // unwind's frame step resolve from the frame's.
  int32_t owned_frame_depth = -1;
  int32_t owned_depths = 0;
  // Frame-level defer mark slot (-1 when the chunk has no defers). Taken by
  // the chunk's first instruction; a throw that no region catches runs the
  // frame's pending defers back to it before unwinding out (Exec::run_frame's
  // catch-all, the lowering's frame cleanup pad) — the observable slice of
  // the JIT's frame cleanup ladder. Slot releases still fall to the GC
  // backstop on that path (the known Phase 1 residual).
  int32_t defer_mark_slot = -1;
  // The synthetic constructor chunk hands its ABI arguments to
  // build_class_instance untouched (the JIT ctor thunk's shape), so the
  // prologue neither copies them into slots nor releases the surplus — the
  // `new` body it invokes owns both.
  bool forwards_args = false;
  // Per-call argument positions (packed line<<32|col, in argument order),
  // keyed by the Call / CallM instruction's index and kept sorted by it.
  // The JIT bakes the same array into .rodata and hands it to
  // culebra_runtime_set_call_positions at the call site, which is what
  // lets a callee's typed-parameter error report at the argument
  // expression rather than at the call. Entries only exist for calls that
  // pass arguments.
  std::vector<std::pair<uint32_t, std::vector<int64_t>>> call_argpos;
  // pc -> 1 + the `call_argpos` row keyed by it, 0 where none is; derived
  // by build_pos_index like pos_ix, empty until it has run.
  std::vector<uint32_t> argpos_ix;
  // (pc, const index), sorted by pc: the member name a method call read its
  // callee by. Asked only when that callee is nil, which is how a missing
  // member reads: the TypeError that follows tells it by name.
  std::vector<std::pair<uint32_t, int32_t>> call_names;
  // The function chunk each Call / CallM was resolved to, indexed by the
  // instruction, -1 where the callee stays a run-time question. A resolved
  // callee is a name bound once, by a `fn` literal, and never rebound. Only
  // the CODE is static — the closure still rides the register, since its
  // captures are the caller's business — so a resolved site skips the
  // Function gate, answers check_pos_count_cls from the chunk's own
  // signature, and reaches the body without the fn_ptr indirection: the
  // executor enters the frame directly and the lowering emits a direct
  // call. Indexed rather than a sorted side table like call_argpos: the
  // executor's dispatch loop asks once per call, and the answer has to
  // cost less than what it saves. Empty when nothing resolved.
  //
  // `reach` says how the chunk relates to the value in the register, which
  // is what decides whether the site owes a run-time question before it may
  // enter. The three are alternatives, not flags — a site has exactly one
  // shape — and they ride two tag bits of the stored word rather than
  // widening the row: this is the one side table the dispatch loop reads on
  // every call.
  //
  // `callee_in_cell` is the one fact that is not about the code: the `b`
  // operand names a slot holding a CELL, and the callee is the value inside
  // it. The compiler emits that for a name bound once into a cell this frame
  // owns, where the read needs neither a register of its own nor the `+1` a
  // register would have to pay for — the cell's own reference outlives the
  // call (see borrowed_call_head). It survives a revocation, since it
  // describes the instruction's operand rather than the analysis.
  enum class Reach : uint8_t {
    // The callee IS that chunk's closure, and the compiler owes no check —
    // run_resolved's assert is the whole verification.
    Direct = 0,
    // The callee is a `fn name` dispatcher, so the code is static but the
    // closure to enter is the dispatcher's monomorphic body rather than the
    // register's value. Nil there means the shortcut is gone.
    Mono = 1,
    // The chunk is the answer only if the callee really is that chunk's
    // closure: a class member reads its own class name off the RECEIVER
    // (Op::ClsSelf), which is this class only when the receiver is one of
    // its instances — a method value moved onto a foreign object is not.
    Guarded = 2,
    // Mono for an annotated overload: the body is entered only for
    // arguments its gate admits (culebra_runtime_mono_admits); the rest take
    // the dynamic arm, whose picker raises the DispatchError.
    MonoGated = 3,
  };
  static constexpr bool via_dispatcher(Reach r) {
    return r == Reach::Mono || r == Reach::MonoGated;
  }
  struct CallTarget {
    int32_t chunk = -1;
    Reach reach = Reach::Direct;
    bool callee_in_cell = false;
  };
  std::vector<int32_t> call_targets;
  // One per CallKw: how its register run splits into positionals, keyword
  // values and `**` operands, plus the keyword names the resolver binds them
  // by — interned into this chunk's str_arena, so the executor hands the
  // array straight to the runtime resolver.
  struct KwCall {
    bool has_receiver;
    int32_t n_pos, n_kw, n_splat;
    std::vector<const char*> kw_keys;
  };
  std::vector<KwCall> kwcalls;
  // One BArity check: the receivers that resolve the name, and what each owes.
  // `tag` is a receiver tag, or kArityObj for any Object (the dict table) /
  // kArityIter for an iterator-shaped one — the order eval_property resolves
  // in, so at most one of the two ever applies.
  static constexpr int8_t kArityObj = -1;
  static constexpr int8_t kArityIter = -2;
  struct ArityArm {
    int8_t tag;
    int32_t kind_k, msg_k, name_k;  // constant-pool indices
    uint32_t line, col;
  };
  std::vector<std::vector<ArityArm>> arity_checks;

  // Take another chunk's signature as this one's: everything a caller binds
  // against, and nothing about the frame that binds it. The synthetic
  // constructor uses it to speak for the `new` body it forwards to.
  void adopt_signature(const Chunk& src) {
    arity = src.arity;
    required = src.required;
    param_names = src.param_names;
    param_types = src.param_types;
    param_has_default = src.param_has_default;
    kwargs_rest_idx = src.kwargs_rest_idx;
    first_kw_only_idx = src.first_kw_only_idx;
    cb_min = src.cb_min;
    cb_max = src.cb_max;
    variadic = src.variadic;
  }
};

// What a closure built over `c` is (rt_value.inc.h JIT_CLOSURE_*). Both lanes
// derive it from the chunk, at the one moment a closure comes into existence,
// so the answer cannot depend on which of them is running — nor on where the
// body's code happened to land.
inline uint64_t chunk_closure_flags(const Chunk& c) {
  return (c.is_getter ? JIT_CLOSURE_GETTER : 0u) |
         (c.selfless ? JIT_CLOSURE_SELFLESS : 0u);
}

// The argument positions the call at `ix` published, or null when it has
// none (the call site stands in — the interp binder's own fallback).
inline const std::vector<int64_t>* chunk_argpos_search(const Chunk& c,
                                                      size_t ix) {
  auto it = std::lower_bound(
      c.call_argpos.begin(), c.call_argpos.end(), static_cast<uint32_t>(ix),
      [](const auto& e, uint32_t k) { return e.first < k; });
  if (it == c.call_argpos.end() || it->first != static_cast<uint32_t>(ix))
    return nullptr;
  return &it->second;
}

// Asked once per Call, so the search is precomputed (Chunk::argpos_ix).
inline const std::vector<int64_t>* chunk_argpos_at(const Chunk& c, size_t ix) {
  if (ix < c.argpos_ix.size()) {
    const uint32_t row = c.argpos_ix[ix];
    return row ? &c.call_argpos[row - 1].second : nullptr;
  }
  return chunk_argpos_search(c, ix);
}

// The member name the call at `ix` read its callee by, or null
// (Chunk::call_names). Cold: asked on the way to a TypeError.
inline const char* chunk_call_name_at(const Chunk& c, size_t ix) {
  auto it = std::lower_bound(
      c.call_names.begin(), c.call_names.end(), static_cast<uint32_t>(ix),
      [](const auto& row, uint32_t pc) { return row.first < pc; });
  if (it == c.call_names.end() || it->first != static_cast<uint32_t>(ix))
    return nullptr;
  return reinterpret_cast<const char*>(
      c.consts[static_cast<size_t>(it->second)].data);
}

// The function chunk the call at `ix` was resolved to, with chunk -1 when its
// callee stays a run-time question (Chunk::call_targets).
// A row also exists for an unresolved site whose callee is read through a
// cell, so the chunk is biased by one: -1 rides inside the word rather than
// standing for the empty row.
inline constexpr int32_t kNoCallTarget = -1;
inline int32_t encode_call_target(Chunk::CallTarget t) {
  assert(t.chunk >= -1 && t.chunk < (1 << 28));  // the tag bits' room
  return ((t.chunk + 1) << 3) | (static_cast<int32_t>(t.reach) << 1) |
         (t.callee_in_cell ? 1 : 0);
}
inline Chunk::CallTarget decode_call_target(int32_t w) {
  if (w < 0) return {};
  return {(w >> 3) - 1, static_cast<Chunk::Reach>((w >> 1) & 3),
          (w & 1) != 0};
}
inline Chunk::CallTarget chunk_call_target_at(const Chunk& c, size_t ix) {
  return decode_call_target(ix < c.call_targets.size() ? c.call_targets[ix]
                                                      : kNoCallTarget);
}

// Did slot `s` already own a cell where a cleanup step with this many cells
// behind it runs? (Chunk::slot_cell_rank.)
inline bool chunk_slot_is_cell(const Chunk& c, int32_t s,
                               uint32_t cells_before) {
  return s >= 0 && s < static_cast<int32_t>(c.slot_cell_rank.size()) &&
         c.slot_cell_rank[s] < cells_before;
}

// The slots of a range, in the order a release ladder drops them: newest
// declaration first. Equivalent to walking hi-1 down to lo whenever
// declaration order and slot order agree, which is everywhere a forward
// reference did not move a cell ahead of its binding. The one
// implementation both the emitted scope ladders (Compiler::release_order)
// and the runtime unwind (chunk_release_order) call, so throw-path drop
// order agrees with normal-exit drop order by construction.
inline std::vector<int32_t> release_order_by_rank(
    std::span<const uint32_t> ranks, int32_t lo, int32_t hi) {
  std::vector<int32_t> order;
  for (int32_t s = hi - 1; s >= lo; --s) order.push_back(s);
  std::stable_sort(order.begin(), order.end(), [&](int32_t a, int32_t b) {
    auto rank = [&](int32_t s) {
      return s < static_cast<int32_t>(ranks.size())
                 ? ranks[s]
                 : static_cast<uint32_t>(s);
    };
    return rank(a) > rank(b);
  });
  return order;
}

inline std::vector<int32_t> chunk_release_order(const Chunk& c, int32_t lo,
                                                int32_t hi) {
  return release_order_by_rank(c.slot_rank, lo, hi);
}

// The innermost scope whose range covers `pc`, or -1 when the throw is
// outside every scope (the prologue) and only the frame step owes it
// anything. Innermost-first table order makes the first hit the answer.
inline int32_t chunk_innermost_cleanup(const Chunk& c, size_t pc) {
  for (size_t k = 0; k < c.cleanups.size(); ++k)
    if (c.cleanups[k].start <= pc && pc < c.cleanups[k].end)
      return static_cast<int32_t>(k);
  return -1;
}

// The statement temporaries live at `pc`, newest last (the unwind releases
// them in reverse).
// An Op::ReleaseMany's slots: the instruction names a stretch of the chunk's
// one flat array, the way a TempPoint names one of `temp_slots`. One reader
// for the three lanes, so none of them can decode the pair differently.
inline std::span<const int32_t> chunk_release_run(const Chunk& c,
                                                  const Insn& in) {
  return {c.release_slots.data() + in.a, static_cast<size_t>(in.b)};
}

inline std::span<const int32_t> chunk_temps_at(const Chunk& c, size_t pc) {
  auto it = std::upper_bound(
      c.temp_points.begin(), c.temp_points.end(), static_cast<uint32_t>(pc),
      [](uint32_t k, const auto& e) { return k < e.pc; });
  if (it == c.temp_points.begin()) return {};
  --it;
  return {c.temp_slots.data() + it->off, it->len};
}

// The lowest slot an in-flight temporary may sit at and still be abandoned by
// a throw here. A culebra throw is caught by the first enclosing try, and the
// statement it resumes into is the one holding that try — so a temporary
// BELOW that scope belongs to a statement the catch carries on evaluating
// (`to_string(try { … } catch e { … })` holds its callee in one), while
// everything above it belongs to a statement the throw abandoned. With no try
// on the way out, the throw leaves the frame and every temp is abandoned.
inline int32_t chunk_temp_floor(const Chunk& c, size_t pc) {
  for (int32_t k = chunk_innermost_cleanup(c, pc); k >= 0;) {
    const auto& cu = c.cleanups[static_cast<size_t>(k)];
    if (cu.handler != Chunk::kNoHandler) return cu.slot_lo;
    k = cu.parent;
  }
  return 0;
}

// The slots a generator frame suspended ahead of `pc` owns a reference
// through, each as `slot * 2 + is_cell`: what a throw at `pc` would release
// (Exec::unwind) — the statement temporaries in flight, then every open
// scope's range, innermost first, a slot counted once the way the destructive
// releases count it. The borrow operand contract is what makes it exact: a
// register in an open scope's range is nil, a scalar or an owned reference
// wherever a throw can happen, and a yield is such a place.
inline std::vector<int32_t> chunk_gen_owned_slots(const Chunk& c, size_t pc) {
  std::vector<int32_t> out;
  std::vector<bool> seen(static_cast<size_t>(c.num_slots), false);
  auto add = [&](int32_t s, bool cell) {
    if (s < 0 || s >= c.num_slots || seen[static_cast<size_t>(s)]) return;
    seen[static_cast<size_t>(s)] = true;
    out.push_back(s * 2 + (cell ? 1 : 0));
  };
  for (int32_t t : chunk_temps_at(c, pc)) add(t, false);
  for (int32_t k = chunk_innermost_cleanup(c, pc); k >= 0;) {
    const auto& cu = c.cleanups[static_cast<size_t>(k)];
    for (int32_t s = cu.slot_lo; s < cu.slot_hi; ++s)
      add(s, chunk_slot_is_cell(c, s, cu.cells_before));
    k = cu.parent;
  }
  return out;
}

// A generator chunk's stack map (JitGenFrame::owned): the number of
// suspension points, where each point's run starts (and where the last ends),
// the runs. Point k is the GenStart / Yield whose `c` operand is k.
inline std::vector<int32_t> chunk_gen_owned_table(const Chunk& c) {
  std::vector<std::vector<int32_t>> runs;
  for (size_t pc = 0; pc < c.code.size(); ++pc) {
    if (c.code[pc].op != Op::GenStart && c.code[pc].op != Op::Yield) continue;
    runs.push_back(chunk_gen_owned_slots(c, pc + 1));
    assert(c.code[pc].c == static_cast<int32_t>(runs.size()));
  }
  auto n = static_cast<int32_t>(runs.size());
  std::vector<int32_t> t{n};
  int32_t at = n + 2;
  for (const auto& r : runs) {
    t.push_back(at);
    at += static_cast<int32_t>(r.size());
  }
  t.push_back(at);
  for (const auto& r : runs) t.insert(t.end(), r.begin(), r.end());
  return t;
}

struct VmProgram;

// The chunk an executor closure runs. Exec::prepare fills it — compile_module
// returns the program by value, so its final address exists only at run time.
struct VmFnDesc {
  const VmProgram* prog = nullptr;
  int32_t chunk = -1;
};

// What an executor closure's `meta` points at: the keyword resolver's view of
// its chunk and, behind it, the chunk itself. Every executor closure enters
// through one trampoline, so the code address cannot say which chunk to
// interpret; the metadata the closure already carries does, and it crosses
// an isolate with the closure. `meta` first, so the pointer is to both.
struct VmChunkRef {
  JitParamMeta meta{};
  VmFnDesc desc{};
};
static_assert(std::is_standard_layout_v<VmChunkRef>);

// A chunk's parameter metadata in the shape the runtime's keyword resolver
// reads. The resolver is handed a `const JitParamMeta*` and indexes arrays of
// cstrings out of it, so the strings and the arrays need somewhere stable to
// live: this owns them for the program's lifetime, like the module-level
// globals the lowering bakes for the same purpose.
struct VmChunkMeta {
  std::vector<const char*> names;
  std::vector<const char*> types;
  std::vector<const char*> declared_types;
  std::vector<uint8_t> has_default_bits;
  std::vector<uint8_t> mut_bits;
  std::vector<const char*> mut_captures;
  std::string fn_name;
  std::string return_type;
  VmChunkRef ref{};
};

// A compiled module: chunk 0 is the top level; every function literal adds
// one (reserved in creation order, so nested literals interleave freely).
struct VmProgram {
  std::vector<Chunk> chunks;
  // One per chunk, built before the run: what a keyword call binds against,
  // and what a closure over the chunk names it by.
  std::vector<std::unique_ptr<VmChunkMeta>> param_metas;
  // The entry module's path, for the debug instructions: they only exist in
  // statements compiled from it (the stdlib prologues get none), so one path
  // per program answers "where is this frame stopped".
  std::string source_path;
  // Compiler scratch, cleared before the program is handed back: where each
  // resolved call site landed, keyed by the cell its callee traces back to
  // (Binding::Known::cell). A capture chain ends at the cell the declaring
  // frame owns, so every site a name's value reaches — however deep — is
  // under one key, and a re-declaration writing that cell strikes them all.
  struct CallSiteRef {
    int32_t chunk;
    uint32_t pc;
  };
  std::map<int64_t, std::vector<CallSiteRef>> resolved_by_cell;
  // The same for the reads a constant binding folded (Binding::Known::
  // constant): each is a LoadConst standing in for the CellGet of `slot`
  // it would otherwise have been, which is what revocation writes back.
  struct ConstSiteRef {
    int32_t chunk;
    uint32_t pc;
    int32_t slot;
  };
  std::map<int64_t, std::vector<ConstSiteRef>> const_sites_by_cell;
  int64_t next_known_cell = 0;
  // One id slot per class declaration this program compiled
  // (Compiler::class_decl_index), 0 until the first meta the declaration
  // builds asks it for an id (culebra_runtime_class_decl_id): the
  // executor's, written through a const program as the inline caches are.
  // A lowered module keeps the same slots as its own globals.
  mutable std::vector<uint64_t> class_decls;
};

// Build the keyword-resolver's view of every chunk. Called once, before the
// program runs, from whichever lane is about to execute it.
inline void build_param_metas(VmProgram& p) {
  if (!p.param_metas.empty()) return;
  p.param_metas.reserve(p.chunks.size());
  for (const auto& c : p.chunks) {
    auto m = std::make_unique<VmChunkMeta>();
    m->fn_name = c.multifn_name;
    m->return_type = c.return_type;
    for (size_t i = 0; i < c.param_names.size(); i++) {
      m->names.push_back(c.param_names[i].c_str());
      m->types.push_back(i < c.param_types.size() ? c.param_types[i].c_str()
                                                  : "");
      m->declared_types.push_back(
          i < c.param_declared_types.size()
              ? c.param_declared_types[i].c_str()
              : "");
    }
    for (const auto& nm : c.mut_capture_names)
      m->mut_captures.push_back(nm.c_str());
    size_t n = m->names.size();
    m->has_default_bits.assign((n + 7) / 8, 0);
    m->mut_bits.assign((n + 7) / 8, 0);
    for (size_t i = 0; i < n && i < c.param_has_default.size(); i++)
      if (c.param_has_default[i])
        m->has_default_bits[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
    for (size_t i = 0; i < n && i < c.param_mut.size(); i++)
      if (c.param_mut[i])
        m->mut_bits[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
    m->ref.meta = JitParamMeta{m->names.data(),
                               m->has_default_bits.data(),
                               n,
                               c.kwargs_rest_idx,
                               c.first_kw_only_idx,
                               m->fn_name.c_str(),
                               m->return_type.c_str(),
                               m->mut_bits.data(),
                               m->types.data(),
                               m->declared_types.data(),
                               c.cb_min,
                               c.cb_max,
                               m->mut_captures.empty()
                                   ? nullptr
                                   : m->mut_captures.data(),
                               static_cast<int64_t>(m->mut_captures.size())};
    p.param_metas.push_back(std::move(m));
  }
}

// What `ReplBind` records — the three ways a name's mutability is decided.
enum class ReplBindMode : int32_t { Let = 0, Mut = 1, Assign = 2 };

// How much debug instrumentation a compiled unit carries. `Off` is what a
// plain run compiles: `debugger` is the no-op it is on the other backends,
// and no statement costs an instruction it would not otherwise emit.
enum class Debug : int32_t {
  Off = 0,
  Break = 1,  // `--debug`: only `debugger` breaks (the JIT's `debugger`)
  Step = 2,   // a debug session: every statement in user source can stop
};

// One live executor frame, as a debugger reads it. The register window is on
// the executor's machine stack, so an entry means something only while that
// frame is still on it — which is exactly as long as the hook holds the
// thread. `line` is the boundary the frame is stopped at: for the innermost
// frame the statement about to run, for every other one the call it is
// waiting on, which is what a call stack shows.
struct DbgFrame {
  const VmProgram* prog;
  const Chunk* chunk;
  JitValue* regs;
  size_t pc = 0;
  int64_t line = 0, col = 0;
};

// What a statement boundary reports. `force` marks the `debugger` statement,
// which breaks whether or not anything asked to stop here.
using DbgHook = std::function<void(bool force, int64_t line, int64_t col)>;

// Per-thread, for the reason the interpreter's debug substate is: the frames
// belong to whichever thread runs the program, and every query runs on that
// thread while it is parked inside the hook.
struct DbgState {
  DbgHook hook;
  std::vector<DbgFrame> frames;
  bool tracking = false;  // a session is attached, so frames are kept
};

inline DbgState& dbg_state() {
  static thread_local DbgState s;
  return s;
}

// The REPL's top level: one cell per name, alive for the whole session. It
// is the interp REPL's single persistent Environment, entry for entry — a
// line compiles to its own program and nothing of that program's frame
// survives it, so what a declaration must outlive the line in is here. Cells
// are also the currency of the VM's closure captures, which is what makes a
// closure built on one line see the value a later line puts in the name
// (probed: `let h = fn(){ later }` then `let later = 5`).
class ReplSession {
 public:
  // The cell for `name`, minted holding the unbound sentinel — so a name no
  // line has declared reads as the NameError a lazy forward reference gives.
  JitCell* cell(std::string_view name) {
    if (auto it = entries_.find(name); it != entries_.end()) return it->second.cell;
    auto* c = culebra_runtime_cell_new(TAG_NO_SELF, 0);
    // A map node is a C++-held root the conservative stack scan cannot see,
    // so every cell is pinned for the session.
    _gc_heap().pin(c);
    return entries_.emplace(std::string(name), Entry{c, false}).first->second.cell;
  }

  // Whether a declaration for `name` has actually run. Derived from the cell
  // rather than tracked separately: `let x = boom()` mints the cell and then
  // throws, and the interp leaves `x` undeclared for exactly that reason.
  bool declared(std::string_view name) {
    auto it = entries_.find(name);
    return it != entries_.end() && it->second.cell->value.tag != TAG_NO_SELF;
  }

  // The names declared() answers true for.
  std::vector<std::string> declared_names() {
    std::vector<std::string> out;
    for (const auto& [name, e] : entries_)
      if (e.cell->value.tag != TAG_NO_SELF) out.push_back(name);
    return out;
  }

  bool is_mut(std::string_view name) {
    auto it = entries_.find(name);
    return it != entries_.end() && it->second.is_mut;
  }

  // What the name holds right now. The compiler reads this to decide whether
  // a `fn name` declaration appends to a dispatcher an earlier line
  // installed; the session cannot change between compiling a line and
  // running it, so the answer still holds when the code runs.
  JitValue value(std::string_view name) {
    auto it = entries_.find(name);
    return it == entries_.end() ? JitValue{TAG_NO_SELF, 0} : it->second.cell->value;
  }

  void set_mut(std::string_view name, bool is_mut) {
    (void)cell(name);  // ReplCell has normally minted it already
    entries_.find(name)->second.is_mut = is_mut;
  }

  // Hands every cell back. The session a thread falls back to lives as long
  // as its Runtime and never calls this; a debugger's does, since it builds
  // one session per expression it evaluates (see ReplSessionSwap).
  void release_all() {
    // Drained rather than walked: releasing a cell can run culebra code (a
    // `drop` body), and that code can mint a cell of its own — an entry
    // inserted behind the cursor of a plain loop would be cleared without ever
    // being unpinned.
    while (!entries_.empty()) {
      auto batch = std::exchange(entries_, {});
      for (auto& [name, e] : batch) {
        _gc_heap().unpin(e.cell);
        culebra_runtime_cell_release(e.cell);
      }
    }
  }

 private:
  struct Entry {
    JitCell* cell;
    bool is_mut;
  };
  std::map<std::string, Entry, std::less<>> entries_;
};

// One session per Runtime: the REPL, `culebra test` and a debugger each open
// one, and the compiler and the executor have to agree on which it is. A debugger evaluating an expression
// in a paused frame borrows the same machinery for the length of that one
// expression — the frame's names are its session — so which session is
// current is a swappable pointer rather than a fixed object.
inline ReplSession*& current_repl_session() {
  // thread_local (the dbg_state shape): an embedding host may run sessions
  // on several threads, and a debugger's expression session must not leak
  // into another thread's REPL.
  static thread_local ReplSession* cur = nullptr;
  return cur;
}

inline ReplSession& repl_session() {
  auto* cur = current_repl_session();
  if (cur) return *cur;
  // Per Runtime, not per process: a session's cells live on a Runtime's heap
  // (kSlotReplSession).
  return culebra::runtime_substate<ReplSession>(culebra::kSlotReplSession);
}

// Makes `session` the one the compiler and the executor see, and hands its
// cells back on the way out.
struct ReplSessionSwap {
  ReplSession session;
  ReplSession* saved;
  ReplSessionSwap() : saved(current_repl_session()) {
    current_repl_session() = &session;
  }
  ~ReplSessionSwap() {
    // Released while still current: a cell's last reference can run culebra
    // code — a `drop` body, a closure's captures — and that code is this
    // session's, so it must resolve its session cells here and not in
    // whichever session happened to be current before.
    session.release_all();
    current_repl_session() = saved;
  }
  ReplSessionSwap(const ReplSessionSwap&) = delete;
  ReplSessionSwap& operator=(const ReplSessionSwap&) = delete;
};

// ReplBind's work. What mutability a REPL name carries is session state, not
// something the line writing it can settle on its own: an earlier line may
// have declared it `mut` and a later one may take that back while a closure
// compiled in between still holds the cell — which the interp gets right by
// checking its env entry on every write, and so does this.
inline void repl_bind(const char* name, ReplBindMode mode, bool builtin,
                      std::pair<int64_t, int64_t> pos) {
  auto& s = repl_session();
  if (mode != ReplBindMode::Assign) {
    s.set_mut(name, mode == ReplBindMode::Mut);
    return;
  }
  // A write to a name no line has declared: the store that follows declares
  // it, immutably (`w = 3` then `w = 4` is an ImmutableError). A stdlib name
  // is the exception — a bare assignment does not shadow a root binding, it
  // is refused by it (`println = 5`).
  if (!s.declared(name)) {
    if (builtin) culebra_runtime_immutable_assign(name, pos.first, pos.second);
    return;
  }
  if (!s.is_mut(name))
    culebra_runtime_immutable_assign(name, pos.first, pos.second);
}

// Where the value of a line's last statement lands, for the prompt to echo.
// `\x1f` cannot appear in an identifier, so the name collides with nothing a
// user can type (field_init_slot_name's trick).
inline constexpr const char* kReplResultName = "\x1f__repl_result";

// The covering `positions` row, searched. What pos_ix is built from, and what
// chunk_pos_at falls back to before it exists.
inline std::pair<int64_t, int64_t> chunk_pos_search(const Chunk& c, size_t pc) {
  // `positions` is built append-only in emit order, so it is sorted by
  // first_insn — binary-search the covering entry.
  auto it = std::upper_bound(
      c.positions.begin(), c.positions.end(), pc,
      [](size_t v, const PosEntry& e) { return v < e.first_insn; });
  if (it == c.positions.begin()) return {0, 0};
  --it;
  return {it->line, it->col};
}

// Asked once per Call and by every arm that reports at its own position, so
// the search is precomputed (Chunk::pos_ix).
inline std::pair<int64_t, int64_t> chunk_pos_at(const Chunk& c, size_t pc) {
  if (pc < c.pos_ix.size()) {
    const uint32_t row = c.pos_ix[pc];
    if (row == 0) return {0, 0};
    const PosEntry& e = c.positions[row - 1];
    return {e.line, e.col};
  }
  return chunk_pos_search(c, pc);
}

// A property read the way emit_property_get's IR makes it, for the executor
// arms that read through it (PropVal with a declared tag, PropRaw, MethGate,
// PropCo): the site cache's own answer, then its proto answer, and on a miss
// or a receiver that is no Object, the runtime's prop_get, which answers
// everything else and primes the cache. A borrowed view. `pos` gives the
// (line, col) a miss's errors anchor at. `as_callee` marks a method call's
// callee read (PropRaw), whose scalar receiver is told as a missing method.
template <class Pos>
inline JitValue vm_prop_get(const JitValue& recv, const Chunk::PropSite& site,
                            Pos pos, bool as_callee = false) {
  if (recv.tag == TAG_OBJECT) {
    auto* obj = reinterpret_cast<JitObject*>(recv.data);
    if (auto* hit = _ic_own_hit(obj, site.get)) return *hit;
    if (auto* hit = _ic_proto_hit(obj, site.get)) return *hit;
  }
  auto [line, col] = pos();
  return culebra_runtime_prop_get(static_cast<int8_t>(recv.tag), recv.data,
                                  site.key, &site.get, line, col,
                                  /*own_receiver=*/false, as_callee);
}

// The property writes' receiver gate (the lowering's require_object_recv):
// only an Object carries writable members.
template <class Pos>
inline void vm_require_object_recv(const JitValue& recv, const char* key,
                                   Pos pos) {
  if (recv.tag == TAG_OBJECT) return;
  auto [line, col] = pos();
  culebra_runtime_member_set_reject(line, col, key,
                                    static_cast<int8_t>(recv.tag));
}

// Derive pos_ix from `positions`, and argpos_ix from `call_argpos`. Runs
// once per chunk, after every pass that moves pcs (compile_unit asserts the
// indexes still agree with the searches).
inline void build_pos_index(Chunk& c) {
  c.pos_ix.clear();
  c.pos_ix.reserve(c.code.size());
  size_t row = 0;
  for (size_t pc = 0; pc < c.code.size(); ++pc) {
    // Where the search's upper_bound lands: one past the covering entry, and
    // 0 before the first one.
    while (row < c.positions.size() && c.positions[row].first_insn <= pc) ++row;
    c.pos_ix.push_back(static_cast<uint32_t>(row));
  }
  c.argpos_ix.assign(c.code.size(), 0);
  for (size_t r = 0; r < c.call_argpos.size(); ++r)
    if (c.call_argpos[r].first < c.argpos_ix.size())
      c.argpos_ix[c.call_argpos[r].first] = static_cast<uint32_t>(r + 1);
}

// Does every pc read the same through the index as through the search? The
// assert lane's check (`just test-assert`, CI's linux-assert); release builds
// never call it.
inline bool pos_index_agrees(const VmProgram& p) {
  for (const Chunk& c : p.chunks) {
    if (c.pos_ix.size() != c.code.size()) return false;
    for (size_t pc = 0; pc < c.code.size(); ++pc)
      if (chunk_pos_at(c, pc) != chunk_pos_search(c, pc) ||
          chunk_argpos_at(c, pc) != chunk_argpos_search(c, pc))
        return false;
  }
  return true;
}

// The instructions whose `c` names a Chunk::PropSite rather than a const.
inline bool op_names_prop_site(Op op) {
  return op_effect(op).flags & kPropSite;
}

// Does every one of them name a site of its own chunk? The assert lane's
// check, as pos_index_agrees.
inline bool prop_sites_agree(const VmProgram& p) {
  for (const Chunk& c : p.chunks)
    for (const Insn& in : c.code)
      if (op_names_prop_site(in.op) &&
          (in.c < 0 || static_cast<size_t>(in.c) >= c.prop_sites.size()))
        return false;
  return true;
}

// AST -> VmProgram. The front end is the shared FnAnalysis — the same passes
// the JIT runs — so the shadow check and the per-function capture/flag
// analysis are backend-symmetric by construction (captured_locals decides
// which bindings live in cells; free_vars becomes each chunk's capture
// list; uses_fn places the recursion handle). Slot assignment itself is
// the scope stack below.
// What compile_fn_chunk needs beyond parameters and a body: a class member's
// wiring, and the answers only the declaring scope has. `receiver` binds the
// ABI's `self`.
struct MemberOpts {
  bool receiver = false;
  // A free function or lambda; members get `self` through the ABI instead.
  bool plain = false;
  // This chunk is a class's `new` body: the one parameter list a field
  // parameter (`@x`) may appear in.
  bool ctor = false;
  // This chunk IS the synthetic field-init thunk: its body is the declared
  // field stores rather than the AST's.
  const std::vector<const peg::Ast*>* thunk_fields = nullptr;
  // This chunk is a `new` body with declared fields to put in place before
  // its own statements run. At most one of the two is set, on the question
  // compile_class_decl's fields_need_a_thunk asks: run the thunk
  // `field_init_owner` names (reached through the hidden capture fn_analysis
  // gave this body), or emit the same stores right here. A class with no
  // declared fields sets neither.
  const peg::Ast* field_init_owner = nullptr;
  const std::vector<const peg::Ast*>* prologue_fields = nullptr;
  // Those fields are a `@packable` class's: only a scalar type goes on the
  // slot, the others being its byte layout's (Compiler::field_check).
  bool fields_packable = false;
  // Those fields are a `@value` class's, whose annotations read its own type
  // parameters alone (culebra::value_field_annotation): these.
  const std::vector<std::string_view>* fields_value_params = nullptr;
  // The fields the class's `new` overloads take as field parameters
  // (culebra::field_param_names): the thunk's own parameter list, one slot
  // per field in declaration order (`thunk_params`), and the argument list
  // a `new` body hands it (`finit_params`) — its own value where it has
  // one, the unfilled sentinel where it does not.
  const std::vector<std::string>* thunk_params = nullptr;
  const std::vector<std::string>* finit_params = nullptr;
  // The enclosing class's constructor chunk, reserved before the members
  // compiled, so `Name.new(...)` inside a member resolves — behind the guard
  // its receiver-read name owes (Chunk::Reach::Guarded).
  int32_t owner_ctor_chunk = -1;
  // This is the ONLY `fn name` declaration of its name in the scope around
  // it (Scope::sole_multifn, and not a REPL line appending to an earlier
  // one), so its dispatcher's table has one entry for as long as the
  // dispatcher lives. The body's own recursive calls stand on that: `name`
  // inside reads the dispatcher, and this says which chunk it reaches.
  bool sole_multifn = false;
  // What the enclosing class declares about its fields, for a member's own
  // `self.x` reads. The receiver is not proven to be an instance of the
  // class — a method value moved onto a foreign object is the reason
  // Chunk::Reach::Guarded exists — so the read verifies the tag it was
  // promised, exactly as it does for a class-typed parameter.
  const culebra::ClassFieldTypes* owner_fields = nullptr;
  const culebra::ClassFieldClasses* owner_field_classes = nullptr;
};

// What a call in a postfix chain reaches, when the compiler can name it: the
// `fn` literal the head expression IS, a binding bound once to one
// (Binding::Known), or the constructor of a class the head names. `cell` is
// where that value lives, so a later declaration overwriting it can strike
// the site; `reach` is how the chunk relates to the value the site will hold
// — the same three shapes Chunk::CallTarget records.
struct StaticCallee {
  int32_t chunk = -1;
  int64_t cell = -1;
  Chunk::Reach reach = Chunk::Reach::Direct;
};

// What a construct outside the slice raises while the module compiles. A
// function literal catches it and becomes a chunk whose whole body is the
// rejection (compile_fn_chunk), so the rest of the module still compiles and
// only a call that actually reaches the construct sees VmError; anywhere
// else it reaches compile_module and the module is rejected as a whole.
struct Unsupported {
  std::string what;
  size_t line, col;
};

// --- Refcount elision -------------------------------------------------------
//
// Which of a chunk's Release instructions, and of its MoveRetains' retains,
// do nothing.
//
// The compiler emits the bookkeeping unconditionally: every slot a scope owns
// gets a Release on the way out, every borrowed copy a retain, every
// assignment a Release of what it overwrites. On a slot that only ever holds
// a Long the runtime call is a no-op — but the executor still fetches and
// dispatches the instruction, and that is most of what a hot loop runs.
//
// This is the analysis half: a forward dataflow over the chunk with a
// two-point lattice (NonRc < Unknown), answering whether the slot a Release
// names, or a MoveRetain copies from, can hold a refcounted value there. The
// answer is keyed by pc and applied to the finished chunk (apply_rc_elision;
// compile_unit says why that is a deletion pass and not a second emission).
//
// Safety is in the conservative rows, not the coverage. Every op has a
// kOpEffects row, and one whose write set was not read off Exec's switch is
// a Clobber row: it sets EVERY slot to Unknown, so it costs precision and
// never correctness. Only rows read off that switch say anything narrower.
//
// What it does NOT cover: an edge. The default protects against an unknown
// effect, not against a branch this file does not know about — a missing edge
// leaves a state that is optimistic rather than conservative. `rc_successors`
// is therefore the one part that must track Lowering::lower_chunk's block
// leaders op for op (see the note there).
// One producer whose result can go straight where the `Take` after it was
// going to put it: `code[at].a = dest`, and the Take itself is marked dead.
struct Coalesce {
  uint32_t at;
  int32_t dest;
};

struct RcPlan {
  // Per chunk, one byte per instruction: 1 where the instruction is dead —
  // provably a no-op — and may be deleted. Three analyses fill this in, over
  // disjoint op sets (Release; OwnedMark/OwnedExit; the `Take` a producer
  // can absorb), so their answers just OR together into one plan.
  std::vector<std::vector<char>> dead;
  // Per chunk, the destination rewrites the third one asks for. A rewrite,
  // not a delete, so it rides beside `dead` rather than in it.
  std::vector<std::vector<Coalesce>> coalesce;
  // Per chunk, the instructions whose op changes: a `MoveRetain` whose
  // retain does nothing into a `Move`, or one followed by its source's
  // `Release` (which `dead` carries) into a `Take`.
  std::vector<std::vector<std::pair<uint32_t, Op>>> retag;

  bool any() const {
    bool rewrites =
        std::any_of(coalesce.begin(), coalesce.end(),
                    [](const std::vector<Coalesce>& v) { return !v.empty(); }) ||
        std::any_of(retag.begin(), retag.end(), [](const auto& v) {
          return !v.empty();
        });
    return rewrites ||
           std::any_of(dead.begin(), dead.end(), [](const std::vector<char>& d) {
             return std::find(d.begin(), d.end(), 1) != d.end();
           });
  }
};

namespace rc_detail {

// One bit per slot, `Unknown` set. The lattice is two points, so the state is
// a bitmap and the join is `|=` — which keeps a big chunk's state in cache
// (the worst chunk measured is 8898 instructions over 261 slots: 290 KB of
// words against 2.3 MB of bytes) and makes ClobberAll a word-wise fill.
using RcWords = std::vector<uint64_t>;
inline size_t rc_words_for(size_t slots) { return (slots + 63) / 64; }
inline bool rc_unknown(const RcWords& w, size_t base, size_t slot) {
  return (w[base + slot / 64] >> (slot % 64)) & 1;
}
inline void rc_set(RcWords& w, size_t base, size_t slot, bool unknown) {
  uint64_t bit = uint64_t{1} << (slot % 64);
  if (unknown) w[base + slot / 64] |= bit;
  else w[base + slot / 64] &= ~bit;
}

// Where control goes from an instruction: its kOpEffects flow, which
// Lowering::lower_chunk's block leaders (its "Pass 1") read too. A branch
// the flow does not name is the dangerous direction: the target's state
// stays optimistic and a live refcount instruction can be dropped.
struct Succ {
  int32_t target = -1;
  bool fall = true;
};
inline Succ rc_successors(const Insn& in) {
  switch (op_effect(in.op).flow) {
    case OpFlow::Jump: return {in.a, false};
    case OpFlow::Branch: return {in.b, true};
    case OpFlow::Enter: return {in.b, false};
    case OpFlow::Exit: return {-1, false};
    case OpFlow::Fall:
    case OpFlow::Suspend: return {-1, true};
  }
  return {-1, true};
}

// The pcs a jump can land on. Two passes need them for the same reason —
// a rewrite that spans instructions must not be entered in the middle.
inline void mark_jump_targets(const Chunk& c, std::vector<char>& out) {
  for (const Insn& in : c.code) {
    int32_t t = rc_successors(in).target;
    if (t >= 0 && static_cast<size_t>(t) < out.size())
      out[static_cast<size_t>(t)] = 1;
  }
}

// Whether a value of one of these tags can be refcounted.
inline bool rc_tags(CulebraTagSet tags) {
  for (int8_t t = 0; t < 16; ++t)
    if (_culebra_tag_set_has(tags, t) && _is_refcounted_value_tag(t))
      return true;
  return false;
}

// The transfer function: what one instruction does to the slot state, by its
// kOpEffects row. An op not read off Exec's switch is a Clobber row, so the
// safety argument above has no second door.
inline void rc_apply(const Chunk& c, const Insn& in, RcWords& out,
                     size_t slots) {
  auto set = [&](int32_t s, bool unknown) {
    if (s >= 0 && static_cast<size_t>(s) < slots)
      rc_set(out, 0, static_cast<size_t>(s), unknown);
  };
  auto unknown = [&](int32_t s) {
    return !(s >= 0 && static_cast<size_t>(s) < slots) ||
           rc_unknown(out, 0, static_cast<size_t>(s));
  };
  switch (op_effect(in.op).out) {
    case OpOut::Clobber:
      std::fill(out.begin(), out.end(), ~uint64_t{0});
      break;
    case OpOut::None: break;
    // A Bool, Long or Float whatever the inputs were — or nil, which Release
    // leaves behind (it is destructive by contract).
    case OpOut::Scalar: set(in.a, false); break;
    // A flat layout's fields are Long, Float or Bool.
    case OpOut::ScalarRun:
      for (int32_t k = 0; k < in.c; ++k) set(in.a + k, false);
      break;
    case OpOut::Const:
      set(in.a, _is_refcounted_value_tag(
                    static_cast<int8_t>(c.consts[in.b].tag)));
      break;
    // A MoveRetain's retain changes a refcount, not a slot's class.
    case OpOut::Copy: set(in.a, unknown(in.b)); break;
    case OpOut::Take:
      set(in.a, unknown(in.b));
      set(in.b, false);  // left nil
      break;
    // Arithmetic whose operands are both never refcounted either produces a
    // number or throws: the `__op__` dispatch and the in-place Tensor arm
    // each need a refcounted receiver to reach.
    case OpOut::Arith: set(in.a, unknown(in.b) || unknown(in.c)); break;
    // A call writes the caller's frame in exactly two places, and the
    // second one is the interesting half: the argument run is left NIL,
    // because the callee took each argument's `+1` (Exec's `Call`, and the
    // `Drain` run_resolved's fast path carries for the same reason — both
    // arms, and the throw path of each, nil the same run). The result is
    // whatever the callee returned, so it is the one slot that goes
    // Unknown. Nothing else in this frame moves: a callee runs on its own
    // registers, so what it does is not this frame's business.
    //
    // Order matters where the destination aliases an argument slot: the
    // drain happens as the call returns and the result is stored after it,
    // so the result wins. `CallM` runs one slot wider — the receiver sits
    // at `c`, ahead of the `d` arguments.
    case OpOut::Call: {
      const int32_t last = in.c + in.d - (in.op == Op::Call ? 1 : 0);
      for (int32_t r = in.c; r <= last; ++r) set(r, false);  // nil
      set(in.a, true);
      break;
    }
    // A getter, a setter or a dunder runs on a frame of its own, so what an
    // op reads or stores through an object moves no register but its own.
    case OpOut::Any: set(in.a, true); break;
    // A field the compiler typed (Compiler::declared_read_tag) is read as a
    // scalar of that tag, or the read throws.
    case OpOut::Field:
      set(in.a, in.d == 0 ||
                    _is_refcounted_value_tag(static_cast<int8_t>(in.d)));
      break;
    // Past a check that passed, the slot holds what the check admits: an
    // exact annotation's tags, or the tags an entry check settled.
    case OpOut::Checked: {
      const auto* t = c.type_sites[static_cast<size_t>(in.b)];
      if (t->exact && !rc_tags(t->tags)) set(in.a, false);
      break;
    }
    case OpOut::Settled:
      if (!rc_tags(static_cast<CulebraTagSet>(in.b))) set(in.a, false);
      break;
    // A cell pointer rides its slot as a Long. CellNew reads the slot's old
    // pointer to release it (its row reads a), which is what keeps the nil
    // a Release leaves in a slot that once held a cell.
    case OpOut::Cell:
      set(in.a, false);
      set(in.b, false);
      break;
    case OpOut::Consume: set(in.b, false); break;
  }
}

// What one instruction READS, for the liveness half: its kOpEffects reads.
// A row not read off Exec's switch is kReadsAll, so a value an op consumes is
// never mistaken for dead.
//
// Reads are where a register machine stops being one instruction one slot.
// A for-in cursor is a run of eleven slots addressed off a base (ForSlot), and
// ForDispose reads all of them from `regs + a` — which is exactly the slot a
// stale value must not reach, since dispose interprets the run rather than
// just releasing it. Every For* op therefore reads its whole run.
template <class Read, class ReadAll>
inline void rc_reads(const Chunk& c, const Insn& in, Read read,
                     ReadAll read_all) {
  const uint16_t r = op_effect(in.op).reads;
  if (r & kReadsAll) return read_all();
  if (r & kReadsA) read(in.a);
  if (r & kReadsB) read(in.b);
  if (r & kReadsC) read(in.c);
  if (r & kReadsD) read(in.d);
  if (r & kReadsForRun)
    for (int32_t k = 0; k < kForSlots; ++k) read(in.a + k);
  // A call reads the callee and the run it hands over — the same two
  // things rc_apply writes back (the result, and the run it leaves nil).
  // `CallM`'s receiver sits at `c`, one ahead of its arguments, so its run
  // is one wider. Nothing else of this frame reaches the callee: it runs
  // on registers of its own.
  if (r & kReadsCallRun) {
    read(in.b);
    const int32_t last = in.c + in.d - (in.op == Op::Call ? 1 : 0);
    for (int32_t k = in.c; k <= last; ++k) read(k);
  }
  if (r & kReadsArgRun)
    for (int32_t k = 0; k < in.d; ++k) read(in.b + k);
  if (r & kReadsBoxRun) {
    const auto n = c.value_box_specs[static_cast<size_t>(in.c)].keys.size();
    for (size_t k = 0; k < n; ++k) read(in.b + static_cast<int32_t>(k));
  }
  if (r & kReadsStoreRun) {
    const auto& vs = c.value_store_specs[static_cast<size_t>(in.d)];
    read(vs.recv), read(vs.box);
    for (int32_t k = 0; k < vs.n; ++k) read(in.b + k);
  }
}

// What one instruction WRITES, for the same walk: liveness has to know where
// a value stops being live, and the only writes it may trust are the ones
// rc_apply already models (kWritesA). Everything else stays live.
inline int32_t rc_single_write(const Insn& in) {
  return op_effect(in.op).flags & kWritesA ? in.a : -1;
}

// Is `.a` a pure destination for this op — a slot it only writes, never also
// reads, and never a base some other slot is addressed off? Then handing it a
// different destination is the whole of what redirecting the result means.
//
// Safety is in the rows again: an op without kDestOnly is never coalesced,
// and each kDestOnly row was read off Exec's own switch. `Call`/`CallM` also
// nil their argument run, which is why their case carries one extra
// condition at the use site — every other kDestOnly op writes `.a` and
// nothing more.
inline bool coalesce_dest_is_a(Op op) {
  return op_effect(op).flags & kDestOnly;
}

// Scratch the chunk walk reuses across chunks, so a program of 147 chunks
// does not make 700 allocations to say the same thing.
struct RcScratch {
  RcWords in;                  // per-pc entry state, `words` per instruction
  RcWords out;                 // the instruction being transferred
  std::vector<char> reached;   // per pc, not per slot: bottom is "no state"
  std::vector<char> queued;
  std::vector<size_t> work;
  RcWords live;                // per-pc live-OUT, for the backward walk
  RcWords lout;
};

// One chunk's decisions, in emission order.
inline std::vector<char> rc_plan_for_chunk(const Chunk& c, RcScratch& s,
                                          std::vector<Coalesce>& out_coalesce,
                                          std::vector<std::pair<uint32_t, Op>>&
                                              out_retag) {
  const size_t n = c.code.size();
  const size_t slots = static_cast<size_t>(c.num_slots);
  std::vector<char> dead(n, 0);
  if (n == 0 || slots == 0) return dead;
  const size_t words = rc_words_for(slots);

  s.in.assign(n * words, 0);
  s.out.assign(words, 0);
  s.reached.assign(n, 0);
  s.queued.assign(n, 0);
  s.work.clear();

  auto seed = [&](size_t pc) {
    if (pc >= n) return;
    std::fill_n(s.in.begin() + static_cast<ptrdiff_t>(pc * words), words,
                ~uint64_t{0});
    s.reached[pc] = 1;
    if (!s.queued[pc]) { s.queued[pc] = 1; s.work.push_back(pc); }
  };
  // The entry: a parameter, the receiver and the function's own slot hold
  // whatever the call bound (Exec::bind_params, and the JIT prologue the
  // same); every other slot starts nil in both lanes. A handler is entered
  // from anywhere in its scope's range, so it knows nothing — which is also
  // why the throw path needs nothing from this pass: it releases the
  // cleanup's slot range directly (Exec::unwind), not through instructions
  // this could remove.
  seed(0);
  std::fill_n(s.in.begin(), words, 0);
  for (int32_t sl : {c.self_slot, c.fn_slot})
    if (sl >= 0 && static_cast<size_t>(sl) < slots)
      rc_set(s.in, 0, static_cast<size_t>(sl), true);
  for (int32_t sl = 0; sl < c.arity && static_cast<size_t>(sl) < slots; ++sl)
    rc_set(s.in, 0, static_cast<size_t>(sl), true);
  for (const auto& cu : c.cleanups)
    if (cu.handler != Chunk::kNoHandler) seed(cu.handler);

  auto join_into = [&](size_t pc) {
    if (pc >= n) return;
    bool changed = !s.reached[pc];
    s.reached[pc] = 1;
    for (size_t w = 0; w < words; ++w) {
      uint64_t& cur = s.in[pc * words + w];
      uint64_t next = cur | s.out[w];
      if (next != cur) { cur = next; changed = true; }
    }
    if (changed && !s.queued[pc]) { s.queued[pc] = 1; s.work.push_back(pc); }
  };

  while (!s.work.empty()) {
    size_t pc = s.work.back();
    s.work.pop_back();
    s.queued[pc] = 0;
    const Insn& insn = c.code[pc];
    std::copy_n(s.in.begin() + static_cast<ptrdiff_t>(pc * words), words,
                s.out.begin());
    rc_apply(c, insn, s.out, slots);
    auto sc = rc_successors(insn);
    if (sc.fall) join_into(pc + 1);
    if (sc.target >= 0) {
      // A tag test's taken edge knows the tag: the gate in front of a type
      // check (emit_type_check_gate) jumps past it with what the check
      // would have admitted.
      if (insn.op == Op::JumpIfTag &&
          !_is_refcounted_value_tag(static_cast<int8_t>(insn.c)) &&
          insn.a >= 0 && static_cast<size_t>(insn.a) < slots)
        rc_set(s.out, 0, static_cast<size_t>(insn.a), false);
      join_into(static_cast<size_t>(sc.target));
    }
  }

  // Second walk, backward: which slots are live OUT of each instruction.
  //
  // Release is not merely a refcount call — it is destructive, and the nil it
  // leaves is load-bearing. An outer ladder and the unwind walk release the
  // same slot range without double-releasing because an inner step emptied
  // it, and a for-in cursor slot must not inherit "a stale Long for whatever
  // the slot index becomes next" (ForSlot above). So dropping a Release needs
  // both halves: the value is not refcounted (forward), AND the nil store is
  // dead (here). A MoveRetain's retain writes nothing, so it needs only the
  // first.
  //
  // Conservatism is in rc_reads' default (an unmodeled op reads every slot)
  // and in the exit state: control leaving the chunk, and every throw edge,
  // is treated as reading everything.
  s.live.assign(n * words, 0);
  s.lout.assign(words, 0);
  s.queued.assign(n, 0);
  s.work.clear();
  auto live_join = [&](size_t pc, const RcWords& src) {
    if (pc >= n) return;
    bool changed = false;
    for (size_t w = 0; w < words; ++w) {
      uint64_t& cur = s.live[pc * words + w];
      uint64_t next = cur | src[w];
      if (next != cur) { cur = next; changed = true; }
    }
    if (changed && !s.queued[pc]) { s.queued[pc] = 1; s.work.push_back(pc); }
  };
  // Predecessors, from the same successor relation the forward walk uses.
  std::vector<std::vector<uint32_t>> preds(n);
  for (size_t pc = 0; pc < n; ++pc) {
    auto sc = rc_successors(c.code[pc]);
    if (sc.fall && pc + 1 < n) preds[pc + 1].push_back(static_cast<uint32_t>(pc));
    if (sc.target >= 0 && static_cast<size_t>(sc.target) < n)
      preds[static_cast<size_t>(sc.target)].push_back(static_cast<uint32_t>(pc));
  }
  // Control leaving the chunk reads nothing: the frame's registers are gone,
  // and its teardown is instructions before the Ret, not something after it.
  //
  // The throw path is the part worth being exact about. Exec::unwind releases
  // a cleanup's slot RANGE, and releasing a value that is not refcounted is a
  // no-op — so an ordinary slot owes the throw path nothing, and a blanket
  // "everything is live" here would leave nothing droppable at all. Three
  // slot kinds are read as VALUES rather than released, and those stay live
  // everywhere:
  //   - a for-in cursor run, which the ladder's ForDispose interprets (a
  //     stale value there is read as an iterator: "a stale Long for whatever
  //     the slot index becomes next", ForSlot above);
  //   - a scope's defer mark, whose "never entered" sentinel is what keeps a
  //     restore a no-op — a stale mark would run a defer twice;
  //   - a handler's caught slot.
  std::fill(s.lout.begin(), s.lout.end(), 0);
  bool pinned = false;
  auto pin = [&](int32_t slot) {
    if (slot >= 0 && static_cast<size_t>(slot) < slots) {
      rc_set(s.lout, 0, static_cast<size_t>(slot), true);
      pinned = true;
    }
  };
  auto pin_run = [&](int32_t base) {
    for (int32_t k = 0; k < kForSlots; ++k) pin(base + k);
  };
  for (const auto& cu : c.cleanups) {
    if (cu.dispose_base >= 0) pin_run(cu.dispose_base);
    pin(cu.defer_mark_slot);
    pin(cu.caught_slot);
  }
  for (const auto& fi : c.code)
    switch (fi.op) {
      case Op::ForOpen:
      case Op::ForNext:
      case Op::ForDispose:
      case Op::ForPrep:
      case Op::ForLoop: pin_run(fi.a); break;
      default: break;
    }
  if (pinned)
    for (size_t pc = 0; pc < n; ++pc) live_join(pc, s.lout);
  // Every instruction has to be transferred at least once, whatever its
  // live-OUT starts as: the fixpoint is reached from below (live-out is empty
  // where control leaves the chunk) and an unmodeled op's read_all is what
  // pushes a slot back into liveness. Seeding only the pinned ones left the
  // walk with nothing to do, and every slot then read as dead.
  for (size_t pc = n; pc-- > 0;) {
    if (!s.queued[pc]) { s.queued[pc] = 1; s.work.push_back(pc); }
  }
  while (!s.work.empty()) {
    size_t pc = s.work.back();
    s.work.pop_back();
    s.queued[pc] = 0;
    std::copy_n(s.live.begin() + static_cast<ptrdiff_t>(pc * words), words,
                s.lout.begin());
    const Insn& insn = c.code[pc];
    int32_t w = rc_single_write(insn);
    if (w >= 0 && static_cast<size_t>(w) < slots)
      rc_set(s.lout, 0, static_cast<size_t>(w), false);
    rc_reads(
        c, insn,
        [&](int32_t r) {
          if (r >= 0 && static_cast<size_t>(r) < slots)
            rc_set(s.lout, 0, static_cast<size_t>(r), true);
        },
        [&] { std::fill(s.lout.begin(), s.lout.end(), ~uint64_t{0}); });
    for (uint32_t pr : preds[pc]) live_join(pr, s.lout);
  }

  // The decisions. An unreached instruction is kept: it costs nothing to run
  // and the state there says nothing.
  auto non_rc = [&](size_t pc, int32_t slot) {
    return s.reached[pc] && slot >= 0 && static_cast<size_t>(slot) < slots &&
           !rc_unknown(s.in, pc * words, static_cast<size_t>(slot));
  };
  for (size_t pc = 0; pc < n; ++pc) {
    const Insn& insn = c.code[pc];
    if (insn.op == Op::Release) {
      // Dead unless its nil is read before it is overwritten.
      if (non_rc(pc, insn.a) &&
          !rc_unknown(s.live, pc * words, static_cast<size_t>(insn.a)))
        dead[pc] = 1;
    } else if (insn.op == Op::MoveRetain && non_rc(pc, insn.b)) {
      // The retain does nothing to a value that cannot be refcounted.
      out_retag.push_back({static_cast<uint32_t>(pc), Op::Move});
    }
  }

  // Destination coalescing: `<producer> X ; Take Y, X` is the shape two
  // thirds of every Take is in — an expression computes into the temp the
  // compiler minted for it, and the very next instruction moves that temp
  // where the value actually belongs. The producer can write Y itself.
  //
  // What changes is what X holds afterwards: the Take used to leave it nil,
  // and now the producer never touches it, so it keeps whatever it had
  // before. That is safe on both counts. Nothing READS it — the liveness
  // pass above says so, and that is the condition checked here. And nothing
  // RELEASES a stale value out of it either: the producer overwrote X
  // without releasing it, so whatever was there was already dead by the
  // compiler's own reckoning (a live value there would have leaked in the
  // original code, before any of this).
  //
  // A jump landing on the Take would reach it without the producer having
  // run, and then the move is the whole point of the instruction — so a
  // target is never a candidate.
  {
    std::vector<char> is_target(n, 0);
    mark_jump_targets(c, is_target);
    for (size_t pc = 0; pc + 1 < n; ++pc) {
      const Insn& prod = c.code[pc];
      const Insn& take = c.code[pc + 1];
      if (take.op != Op::Take || !coalesce_dest_is_a(prod.op)) continue;
      if (dead[pc] || dead[pc + 1]) continue;  // already going away
      if (is_target[pc + 1] || !s.reached[pc]) continue;
      const int32_t x = prod.a, y = take.a;
      if (take.b != x || x == y) continue;
      if (x < 0 || static_cast<size_t>(x) >= slots) continue;
      if (y < 0 || static_cast<size_t>(y) >= slots) continue;
      // X must be dead after the Take: nothing may observe that it now
      // keeps its old value instead of the nil the Take left.
      if (rc_unknown(s.live, (pc + 1) * words, static_cast<size_t>(x)))
        continue;
      // A call nils its argument run on the way out, before storing the
      // result; keep the new destination clear of that run rather than
      // reason about the order.
      if ((prod.op == Op::Call || prod.op == Op::CallM) &&
          y >= prod.c && y <= prod.c + prod.d)
        continue;
      out_coalesce.push_back({static_cast<uint32_t>(pc), y});
      dead[pc + 1] = 1;
    }

    // `MoveRetain X, Y ; Release Y` hands Y's value to X: the copy's +1 and
    // the release's -1 cancel (the value is never the last reference in
    // between, so no `drop` can run), which is what `Take X, Y` does in one
    // instruction — Y is left nil either way. It is how a function returns a
    // parameter as is. Nothing may land on the Release, and a MoveRetain the
    // decisions above made a Move is not a candidate.
    for (size_t pc = 0; pc + 1 < n; ++pc) {
      const Insn& mv = c.code[pc];
      const Insn& rel = c.code[pc + 1];
      if (mv.op != Op::MoveRetain || non_rc(pc, mv.b)) continue;
      if (rel.op != Op::Release || rel.a != mv.b || mv.a == mv.b) continue;
      if (dead[pc] || dead[pc + 1] || is_target[pc + 1]) continue;
      out_retag.push_back({static_cast<uint32_t>(pc), Op::Take});
      dead[pc + 1] = 1;
    }
  }
  return dead;
}

}  // namespace rc_detail

namespace owned_detail {

// Which OwnedMark/OwnedExit pairs bracket a region that provably registers
// nothing on the owned stack (rt/owned.inc.h §14.3 — deterministic drop for
// what refcounting alone cannot reclaim). Registration happens the moment a
// `__drop__` method is bound: instance construction, or a property write named
// `__drop__` (fixed.inc.h's _jit_owned_bind_drop call sites). A Call stays OFF
// the whitelist below, and the tempting argument for putting it on — a callee
// drains its own frame-level bracket (establish_frame_owned_mark) before
// returning, so nothing it registers outlives the call — holds only for what
// refcounting reaches. A cycle the callee RETURNS keeps its own refcount
// above zero, so releasing the caller's slot does not drop it and the
// enclosing scope's bracket is the only thing that will; elide that bracket
// and its drops slide to frame exit. tests/test_drop_returned_cycle.cul is
// that shape, and every other drop test binds its resource with a constructor
// in the region, where `MakeInst` blocks the elision on its own. That is
// also why the throw path resolves ONLY the frame's own mark (Exec::unwind:
// "the JIT resolves at its frame cleanup pad and nowhere else on the throw
// path") — a nested scope's bracket is a synchronous-path optimization only,
// invisible to unwind, which is what makes eliding one safe independent of
// exception handling.
//
// The frame's OWN bracket (depth 0, established once per chunk) is
// deliberately never a candidate: the throw path reads `marks[owned_frame_
// depth]` directly (rt/mem.inc.h), so removing its OwnedMark would leave
// that read looking at whatever the mark slot last held.
//
// The check is a plain sequential scan, not a CFG walk: a nested bracket is
// eligible only when everything from its Mark to the first Exit of its depth
// is whitelisted instructions and jumps or tests that go forward, no further
// than that Exit — no nested Mark, no registering op, no loop. Every
// instruction in the run is then one the scan has looked at, and no path out
// of the Mark misses the Exit: control cannot leave the run except through
// it. So an arm that only computes (`acc += i` tests for an in-place result)
// loses its bracket, and a branch around the Exit (a `break` in an arm, whose
// own ladder holds an Exit of this depth first) keeps it. Eliding an outer
// bracket around an inner one that survives on its own is a precision loss,
// not a soundness one. Fixpoint iteration in compile_unit recovers most of
// it anyway: once an inner bracket that WAS eligible is deleted, its
// formerly-nested body reads as flat code on the next round, and an outer
// bracket around it becomes eligible too.
inline bool owned_registers(Op op) {
  switch (op) {
    // Arithmetic, comparisons, control-testing, register shuffling, and
    // reads: none of these binds `drop` on anything.
    case Op::Not:
    case Op::Eq:
    case Op::Ne:
    case Op::Lt:
    case Op::Le:
    case Op::Gt:
    case Op::Ge:
    case Op::HasProp:
    case Op::UfcsTakes:
    case Op::BitAnd:
    case Op::BitOr:
    case Op::BitXor:
    case Op::Shl:
    case Op::Shr:
    case Op::BitNot:
    case Op::ToFloat:
    case Op::PosSnap:
    case Op::CaughtPos:
    case Op::DeferMark:
    case Op::LoadConst:
    case Op::Move:
    case Op::MoveRetain:
    case Op::Take:
    case Op::Release:
    case Op::Neg:
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::Mod:
    case Op::Safepoint:
    case Op::RecEnter:
    case Op::RecLeave:
    case Op::CellGet: return false;
    default: return true;  // includes every jump/call/construction/write op
  }
}

// A branch that at most tests a slot: it binds nothing, and where it goes
// is the caller's question.
inline bool owned_plain_branch(Op op) {
  switch (op) {
    case Op::Jump:
    case Op::JumpIfFalse:
    case Op::JumpIfTrue:
    case Op::JumpIfNotNil:
    case Op::JumpIfNil:
    case Op::JumpIfSame:
    case Op::JumpIfTag: return true;
    default: return false;
  }
}

// The chunk's decisions: for each `OwnedMark d` (d > 0), whether it and the
// `OwnedExit d` its forward-only run ends at are both dead.
inline void owned_plan_for_chunk(const Chunk& c, std::vector<char>& dead) {
  const size_t n = c.code.size();
  for (size_t m = 0; m < n; ++m) {
    if (c.code[m].op != Op::OwnedMark || c.code[m].a == 0) continue;
    const int32_t d = c.code[m].a;
    size_t k = m + 1;
    size_t reach = m;  // the furthest a branch in the run goes
    bool clean = true;
    for (; k < n; ++k) {
      const Insn& in = c.code[k];
      if (in.op == Op::OwnedExit && in.a == d) break;  // matched: stop here
      if (owned_plain_branch(in.op)) {
        auto t = static_cast<size_t>(rc_detail::rc_successors(in).target);
        if (t > k) {
          reach = std::max(reach, t);
          continue;
        }
      }
      // Anything else that can open or close a bracket, loop back, leave, or
      // register ends the run right here — whether or not it is itself the
      // thing that made the region dirty.
      auto sc = rc_detail::rc_successors(in);
      if (in.op == Op::OwnedMark || in.op == Op::OwnedExit || !sc.fall ||
          sc.target >= 0 || owned_registers(in.op)) {
        clean = false;
        break;
      }
    }
    if (clean && k < n && reach <= k) {
      dead[m] = 1;
      dead[k] = 1;
    }
  }
}

}  // namespace owned_detail

// The plan for `p`: one forward dataflow per chunk.
inline RcPlan plan_rc_elision(const VmProgram& p) {
  RcPlan plan;
  plan.dead.reserve(p.chunks.size());
  plan.coalesce.reserve(p.chunks.size());
  plan.retag.reserve(p.chunks.size());
  rc_detail::RcScratch scratch;
  for (const Chunk& c : p.chunks) {
    std::vector<Coalesce> co;
    std::vector<std::pair<uint32_t, Op>> rt;
    auto dead = rc_detail::rc_plan_for_chunk(c, scratch, co, rt);
    owned_detail::owned_plan_for_chunk(c, dead);
    plan.dead.push_back(std::move(dead));
    plan.coalesce.push_back(std::move(co));
    plan.retag.push_back(std::move(rt));
  }
  return plan;
}

// Delete the marked instructions and close the gap, moving every pc-keyed
// table with them. That set is closed and small — the jump operands, and seven
// side tables — because bytecode is internal to one compile: it is never
// serialized, so a pc has no reader outside this program (docs §5.1).
//
//   code            a jump target, where patch_jump puts it
//   positions       first_insn (the run-length position table)
//   cleanups        start / end / handler
//   slot_debug      start / end
//   temp_points     pc (the delta-coded unwind temporaries)
//   call_argpos     the key of each sorted (pc, positions) row
//   call_names      the key of each sorted (pc, name) row
//   call_targets    dense: indexed BY pc
//
// A jump into a deleted instruction lands on the next surviving one, which is
// what `at_or_after` gives it: deleting a no-op cannot change where control
// arrives. The map is monotonic, so the sorted tables stay sorted and the
// cleanup nesting finalize_chunk computed by range containment still holds.
inline void delete_marked(Chunk& c, const std::vector<char>& dead) {
  const size_t n = c.code.size();
  if (n == 0) return;
  // at_or_after[pc] is where pc's instruction lands, or — for a deleted one —
  // where its successor lands. One extra entry so an end-exclusive range at
  // the very end maps too.
  std::vector<uint32_t> at_or_after(n + 1);
  uint32_t live = 0;
  for (size_t pc = 0; pc < n; ++pc) {
    at_or_after[pc] = live;
    if (!dead[pc]) live++;
  }
  at_or_after[n] = live;
  if (live == n) return;  // nothing marked
  auto map_pc = [&](uint32_t pc) {
    return pc <= n ? at_or_after[pc] : pc;
  };

  std::vector<Insn> code;
  code.reserve(live);
  for (size_t pc = 0; pc < n; ++pc) {
    if (dead[pc]) continue;
    Insn in = c.code[pc];
    // The one place a pc rides an operand, spelled as patch_jump spells it.
    if (rc_detail::rc_successors(in).target >= 0) {
      int32_t& t = (in.op == Op::Jump ? in.a : in.b);
      t = static_cast<int32_t>(map_pc(static_cast<uint32_t>(t)));
    }
    code.push_back(in);
  }
  c.code = std::move(code);

  c.pos_ix.clear();  // derived from `positions` and the pcs, both moving here
  c.argpos_ix.clear();
  // A run-length table can end up with two rows on one pc when the
  // instruction between them died; chunk_pos_at takes the last of them, so
  // keeping the last is what preserves the answer. Same for temp_points.
  for (auto& e : c.positions) e.first_insn = map_pc(e.first_insn);
  auto keep_last_per_pc = [](auto& rows, auto key) {
    size_t out = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (out > 0 && key(rows[out - 1]) == key(rows[i])) out--;
      rows[out++] = std::move(rows[i]);
    }
    rows.resize(out);
  };
  keep_last_per_pc(c.positions, [](const PosEntry& e) { return e.first_insn; });

  for (auto& cu : c.cleanups) {
    cu.start = map_pc(cu.start);
    cu.end = map_pc(cu.end);
    if (cu.handler != Chunk::kNoHandler) cu.handler = map_pc(cu.handler);
  }
  for (auto& sd : c.slot_debug) {
    sd.start = map_pc(sd.start);
    sd.end = map_pc(sd.end);
  }
  for (auto& tp : c.temp_points) tp.pc = map_pc(tp.pc);
  keep_last_per_pc(c.temp_points,
                   [](const Chunk::TempPoint& t) { return t.pc; });
  for (auto& ap : c.call_argpos) ap.first = map_pc(ap.first);
  for (auto& cn : c.call_names) cn.first = map_pc(cn.first);

  if (!c.call_targets.empty()) {
    std::vector<int32_t> targets(live, kNoCallTarget);
    for (size_t pc = 0; pc < c.call_targets.size() && pc < n; ++pc)
      if (!dead[pc]) targets[at_or_after[pc]] = c.call_targets[pc];
    c.call_targets = std::move(targets);
  }
}

inline void apply_rc_elision(Chunk& c, const std::vector<char>& dead,
                             const std::vector<Coalesce>& coalesce,
                             const std::vector<std::pair<uint32_t, Op>>&
                                 retag) {
  const size_t n = c.code.size();
  // The rewrites first, in the old numbering: each just redirects a
  // producer's destination or changes a MoveRetain's op, and an instruction
  // one absorbs is in `dead`.
  for (const auto& co : coalesce)
    if (co.at < n) c.code[co.at].a = co.dest;
  for (auto [at, op] : retag)
    if (at < n) c.code[at].op = op;
  delete_marked(c, dead);
}

// Bookkeeping the SHAPE of the code makes redundant, rather than anything its
// dataflow proves: a run of `Release` becomes one `ReleaseMany` over the same
// slots in the same order (docs §5.2.1 for what that is worth).
//
// Being syntactic is why it runs once after the dataflow passes have reached
// their fixpoint: nothing here can uncover work for them, and nothing they
// leave behind changes the answer here. The refcount and owned-stack analyses
// need no arm for `ReleaseMany` — their `default` is clobber-all / read-all,
// which is the safe direction, so fusion can only cost them precision.
inline void shape_elide_chunk(Chunk& c) {
  const size_t n = c.code.size();
  auto adjacent_releases = [&] {
    for (size_t pc = 0; pc + 1 < n; ++pc)
      if (c.code[pc].op == Op::Release && c.code[pc + 1].op == Op::Release)
        return true;
    return false;
  };
  if (!adjacent_releases()) return;  // most chunks: nothing to allocate for

  // A run may not be entered in the middle, so its interior must be nothing's
  // target — neither a jump's nor a cleanup's, whose ranges are how an unwind
  // picks the ladder to run.
  std::vector<char> anchored(n, 0);
  rc_detail::mark_jump_targets(c, anchored);
  auto anchor = [&](uint32_t pc) {
    if (pc < n) anchored[pc] = 1;
  };
  for (const auto& cu : c.cleanups) {
    anchor(cu.start);
    anchor(cu.end);
    if (cu.handler != Chunk::kNoHandler) anchor(cu.handler);
  }

  std::vector<char> dead(n, 0);
  for (size_t pc = 0; pc < n;) {
    if (c.code[pc].op != Op::Release) { ++pc; continue; }
    size_t end = pc + 1;
    while (end < n && c.code[end].op == Op::Release && !anchored[end]) ++end;
    if (end - pc >= 2) {
      const auto first = static_cast<int32_t>(c.release_slots.size());
      for (size_t k = pc; k < end; ++k) c.release_slots.push_back(c.code[k].a);
      c.code[pc] = Insn{Op::ReleaseMany, first,
                        static_cast<int32_t>(end - pc)};
      std::fill(dead.begin() + pc + 1, dead.begin() + end, 1);
    }
    pc = end;
  }

  delete_marked(c, dead);
}

// Run the elision over a whole program.
inline void apply_rc_elision(VmProgram& p, const RcPlan& plan) {
  size_t n = std::min({p.chunks.size(), plan.dead.size(),
                       plan.coalesce.size(), plan.retag.size()});
  for (size_t ci = 0; ci < n; ++ci)
    apply_rc_elision(p.chunks[ci], plan.dead[ci], plan.coalesce[ci],
                     plan.retag[ci]);
}
// What a lane that calls baked preamble entries (stdlib_preamble.h) leaves
// out of the unit, and what it has to hand back so the compile still sees
// everything the spliced source would have shown it.
//
// `value_decls` are the parsed-but-never-compiled stdlib modules
// (parse_baked_value_decls): their `@value` class declarations register
// before the unit compiles, so the unbox splice still fires on a class whose
// source this lane never reads. `traits` says the built-in trait prologue is
// a baked entry too, so the unit must not compile it as well — the entry
// already registers them, and compiling both would register twice and put
// the IR back that baking took out.
struct BakedLane {
  const std::vector<LoadedModule>* value_decls = nullptr;
  bool traits = false;
};

// One Compiler instance per chunk; the program and the analysis are shared.
// Everything outside the slice raises VmError — at compile time for the
// module, at run time for the function literal that holds it.
class Compiler {
 public:
  // `deps` are the entry module's dependencies in the loader's topological
  // order (every module after the ones it imports), which is the order they
  // are compiled in: each runs to completion, in a scope of
  // its own, before the module that imports it.
  static VmProgram compile_module(
      const peg::Ast& ast, const peg::Ast* stdlib = nullptr,
      Debug debug = Debug::Off,
      const std::vector<const peg::Ast*>& deps = {}) {
    return compile_unit(ast, {.stdlib = stdlib, .debug = debug, .deps = &deps});
  }

  // A loader's module list — dependencies first, the entry module last, with
  // the synthesized stdlib preamble spliced in front when the engine asked
  // for it — as one program. The preamble is a prologue to the entry module
  // rather than a module of its own (compile_module_impl runs it as one), so
  // it comes off the front here; everything between it and the entry is a
  // real dependency, already topologically ordered.
  // `baked` is what a lane that calls baked preamble entries hands over; a
  // source-spliced lane passes none.
  static VmProgram compile_modules(
      const std::vector<LoadedModule>& modules, Debug debug = Debug::Off,
      BakedLane baked = {}) {
    return compile_module_list(modules, /*repl=*/false, debug, baked);
  }

  // One REPL input. The line's top-level bindings land in the session's
  // cells rather than this program's slots, so the next line still sees them
  // (and a closure this line builds sees what a later one puts there), and
  // the last statement's value goes to the session's result cell for the
  // prompt to echo. The prologues are the session's, not the line's — see
  // compile_repl_prologue.
  static VmProgram compile_repl_line(const peg::Ast& ast) {
    return compile_unit(ast, {.builtin_traits = false, .repl = true});
  }

  // A loader's whole module list as one SESSION unit — the embedding lane
  // (vm_embed.h). The entry module's top-level bindings land in the current
  // session's cells so the host can read a global or call a function after
  // the run returns; the dependencies compile exactly as compile_modules'
  // do (each in a scope of its own, so a dep never sees the entry's
  // later-declared names — running the modules one by one through
  // compile_repl_line instead would late-bind a dep's closures to session
  // cells the entry fills afterwards, breaking that isolation). The built-in
  // traits are the session's one-time prologue (Session::run_builtin_traits),
  // not this unit's.
  static VmProgram compile_session_modules(
      const std::vector<LoadedModule>& modules, Debug debug = Debug::Off) {
    return compile_module_list(modules, /*repl=*/true, debug);
  }

  // What a REPL session runs before its first input, and again whenever a
  // later line first names a stdlib namespace: the built-in traits, then the
  // lazy-namespace registrations. An ordinary module — a registration binds
  // no name, so none of it has to outlive the program. The session feeds the
  // built-in traits in as source, so nothing is spliced here.
  // Also how culebra_preamble_cc compiles one stdlib module for baking: the
  // unit is the same shape, registrations with no traits prologue. Handing
  // that module to compile_modules instead would peel it off as the preamble
  // and compile it again as the entry, doubling every baked object.
  static VmProgram compile_stdlib_prologue(const peg::Ast& ast) {
    return compile_unit(ast, {.builtin_traits = false});
  }

 private:
  // The one home of the loader-list splitting rule: an optional spliced
  // stdlib preamble up front, dependencies in topological order, the entry
  // module last. Both public module entries above are two-liners over this.
  // A session unit compiles without the built-in traits prologue — they are
  // the session's one-time registration (Session::run_builtin_traits) — and
  // so does a baked lane, whose traits entry runs them instead.
  static VmProgram compile_module_list(
      const std::vector<LoadedModule>& modules, bool repl, Debug debug,
      BakedLane baked = {}) {
    if (modules.empty()) return {};
    const peg::Ast* stdlib = nullptr;
    size_t first_dep = 0;
    if (modules.front().abs_path == kStdlibPreamblePath) {
      stdlib = modules.front().ast.get();
      first_dep = 1;
    }
    std::vector<const peg::Ast*> deps;
    for (size_t i = first_dep; i + 1 < modules.size(); i++)
      deps.push_back(modules[i].ast.get());
    return compile_unit(*modules.back().ast,
                        {.stdlib = stdlib,
                         .builtin_traits = !repl && !baked.traits,
                         .repl = repl, .debug = debug, .deps = &deps,
                         .value_decls = baked.value_decls});
  }

  struct UnitOpts {
    // The `<stdlib>` module the loader splices ahead of the entry one.
    const peg::Ast* stdlib = nullptr;
    bool builtin_traits = true;
    // Top-level bindings live in the REPL session's cells (see ReplSession).
    bool repl = false;
    Debug debug = Debug::Off;
    // The entry module's dependencies, deps-first. Null (the REPL's and the
    // prologue's case) reads as none.
    const std::vector<const peg::Ast*>* deps = nullptr;
    // A baked lane's parsed-but-never-compiled stdlib modules — see
    // compile_modules. Null reads as none.
    const std::vector<LoadedModule>* value_decls = nullptr;
  };

  // Compile, then delete the refcount instructions the program never needed
  // (plan_rc_elision, apply_rc_elision). A pass over the finished chunk
  // rather than a second emission: emitting again would have to assume that
  // emission never influences emission, which is not true here — a scope
  // segment holding only dropped instructions closes differently
  // (split_cleanup_segments) and ensure_session_slot peepholes on the last
  // instruction emitted — so the second program would not be the first minus
  // the plan, and the mapping between them would be silently wrong.
  //
  // Run to a fixpoint: deleting a Release removes a write of nil, which is
  // itself what made some other slot's state Unknown, so a round can uncover
  // the next one. Each round is a sweep over the finished chunks rather than
  // another compile — which is the whole reason this is a deletion pass and
  // not a second emission — and it terminates because every round deletes an
  // instruction or turns a MoveRetain into a Move, and nothing makes a new
  // MoveRetain.
  //
  // The postcondition is total rather than a comparison of two compiles: the
  // analysis over what SHIPPED must find nothing left to drop. That says the
  // answer is right about the program that runs, which is the claim worth
  // holding; it rides the assert lane (`just test-assert`, CI's linux-assert),
  // so a release build pays nothing for it.
  static VmProgram compile_unit(const peg::Ast& ast, UnitOpts opts) {
    try {
      VmProgram prog = compile_module_impl(ast, opts);
      for (;;) {
        RcPlan plan = plan_rc_elision(prog);
        if (!plan.any()) break;
        apply_rc_elision(prog, plan);
      }
      for (Chunk& c : prog.chunks) shape_elide_chunk(c);
      // Last, because every pass above moves pcs.
      for (Chunk& c : prog.chunks) build_pos_index(c);
      // And what a pass left owning a register is what a suspended frame
      // owns: a generator chunk's stack map is read off the final tables.
      for (Chunk& c : prog.chunks)
        if (c.is_generator) c.gen_owned = chunk_gen_owned_table(c);
      // The postcondition, over what SHIPS rather than over what the fixpoint
      // last looked at. It is also the only thing that hands the four
      // analysis switches an `Op::ReleaseMany` — the shape pass runs after
      // them, so without this their `default` arms are never exercised.
      assert(!plan_rc_elision(prog).any());
      // pos_ix restates the covering-row rule as a sweep; a pass added after
      // the build, or a drift between the two formulations, shows up here.
      assert(pos_index_agrees(prog));
      assert(prop_sites_agree(prog));
      return prog;
    } catch (const Unsupported& u) {
      throw CulebraError("VmError", "--vm: unsupported: " + u.what,
                         static_cast<int64_t>(u.line),
                         static_cast<int64_t>(u.col));
    }
  }

  static VmProgram compile_module_impl(const peg::Ast& ast, UnitOpts opts) {
    const peg::Ast* stdlib = opts.stdlib;
    VmProgram prog;
    FnAnalysis analysis(&is_builtin_var);
    // The core built-in traits (Stringer, Iterator's `dispose`, ...) run as
    // a prologue of the one program this lane compiles, ahead of the stdlib
    // splice. A trait declaration binds no name, so nothing of it lands in
    // the user's scope — only in the registry a property read consults.
    const auto* preamble = opts.builtin_traits
                               ? culebra::parse_builtin_traits_preamble().get()
                               : nullptr;
    if (preamble) (void)analysis.analyze_program(*preamble);
    // The stdlib preamble, which the loader splices as its own module ahead
    // of the entry one: it declares each lazy module's builder and registers
    // it, so a lane that skips it cannot resolve `Time` or `assert_eq` at
    // all. It runs as a second prologue rather than a second module — the
    // same shape the built-in traits take, and the JIT bundles it into the
    // one IR for the same reason.
    if (stdlib) (void)analysis.analyze_program(*stdlib);
    // A baked lane's `@value`-bearing stdlib modules: analyzed exactly as
    // the spliced module above would be, then walked for the declarations
    // the unbox splice needs — never compiled, the baked entry already
    // carries the module's code and registrations.
    if (opts.value_decls)
      for (const auto& d : *opts.value_decls) {
        (void)analysis.analyze_program(*d.ast);
        register_stdlib_value_decls(*d.ast, analysis);
      }
    // Each dependency's top-level analysis is its own — free variables and
    // which locals need cells are per module, as the JIT's per-module
    // main_info_ is. A deque so the pointers handed to `main` stay put.
    std::deque<FuncInfo> dep_infos;
    if (opts.deps) {
      for (const auto* d : *opts.deps)
        dep_infos.push_back(analysis.analyze_program(*d));
    }
    // lint::check_resolution (parity) + the per-fn FuncInfo compile_fn_chunk
    // reads; the returned top-level info carries chunk 0's captured_locals.
    auto session = opts.repl ? repl_session().declared_names()
                             : std::vector<std::string>{};
    FuncInfo top_info = analysis.analyze_program(ast, opts.repl, session);
    settle_class_names(analysis);
    prog.chunks.emplace_back();  // reserve index 0 for the top level
    // The scope agreement check (scope_check.h).
    std::optional<scope_check::Report> check;
    if (scope_check::checks(ast)) check.emplace(ast, session);
    Compiler main(prog, analysis, /*in_function=*/false, &top_info);
    main.library_ = culebra::is_library_path(ast.path);  // a baked module
    main.module_root_ = &ast;
    main.repl_ = opts.repl;
    main.check_ = check ? &*check : nullptr;
    // A statement carries a debug instruction only when it comes from the
    // entry module: the prologues below are the stdlib's, and a debugger
    // stops in user source (the interp's hook is keyed the same way, by the
    // `<builtin>` path its lazy modules evaluate under).
    main.debug_ = opts.debug;
    prog.source_path = ast.path;
    // The top-level frame mark (JIT main's fn.mark): first insn, so a
    // throw at any pc finds it populated. The Halt epilogue runs to it —
    // before the top scope's releases, hence the inlined block below. A
    // dependency's top-level defers stand on it too: they run in this frame
    // and fire at program exit, whether or not the entry declares one.
    main.establish_frame_defer_mark(
        ast, top_info.has_any_defer ||
                 std::ranges::any_of(dep_infos, &FuncInfo::has_any_defer));
    {
      using namespace peg::udl;
      main.push_scope(ast, /*owned_mark=*/false);
      auto run_prologue = [&](const peg::Ast* p) {
        if (!p) return;
        bool entry_library = std::exchange(
            main.library_, culebra::is_library_path(p->path));
        const peg::Ast* entry_root = std::exchange(main.module_root_, p);
        main.predeclare_forward_refs(*p);
        if (p->tag == "STATEMENTS"_) {
          for (const auto& n : p->nodes) main.compile_statement(*n);
        } else {
          main.compile_statement(*p);
        }
        main.library_ = entry_library;
        main.module_root_ = entry_root;
      };
      main.predeclare_forward_refs(ast);
      run_prologue(preamble);
      run_prologue(stdlib);
      // Each dependency runs to completion in a scope of its own, then hands
      // the runtime module table the Object its `export` statements name.
      // The scope closes before the next module opens, which is what keeps a
      // dependency's top-level names out of every other module (the interp's
      // per-module env).
      for (size_t i = 0; opts.deps && i < opts.deps->size(); i++) {
        const peg::Ast& dep = *(*opts.deps)[i];
        const FuncInfo* saved = main.info_;
        // A dependency is module-scoped even in a session unit
        // (compile_session_modules): under repl_ its unresolved names would
        // fall back to session cells — which the ENTRY fills — so a dep
        // could read a name the entry declares after the import (measured:
        // module_scope_smoke's read-side contract broke exactly this way).
        const bool saved_repl = main.repl_;
        main.repl_ = false;
        main.info_ = &dep_infos[i];
        main.push_scope(dep, /*owned_mark=*/false);
        run_prologue(&dep);
        main.emit_module_export(dep);
        main.pop_scope();
        main.info_ = saved;
        main.repl_ = saved_repl;
      }
      if (opts.repl) {
        // The interp REPL echoes what `interpret()` returns — the value of
        // the last statement — so the line's body compiles the way a
        // function's does, and the result goes where the prompt can read it
        // after the program ends. Storing it into a session cell rather than
        // handing it back keeps the temp's own lifetime honest: the driver
        // releases the cell right after echoing, which is where the interp's
        // `val` dies too (probed — a `drop` fires before the next prompt).
        int32_t rv = main.alloc_slot(ast, "(repl.result)");
        main.compile_body_into(ast, rv);
        int32_t cell = main.session_slot(ast, kReplResultName);
        main.store_cell(ast, cell, {rv, true});
      } else if (ast.tag == "STATEMENTS"_) {
        for (size_t i = 0; i < ast.nodes.size(); i++) {
          main.precheck_value_bindings_at(ast.nodes, i);
          main.compile_statement(*ast.nodes[i]);
        }
      } else {
        main.compile_statement(ast);
      }
      main.check_entry_exports(ast);
      if (main.frame_defer_mark_ >= 0)
        main.emit(Op::DeferRunTo, main.frame_defer_mark_);
      // Program exit releases the top level's bindings without running their
      // `drop` — docs §17, and the JIT's suppressed __culebra_main epilogue.
      // The throw path is program exit too, so the frame step of the unwind
      // walk suppresses the same way (Chunk::suppress_frame_drop).
      main.emit(Op::DropSuppress, 1);
      main.pop_scope();
      main.emit(Op::DropSuppress, 0);
    }
    main.emit(Op::Halt);
    main.chunk_.suppress_frame_drop = true;
    main.finalize_chunk();
    prog.chunks[0] = std::move(main.chunk_);
    // The revocation bookkeeping dies with the compile: the chunks now carry
    // every answer either consumer reads.
    prog.resolved_by_cell.clear();
    prog.const_sites_by_cell.clear();
    return prog;
  }

  Compiler(VmProgram& prog, FnAnalysis& analysis, bool in_function,
           const FuncInfo* info, int32_t chunk_idx = 0)
      : prog_(prog),
        analysis_(analysis),
        in_function_(in_function),
        info_(info),
        chunk_idx_(chunk_idx) {}

  struct Binding {
    std::string name;
    int32_t slot;
    bool is_mut;
    // The slot holds a cell pointer, not the value: reads go through
    // CellGet, writes through CellSet. True for a captured local's owned
    // cell and for a capture bound from the closure (borrowed).
    bool is_cell = false;
    // Pre-declared `fn name` dispatcher cell (or a capture of one): the
    // cell holds the unbound sentinel until the decl statement runs, so
    // reads emit UnboundErr (the JIT's lazy forward-ref read guard).
    bool lazy = false;
    // What a lazy pre-declaration shadows, when a binding of the same
    // name was already visible where it landed. A declaration only takes
    // effect from the statement that runs it, so until then reads and
    // writes go here instead.
    // `shadowed_builtin` says the same for a stdlib global.
    std::shared_ptr<Binding> shadowed;
    bool shadowed_builtin = false;
    // Pre-declared for a declaration inside an expression that may be
    // skipped (collect_conditional_decls), so it may not run at all. The
    // declaration fills the cell without settling the binding: it stays
    // lazy, and a read still asks the sentinel whether the declaration ran.
    bool conditional = false;
    // A conditional binding's `mut` is the runtime fact its declaration
    // wrote, not something the compiler can name: several skippable
    // declarations of the name carry their own mutability and a later write
    // must ask which ran. Holds a Bool, false until a declaration lands. -1
    // for every other binding, whose `is_mut` above is already the whole
    // answer.
    int32_t mut_slot = -1;
    // Pre-declared for a bare `x = v` site, which IS the declaration: that
    // write fills the cell instead of being checked against it. Cleared
    // once it lands.
    bool awaits_implicit = false;
    // A REPL session binding: the slot holds the session's cell for the
    // name (borrowed), and its mutability is the session's to answer, so
    // every write asks at run time rather than trusting `is_mut` — see
    // Op::ReplBind.
    bool session = false;
    // Where the name became visible, for Chunk::SlotDebug. Set by
    // push_binding, the one door into a scope.
    uint32_t debug_start = 0;
    // What this name's declared class promises about its fields, when the
    // annotation names a class that declares typed ones. Only a binding the
    // language already checks carries it — a parameter, whose type is
    // verified on entry (§14), so a read of one of those fields inside this
    // frame knows its type without asking. Null everywhere else.
    const culebra::ClassFieldTypes* decl_fields = nullptr;
    // The same, for the fields whose annotation names another class: what
    // `let car = self.car` hands `car`, so `car.speed` knows its type.
    const culebra::ClassFieldClasses* decl_field_classes = nullptr;
    // What reading this name tells the compiler, and the cell that answer
    // is anchored to. One record because the parts are granted together
    // (settle_callee), carried together through a capture list, and struck
    // together (revoke_known) — a fact that arrived on its own would be a
    // fourth thing to remember to clear.
    struct Known {
      // The function chunk every read of this name yields a closure over,
      // or -1 where the value is a run-time question. Granted only to a
      // binding written exactly once, by the `fn` literal its declaration
      // compiled (grant_known_chunk); a capture inherits it, since the cell
      // it borrows is the very one that binding owns.
      int32_t chunk = -1;
      // How that chunk is reached: a `fn name` binds a dispatcher, so its
      // code is one indirection further — the chunk of the single
      // overload the table holds (grant_mono_chunk). At most one grant ever
      // lands on a binding, so the pair is the answer and its shape, not
      // two answers.
      bool via_mono = false;
      // Which cell that value lives in, program-wide (-1 for a plain slot).
      // A re-declaration of the same name in the same scope writes THAT
      // cell rather than minting a second one, so the closures built
      // between the two declarations would call the first function's code —
      // the id is how the second one finds the sites it invalidates
      // (revoke_known).
      int64_t cell = -1;
      // The constructor chunk `Name.new(...)` reaches, for a name a class
      // declaration wrote (grant_known_ctor). A different question from
      // `chunk`: it is about calling `.new` ON the value rather than calling
      // the value. Same "written exactly once" rule, and the same
      // revocation — a class name is bound through a cell, so a
      // re-declaration strikes its sites through `cell` too. Granted only
      // where the answer cannot move at run time: one `new` (an overload set
      // is a dispatcher, not a chunk) and no decorator, which is free to
      // hand back something that is not the class.
      int32_t ctor = -1;
      // The class declaration behind that constructor, when the class is
      // `@value` with a layout flat enough to unbox into one slot per field
      // (FnAnalysis::value_layouts). Its members' bodies are what an inlined
      // construction or method call compiles; nullptr means "compile the
      // ordinary boxed way". Rides `Known` so a capture inherits it and a
      // re-declaration strikes it, exactly as the two answers above do.
      const peg::Ast* value_class = nullptr;
      // The scalar every read of this name yields, for a name whose
      // declaration wrote a literal (grant_known_const): the read IS the
      // constant, so nothing chases the cell and the tag is in the code
      // for the lowering to fold on. Same "written exactly once" rule and
      // the same revocation through `cell` — a re-declaration writes the
      // cell those reads resolved through, and they go back to reading it.
      std::optional<JitValue> constant;
    };
    Known known;
    // A `let mut` local proven, by a whole-scope walk run before any of its
    // scope compiles (precheck_value_bindings_at), to be an unboxed `@value`
    // instance for its ENTIRE lexical extent: `slot` is the run's base, one
    // slot per declared field, exactly like ExprResult::unboxed. Set once at
    // the declaration and never revoked — unlike `known` above, nothing
    // about a binding's OWN unboxed-ness changes on a later write, since
    // every write that could reach here was itself proven eligible for the
    // same class before the binding was ever marked (spec §15.3/§15.4,
    // `project_value_type_spec` memory). nullptr is the overwhelming common
    // case: an ordinary Value binding, read and written the normal way.
    const std::vector<std::string>* unboxed_layout = nullptr;
    const peg::Ast* unboxed_class = nullptr;
    // Under the scope agreement check only (scope_check.h): the resolve.h
    // symbol this binding holds, and whether its declaration has compiled —
    // until then a pre-declaration still means what it shadows.
    size_t symbol = scope_check::kUnrecorded;
    bool declaration_compiled = false;
  };
  struct Scope {
    // A deque, not a vector: a `Binding*` from lookup / predeclared_here is
    // held across the RHS compile that follows it, and compiling a closure
    // there can register a REPL session binding in this same scope — a
    // vector's reallocation would leave the caller writing through a dangling
    // pointer.
    std::deque<Binding> bindings;
    int32_t slot_watermark;  // next_slot_ at scope entry; pop rolls back
    int32_t named_top = 0;   // named_top_ at scope entry; pop rolls back
    // Where the scope's current cleanup segment begins, the mark its own
    // defers stand on (-1 when it declares none), and the segments it has
    // left behind: together they are the Chunk::Cleanup entries the throw
    // path walks.
    uint32_t start_pc = 0;
    int32_t defer_mark = -1;
    std::vector<size_t> segments;
    // A generic for-in's cursor base when this is that loop's own scope
    // (Chunk::Cleanup::dispose_base); -1 for every other scope.
    int32_t dispose_base = -1;
    // The frame scope of a library chunk: its Cleanup::site_slot.
    int32_t site_slot = -1;
    // `fn name`s already declared directly in this scope. A later
    // same-scope overload appends to the dispatcher the binding already
    // holds; the first one mints a fresh dispatcher + table, so neither an
    // unrelated scope's overloads nor the previous activation's bleed in
    // (the JIT's Scope::multifn_decls).
    std::set<std::string> multifn_decls;
    // Of those, the names this statement list declares exactly ONCE — the
    // only shape whose dispatcher table can never grow a second entry, since
    // `into` (the append) is emitted only by a same-scope second declaration.
    // Filled by predeclare_forward_refs, which walks the whole list before
    // any of it compiles; what grant_mono_chunk stands on.
    std::set<std::string> sole_multifn;
    // This scope's entry in the frame's owned-mark array — its own static
    // depth, or -1 where the scope resolves nothing (chunk 0's frame scope,
    // since program exit does not drop).
    int32_t owned_mark = -1;
  };
  struct LoopCtx {
    int32_t slot_watermark;  // slots >= this are inner to the loop scope
    std::vector<size_t> break_jumps;
    std::vector<size_t> continue_jumps;
    // A `nobreak { … }` clause runs only when the loop was not broken out
    // of, so a break has to say so: this slot (-1 without the clause) holds
    // the flag the tail tests, in the scope enclosing the loop's own.
    int32_t broke_slot = -1;
    // The loop body's scope (pushed right after this context): its owned
    // mark is the lowest of the scopes a break or continue abandons, so
    // resolving from it covers them all.
    size_t body_scope_index = 0;
    // The loop's label (`outer: for …`), empty when unlabelled — a view of
    // the AST token, which outlives the compile. A labelled `break` /
    // `continue` names one of these instead of taking the innermost loop;
    // the search is over this compiler's stack alone, so a label never
    // reaches into an enclosing function's loops (each chunk compiles with
    // its own Compiler).
    std::string_view label;
  };
  struct ExprResult {
    int32_t slot;
    bool owned;  // true: statement temp holding a +1; false: named slot
    // The function chunk this expression IS, when it is a `fn` literal
    // (-1 otherwise). What a declaration passes on to its binding, and what
    // an immediately-invoked literal calls — see grant_known_chunk.
    int32_t chunk = -1;
    // An UNBOXED `@value` instance: its declared fields live one per slot
    // starting at `slot`, in declaration order, and no object was built.
    // Non-null only inside one postfix chain that stays inlined end to end
    // (try_inline_value_chain) — nothing outside that chain is ever handed
    // one, which is why nothing here needs to re-materialise an instance.
    // `slot` is the run's base; `owned` is false, since the run's slots are
    // the enclosing scope's to release like any other local.
    const std::vector<std::string>* unboxed = nullptr;
    // The class declaration behind `unboxed`, when set — needed to look up
    // an operator or method on the class without re-deriving it from the
    // layout (multiple classes could share a field-name list). Kept as a
    // separate field rather than folded into `unboxed` so a plain scalar
    // result (unboxed == nullptr) never has to carry a dangling class ptr.
    const peg::Ast* unboxed_class = nullptr;
  };

  // One entry per constructor or method body whose names are being answered:
  // one being spliced in (emit_inline_body), or one asked about ahead of that
  // (inline_body_end, dunder_takes_run_param). A body means
  // by a name what it meant where it was written, not where it lands, so
  // while an entry is on top a lookup sees the splice's own scopes
  // (`scope_floor` and up: the parameters and the body's locals), then the
  // class under the name the body calls it by, and nothing the landing site
  // declares (lookup_name_mut). A name left unbound is a stdlib global or
  // namespace, which inline_body_ok required it to be. `self` is the run at
  // `base` (compile_expr). The stack's lifetime IS the splice's, which a
  // binding would need the scope and capture plumbing to match.
  struct MemberFrame {
    const peg::Ast* class_ast;                // the class declaration itself
    std::string_view own_name;                // the member's FuncInfo::own_name
    size_t scope_floor;                       // scopes_ below are the landing site's
    int32_t base;                             // first field slot; -1 when only asked about
    const std::vector<std::string>* layout;   // field names, declaration order
  };
  std::vector<MemberFrame> member_frames_;
  // Code compiled into this chunk that was written in another declaration's
  // scope (a static field's value, a spliced member's body) names that
  // scope's Generic parameters (type_params_) for as long as it compiles.
  struct TypeParamsIn {
    Compiler& c;
    const std::vector<std::string_view>* saved;
    TypeParamsIn(Compiler& comp, const std::vector<std::string_view>* tps)
        : c(comp), saved(comp.type_params_) {
      c.type_params_ = tps;
    }
    ~TypeParamsIn() { c.type_params_ = saved; }
    TypeParamsIn(const TypeParamsIn&) = delete;
    TypeParamsIn& operator=(const TypeParamsIn&) = delete;
  };
  struct InMember {
    Compiler& c;
    TypeParamsIn type_params;  // the member's, not the landing chunk's
    InMember(Compiler& comp, const peg::Ast& member, const peg::Ast& cls,
             int32_t base = -1,
             const std::vector<std::string>* layout = nullptr)
        : c(comp), type_params(comp, comp.analysis_.type_params_in(member)) {
      c.member_frames_.push_back(
          {&cls, c.member_own_name(member), c.scopes_.size(), base, layout});
    }
    ~InMember() { c.member_frames_.pop_back(); }
    InMember(const InMember&) = delete;
    InMember& operator=(const InMember&) = delete;
  };
  // The name a member's body calls its own class by (FuncInfo::own_name):
  // empty where the body has none, as when a parameter is spelled like it.
  std::string_view member_own_name(const peg::Ast& member) const {
    auto it = analysis_.func_info.find(&member);
    return it == analysis_.func_info.end() ? std::string_view{}
                                           : std::string_view(it->second.own_name);
  }
  // `inline_body_ok` membership currently being decided, so a self- or
  // mutually-recursive operator (`__add__(o) { self + o }`, checking its own
  // eligibility through the fold-operand rule below) declines instead of
  // recursing the COMPILER without bound — the program itself may still
  // recurse without bound at run time, which is the user's bug, not this
  // analysis's to loop forever diagnosing.
  std::set<const peg::Ast*> checking_inline_body_;

  // Occurrences `value_ref_ok`'s boundary check (`value_boundary_ok`) has
  // already proven safe to rebox rather than decline — an ordinary call's
  // argument, a container-literal element, a container store. Consulted by
  // exactly one chokepoint, compile_expr's IDENTIFIER case, the same place
  // `Binding::unboxed_class` already escapes a run to. A stale mark left by
  // a losing candidate of the binding-graph fixed point (spec §15.7) is
  // inert: it is only ever consulted where `unboxed_class` is ALSO set,
  // which only holds for a binding that won its round.
  std::set<const peg::Ast*> materialize_at_;

  // The field's index in the innermost inlined instance's layout, or -1.
  int32_t inline_field_index(const ExprResult& r, std::string_view name) const {
    if (!r.unboxed) return -1;
    for (size_t i = 0; i < r.unboxed->size(); i++)
      if ((*r.unboxed)[i] == name) return static_cast<int32_t>(i);
    return -1;
  }

  VmProgram& prog_;
  FnAnalysis& analysis_;
  bool in_function_;
  // Compiling one REPL input: a name this program does not bind is the
  // session's rather than a rejection, and the top level's own declarations
  // bind there too. Inherited by every nested chunk's Compiler — a free
  // variable resolves to a session cell from any depth, the way the interp's
  // environment chain reaches the REPL's one global env from any closure.
  bool repl_ = false;
  // How much debug instrumentation this unit carries, inherited by every
  // nested chunk's Compiler (a breakpoint has to reach a function body).
  Debug debug_ = Debug::Off;
  // The scope agreement check's report for this unit (null when it is off),
  // inherited by every nested chunk's Compiler; and, per chunk, the cell a
  // closure captured each checked symbol from, which every later binding of
  // the symbol must share.
  scope_check::Report* check_ = nullptr;
  std::map<size_t, int32_t> captured_cell_;
  // Nonzero inside a walk that asks about code not compiled yet (a
  // whole-scope `@value` precheck, an inline candidate's body): its lookups
  // answer for a later point, so the check leaves them to the compile.
  int lookahead_ = 0;
  struct Lookahead {
    Compiler& c;
    explicit Lookahead(Compiler& comp) : c(comp) { c.lookahead_++; }
    ~Lookahead() { c.lookahead_--; }
    Lookahead(const Lookahead&) = delete;
    Lookahead& operator=(const Lookahead&) = delete;
  };
  // What the enclosing class declares about its fields, for a member's own
  // `self.x` reads (MemberOpts::owner_fields).
  const culebra::ClassFieldTypes* self_fields_ = nullptr;
  const culebra::ClassFieldClasses* self_field_classes_ = nullptr;
  // The Generic parameters this chunk's annotations may name
  // (FnAnalysis::type_params), or null for none.
  const std::vector<std::string_view>* type_params_ = nullptr;
  // The fields this chunk lays out are a `@packable` class's
  // (MemberOpts::fields_packable).
  bool fields_packable_ = false;
  // A `@value` class's own type parameters, which its fields read
  // (MemberOpts::fields_value_params), or null.
  const std::vector<std::string_view>* value_field_params_ = nullptr;
  // An annotation as its check reads it: each Generic parameter in scope
  // lowered (an unbounded `T` checks as Any, a bounded one as its bound).
  static std::string lower_annotation(
      std::string_view type, const std::vector<std::string_view>* type_params) {
    return type_params ? culebra::lower_type_params(type, *type_params)
                       : std::string(type);
  }
  std::string lower_annotation(std::string_view type) const {
    return lower_annotation(type, type_params_);
  }
  const FuncInfo* info_;  // this chunk's analysis (captured_locals gate)
  Chunk chunk_;
  // Where `chunk_` will land in prog_.chunks — reserved before the body
  // compiles, so a resolved call site can name the chunk it sits in while
  // that chunk is still being built.
  int32_t chunk_idx_ = 0;
  // A deque for the same reason Scope::bindings is one, one level up: a
  // vector reallocating on push_scope relocates every Scope (their deques'
  // move constructors are not noexcept, so it copies them), and a `Binding*`
  // held across the RHS that opened the scope would be left dangling.
  std::deque<Scope> scopes_;
  std::vector<LoopCtx> loops_;
  // Cursor bases of the generic for-ins whose scope is still open, so every
  // release ladder emitted inside them closes their iterators in place.
  std::vector<int32_t> for_bases_;
  int32_t next_slot_ = 0;
  int32_t named_top_ = 0;  // one past the highest live named slot; the temp
                           // sweep rolls next_slot_ back to at most this, so
                           // a let declared mid-statement keeps its slot
  int32_t high_water_ = 0;
  std::map<std::string, int32_t> str_const_ix_;  // kconst_str interning
  // The statement temps still to be released, ascending: a slot is handed
  // out only above every entry (pop_scope, alloc_raw's assert).
  std::vector<int32_t> stmt_temps_;
  // Per-slot named flag for the CURRENT generation of each slot (alloc_raw
  // rewrites it on reuse). Scope-exit releases consult this instead of a
  // "named slots sit below all temps" watermark — a frame's return-value
  // temp is allocated before the body's named slots, so that ordering
  // assumption does not hold once functions exist.
  std::vector<bool> slot_named_;
  // Order the release ladder walks, newest declaration first — the JIT's
  // per-binding release registration. Slot order says the same thing
  // everywhere except a forward-ref pre-declaration, whose cell is minted
  // at the head of the statement list but whose binding is the statement
  // that fills it, so its rank is re-stamped there.
  std::vector<uint32_t> slot_rank_;
  uint32_t next_rank_ = 0;
  // Parallel: the slot owns a cell (a captured local's CellNew target), so
  // scope exit emits CellRelease instead of Release. Borrowed capture slots
  // stay false — the closure owns their cell ref.
  std::vector<bool> slot_cell_;
  // Owned cell slots never go back to the allocator, and alloc_cell_slot
  // hands out only an index no earlier generation used, so a slot is
  // cell-or-plain for the chunk's whole lifetime — what lets every release
  // ladder pick Release vs CellRelease statically.
  int32_t pin_floor_ = 0;
  // Frame-level defer mark slot (mirrors the JIT's fn.mark, gated on
  // has_any_defer): `return` and the Halt epilogue run to it, as does the
  // executor / frame pad when a throw escapes every region.
  int32_t frame_defer_mark_ = -1;
  int32_t gen_points_ = 0;  // GenStart / Yield emitted so far (their `c`)
  // Declared return type of this frame (its type_sites row) and the slot
  // holding the position its violation reports; -1 when it declares none.
  int32_t ret_type_ = -1;
  int32_t ret_ctx_ = -1;
  int32_t ret_pos_slot_ = -1;
  // A mark taken for the scope that is about to be pushed (DeferScope and
  // compile_try establish theirs before the push, since the slot has to
  // outlive the scope's own releases). push_scope consumes it.
  int32_t pending_scope_mark_ = -1;
  // Cells created so far, and the cleanup segments of the frame scope (which
  // answers for the whole chunk, prologue included).
  uint32_t n_cells_ = 0;
  std::vector<size_t> frame_segments_;

  // A slot that owns a cell is pinned from here on, so it stays a cell for the
  // rest of the chunk — but the generations BEFORE this point may have used
  // the index for a temporary, and their ladders must still pick the plain
  // Release. Ranking the cell and closing every open scope's current cleanup
  // segment is what dates the two apart (Chunk::slot_cell_rank).
  int32_t alloc_cell_slot(const peg::Ast& at, std::string name) {
    split_cleanup_segments();
    int32_t s = alloc_slot(at, std::move(name));
    slot_cell_[s] = true;
    if (s >= static_cast<int32_t>(chunk_.slot_cell_rank.size()))
      chunk_.slot_cell_rank.resize(s + 1, Chunk::kNotACell);
    chunk_.slot_cell_rank[s] = n_cells_++;
    pin_floor_ = std::max(pin_floor_, s + 1);
    return s;
  }

  // End every open scope's current cleanup segment here and start a new one:
  // the segments differ only in how many cells existed, which is what decides
  // Release vs CellRelease for the slots each releases.
  void split_cleanup_segments() {
    for (auto sc = scopes_.rbegin(); sc != scopes_.rend(); ++sc) {
      auto pc = static_cast<uint32_t>(chunk_.code.size());
      if (sc->start_pc == pc) continue;  // nothing emitted in this segment
      record_cleanup(*sc, pc);
      sc->start_pc = pc;
    }
  }

  // One segment of a scope's unwind step, in the innermost-first order the
  // walk relies on. compile_try turns the segments of a try body's scope into
  // catching ones.
  void record_cleanup(Scope& sc, uint32_t end) {
    sc.segments.push_back(chunk_.cleanups.size());
    chunk_.cleanups.push_back({sc.start_pc, end, /*parent=*/-1, sc.defer_mark,
                               sc.slot_watermark, named_top_, n_cells_,
                               Chunk::kNoHandler, -1, sc.dispose_base,
                               sc.site_slot});
  }
  uint32_t pend_line_ = 0, pend_col_ = 0;
  // Compiling library source: every position it stamps carries
  // kLibraryLineBit. Decided per unit and inherited by the functions nested in
  // it, not read off each node — a transform re-parses a body under a path of
  // its own (a generator's `<gen#N>`).
  bool library_ = false;
  // The module being compiled, inherited the same way and for the same
  // reason: what a `@value` field may name is read off the whole module, as
  // lint reads it (FnAnalysis::declared_types).
  const peg::Ast* module_root_ = nullptr;

  int64_t pos_line(size_t line) const {
    return static_cast<int64_t>(line) | (library_ ? culebra::kLibraryLineBit : 0);
  }
  int64_t packed_pos(const peg::Ast& at) const {
    return _jit_pack_pos(pos_line(at.line), static_cast<int64_t>(at.column));
  }

  [[noreturn]] static void reject(const peg::Ast& ast, const std::string& what) {
    throw Unsupported{what, ast.line, ast.column};
  }

  void stamp(const peg::Ast& ast) {
    if (ast.line) {
      pend_line_ = static_cast<uint32_t>(pos_line(ast.line));
      pend_col_ = static_cast<uint32_t>(ast.column);
    }
  }

  // The same, from a position an analysis produced rather than a node.
  void stamp_at(size_t line, size_t col) {
    if (line) {
      pend_line_ = static_cast<uint32_t>(pos_line(line));
      pend_col_ = static_cast<uint32_t>(col);
    }
  }

  // The innermost compile_expr frame owns the pending position while it
  // emits, and restores the caller's on exit — the compiler-time analog of
  // the JIT's PosGuard, so an operator instruction is attributed to its own
  // expression node, not to the last leaf of its operands.
  struct StampGuard {
    Compiler& c;
    uint32_t l, col;
    StampGuard(Compiler& c_, const peg::Ast& ast)
        : c(c_), l(c_.pend_line_), col(c_.pend_col_) {
      c.stamp(ast);
    }
    ~StampGuard() {
      c.pend_line_ = l;
      c.pend_col_ = col;
    }
  };

  // A branch on a condition the program wrote: a condition to_bool rejects
  // reports where it was written, not at whatever was compiled last (the `if`
  // statement, or the arm before an `else if`).
  size_t emit_test(Op op, int32_t slot, const peg::Ast& cond) {
    StampGuard at(*this, cond);
    return emit(op, slot);
  }

  size_t emit(Op op, int32_t a = 0, int32_t b = 0, int32_t c = 0,
              int32_t d = 0) {
    if (chunk_.positions.empty() ||
        chunk_.positions.back().line != pend_line_ ||
        chunk_.positions.back().col != pend_col_) {
      chunk_.positions.push_back(
          {static_cast<uint32_t>(chunk_.code.size()), pend_line_, pend_col_});
    }
    record_temp_point();
    chunk_.code.push_back({op, a, b, c, d});
    return chunk_.code.size() - 1;
  }

  // Delta-code the live statement temporaries for the instruction about to be
  // emitted: the unwind path releases exactly these before it runs any defer.
  // Unchanged sets (whole runs of instructions inside one expression) reuse
  // the previous entry.
  void record_temp_point() {
    if (!chunk_.temp_points.empty()) {
      const auto& last = chunk_.temp_points.back();
      if (last.len == stmt_temps_.size() &&
          std::equal(stmt_temps_.begin(), stmt_temps_.end(),
                     chunk_.temp_slots.begin() + last.off))
        return;
    } else if (stmt_temps_.empty()) {
      return;
    }
    chunk_.temp_points.push_back(
        {static_cast<uint32_t>(chunk_.code.size()),
         static_cast<uint32_t>(chunk_.temp_slots.size()),
         static_cast<uint32_t>(stmt_temps_.size())});
    chunk_.temp_slots.insert(chunk_.temp_slots.end(), stmt_temps_.begin(),
                             stmt_temps_.end());
  }

  // Jump-target operand encoding, single-sourced: an unconditional Jump
  // carries its target in `.a`, every conditional (and ForPrep) in `.b`.
  void patch_jump(size_t ix, size_t target) {
    auto& insn = chunk_.code[ix];
    (insn.op == Op::Jump ? insn.a : insn.b) = static_cast<int32_t>(target);
  }
  void patch_to_here(size_t ix) { patch_jump(ix, chunk_.code.size()); }

  int32_t alloc_raw(const peg::Ast& at, std::string name, bool named) {
    // Every binding this frame declares passes through here — the one gate
    // on the frame's slot budget.
    if (next_slot_ >= kMaxSlots)
      reject(at, culebra::format("frame larger than {} slots", kMaxSlots));
    assert(live_temps_top() <= next_slot_);
    int32_t s = next_slot_++;
    if (s >= static_cast<int32_t>(chunk_.slot_names.size()))
      chunk_.slot_names.resize(s + 1);
    chunk_.slot_names[s] = std::move(name);
    if (s >= static_cast<int32_t>(slot_named_.size())) {
      slot_named_.resize(s + 1);
      slot_cell_.resize(s + 1);
      slot_rank_.resize(s + 1);
    }
    slot_named_[s] = named;
    slot_cell_[s] = false;
    slot_rank_[s] = next_rank_++;
    high_water_ = std::max(high_water_, next_slot_);
    return s;
  }

  int32_t alloc_slot(const peg::Ast& at, std::string name) {
    int32_t s = alloc_raw(at, std::move(name), /*named=*/true);
    named_top_ = next_slot_;
    return s;
  }

  int32_t alloc_temp(const peg::Ast& at) {
    int32_t s = alloc_raw(at, "(tmp)", /*named=*/false);
    stmt_temps_.push_back(s);
    return s;
  }

  int32_t kconst(JitValue v) {
    chunk_.consts.push_back(v);
    return static_cast<int32_t>(chunk_.consts.size()) - 1;
  }

  int32_t kconst_long(int64_t v) { return kconst({TAG_LONG, v}); }

  // A declaration position packed for PosSnap's last-resort argument (the
  // JIT bakes the same current_line_/column_ pair into its prologue call).
  int32_t def_pos_const(const peg::Ast& at) { return kconst_long(packed_pos(at)); }

  // Record where the just-emitted call's arguments were written, so a
  // typed-parameter error in the callee reports at the argument expression
  // (the lowering's publish_site rodata array, per instruction). A null
  // node — the UFCS receiver, which has no argument expression — takes the
  // call's own position, as the JIT's null entry does.
  void record_call_argpos(size_t ix, const peg::Ast& at,
                          std::vector<const peg::Ast*> arg_asts) {
    if (arg_asts.empty()) return;
    std::vector<int64_t> packed;
    packed.reserve(arg_asts.size());
    for (const auto* a : arg_asts) {
      packed.push_back(packed_pos(a ? *a : at));
    }
    chunk_.call_argpos.emplace_back(static_cast<uint32_t>(ix),
                                    std::move(packed));
  }

  // The member name the call at `ix` read its callee by (Chunk::call_names).
  void record_call_name(size_t ix, std::string_view name) {
    chunk_.call_names.emplace_back(static_cast<uint32_t>(ix),
                                   kconst_str(name));
  }

  // What both grants refuse: a binding whose value is a run-time question —
  // reassignment (`mut`, or a skippable declaration's), and a REPL session
  // cell the next line can refill.
  static bool binding_writes_once(const Binding& b) {
    return !b.is_mut && !b.session && !b.conditional && !b.shadowed_builtin &&
           !b.awaits_implicit && b.mut_slot < 0;
  }

  // `let car = self.car`: the field's annotation names a class, so this name
  // means an instance of it from here on — the same promise a parameter's
  // annotation carries, arriving through the field's instead. Only a name
  // bound once takes it: a `mut` rebound from somewhere else would carry an
  // answer its later reads no longer earn (the read verifies the tag it was
  // promised either way, so a stale answer costs a TypeError, not a wrong
  // value — but the binding should not claim what it cannot keep).
  void grant_declared_class(Binding& b, const peg::Ast& rhs,
                            std::string_view annotation = {}) {
    using namespace peg::udl;
    if (b.is_mut) return;
    // `let a: Vector2 = <anything>` is checked at the declaration (§14), so
    // the name means an instance of that class from here on — the one route
    // that reaches an array element, which carries no type of its own.
    if (!annotation.empty()) {
      auto type = lower_annotation(annotation);
      if (const auto* fields = culebra::class_field_types_of(type)) {
        b.decl_fields = fields;
        b.decl_field_classes = culebra::class_field_classes_of(type);
        return;
      }
    }
    const peg::Ast* node = &rhs;
    while (!node->is_token && node->nodes.size() == 1) node = node->nodes[0].get();
    if (node->is_token || node->nodes.size() != 2) return;
    const peg::Ast& head = *node->nodes[0];
    const peg::Ast& step = *node->nodes[1];
    if (step.original_tag != "DOT"_) return;
    auto cls = field_class_name(head, step.token);
    if (const auto* fields = culebra::class_field_types_of(cls)) {
      b.decl_fields = fields;
      if (const auto* named = culebra::class_field_classes_of(cls))
        b.decl_field_classes = named;
    }
  }

  // The class `<head>.<field>`'s annotation names — the step that lets
  // `self.car.speed` know what `speed` is. Empty where the field is scalar,
  // absent, or reached through a name that promises nothing.
  std::string_view field_class_name(const peg::Ast& head,
                                    std::string_view field) {
    using namespace peg::udl;
    if (head.tag != "IDENTIFIER"_) return {};
    const culebra::ClassFieldClasses* named = nullptr;
    if (head.token == "self") {
      named = self_field_classes_;
    } else if (const Binding* b = lookup_at(head)) {
      named = b->decl_field_classes;
    }
    return field_class_in(named, field);
  }

  // The class `field`'s annotation names in a class's table of them
  // (culebra::class_field_classes_of), or empty.
  static std::string_view field_class_in(
      const culebra::ClassFieldClasses* named, std::string_view field) {
    if (!named) return {};
    auto it = named->find(field);
    return it == named->end() ? std::string_view{} : it->second;
  }

  // `b` reads as a closure over `chunk` for as long as it is in scope: its
  // declaration is the only write, and it is the `fn` literal just
  // compiled. A lazy forward reference declines too — its sentinel is a
  // value a read still has to test.
  void grant_known_chunk(Binding& b, int32_t chunk) {
    if (chunk < 0 || b.lazy || !binding_writes_once(b)) return;
    settle_callee(b, chunk, /*via_mono=*/false);
  }

  // `b` is a `fn name` whose dispatcher can only ever hold `chunk`'s body.
  // `lazy` is allowed here and nowhere else: a `fn` binding never sheds it,
  // because its declaration is hoisted and a read before it ran has to keep
  // testing for the sentinel — and having passed that test, the value IS
  // this declaration's dispatcher (which is also why a `shadowed` fallback,
  // where it need not be, declines). What rules the table out from growing
  // is the caller's (Scope::sole_multifn); what rules out a second write to
  // the cell is the same revocation grant_known_chunk relies on. An annotated
  // overload is granted too: its sites ask the dispatcher's gate before they
  // enter (Chunk::Reach::MonoGated).
  void grant_mono_chunk(Binding& b, int32_t chunk) {
    if (chunk < 0 || b.shadowed || !binding_writes_once(b)) return;
    // A gated overload has a shortcut only at one fixed arity
    // (_jit_multifn_refresh_mono): with a default or `*args` it never would.
    const Chunk& f = chunk_ref(chunk);
    if (mono_reach(chunk) == Chunk::Reach::MonoGated &&
        (f.cb_max < 0 || f.cb_min != f.cb_max))
      return;
    settle_callee(b, chunk, /*via_mono=*/true);
  }

  void settle_callee(Binding& b, int32_t chunk, bool via_mono) {
    b.known = {chunk, via_mono, b.is_cell ? prog_.next_known_cell++ : -1};
  }

  // `b` is a class declaration's name, and `Name.new(...)` reaches `chunk`
  // for as long as it is in scope. Same "the declaration is the only write"
  // rule as grant_known_chunk, and it takes a cell id for the same reason: a
  // re-declaration has to strike the sites that resolved through it. The
  // caller decides eligibility — see Binding::Known::ctor.
  void grant_known_ctor(Binding& b, int32_t chunk) {
    if (chunk < 0 || !binding_writes_once(b)) return;
    b.known.ctor = chunk;
    if (b.is_cell && b.known.cell < 0) b.known.cell = prog_.next_known_cell++;
  }

  // `b` is a `let` whose declaration wrote a scalar literal, and reads as
  // that scalar for as long as it is in scope: grant_known_chunk's rule
  // again, and a cell id for the same reason. Only a cell binding takes it.
  // A plain slot's read is the slot itself, and the lowering already sees
  // the constant stored into it; what a cell hides is the value behind the
  // pointer — from the lowering's folding, and from the executor as a load
  // and a retain per read.
  void grant_known_const(Binding& b, const peg::Ast& rhs) {
    if (!b.is_cell || b.lazy || !binding_writes_once(b)) return;
    auto v = literal_scalar(rhs);
    if (!v) return;
    b.known.constant = *v;
    if (b.known.cell < 0) b.known.cell = prog_.next_known_cell++;
  }

  // A parameter just compiled whose every read is a number
  // (FnAnalysis::number_declarations): `name`, declared once in `form`,
  // annotated as one. What lets `k * v` dispatch to `v`'s reflected method
  // unasked. A `let`'s answer is number_let's.
  void grant_number(const peg::Ast& name, culebra::resolve::Form form,
                    bool number) {
    if (number && analysis_.declared_once_as(name, form))
      analysis_.number_declarations.insert(analysis_.declaration_of(name));
  }

  // Whether an annotation admits only Longs and Floats (`Float`, `Long`,
  // `Long | Float`), so a parameter checked against it holds a number: the
  // tags the check itself decides by.
  static bool annotation_is_number(std::string_view type) {
    const auto numbers = _culebra_tag_bit(TAG_LONG) | _culebra_tag_bit(TAG_FLOAT);
    const auto* a = culebra::shape_registry().intern_annotation(type);
    return a->exact && a->tags && !(a->tags & ~numbers);
  }

  // Whether `e` evaluates to a Long or a Float whenever it evaluates at all:
  // a numeric literal, a name that holds one (a parameter annotated as one,
  // a `let` of one: number_let), or an
  // arithmetic operator over such, which no class can answer for (it may
  // throw instead: `1 / 0`).
  bool static_number(const peg::Ast& e) {
    using namespace peg::udl;
    if (auto v = literal_scalar(e)) return v->tag == TAG_LONG || v->tag == TAG_FLOAT;
    // By the declaration the name means, not the binding the compile's scope
    // holds now: a round asks before the statements it decides compile, and
    // a name redeclared among them (`let k = Obj()` in a loop body) is
    // another declaration, not yet known to be a number.
    if (e.tag == "IDENTIFIER"_) {
      const peg::Ast* decl = analysis_.declaration_of(e);
      return decl && (analysis_.number_declarations.contains(decl) ||
                      number_let(*decl));
    }
    if (e.tag == "UNARY_MINUS"_) return e.nodes.size() >= 2 && static_number(*e.nodes[1]);
    if ((e.tag != "ADDITIVE"_ && e.tag != "MULTIPLICATIVE"_) || e.nodes.size() < 3)
      return false;
    for (size_t i = 0; i < e.nodes.size(); i++)
      if (i % 2 == 0 ? !static_number(*e.nodes[i])
                     : splice_dunder_for_token(e.nodes[i]->token).empty())
        return false;
    return true;
  }

  // Whether the `let` declared at `decl` holds a number: declared once, by a
  // number. Answered from the declaration, so a round deciding before its
  // statement compiles (precheck_value_bindings_at) and the compile after
  // agree.
  bool number_let(const peg::Ast& decl) {
    using namespace peg::udl;
    auto& known = analysis_.number_lets;
    if (auto it = known.find(&decl); it != known.end()) return it->second;
    known[&decl] = false;  // what a `let` reached again while asked says
    auto parent = decl.parent.lock();
    if (!parent || parent->tag != "ASSIGNMENT"_) return false;
    auto av = culebra::view_assignment(*parent);
    bool number = av.is_let && !av.is_mut && !av.compound && av.rhs &&
                  culebra::assign_name_target(*parent, av) == &decl &&
                  analysis_.declared_once_as(decl,
                                             culebra::resolve::Form::Let) &&
                  static_number(*av.rhs);
    known[&decl] = number;
    return number;
  }

  // The scalar an expression spells when it is a literal — a NUMBER, FLOAT
  // or BOOLEAN, or the negation of a numeric one — as the constant
  // compile_expr loads for it (Op::Neg's Long arm wraps, so this does).
  static std::optional<JitValue> literal_scalar(const peg::Ast& e) {
    using namespace peg::udl;
    switch (e.tag) {
      case "NUMBER"_:
        return JitValue{TAG_LONG, culebra::parse_integer_literal(e.token)};
      case "FLOAT"_:
        return JitValue{TAG_FLOAT,
                        _culebra_double_to_bits(
                            culebra::parse_float_literal(e.token))};
      case "BOOLEAN"_:
        return JitValue{TAG_BOOL, e.token == "true"};
      case "UNARY_MINUS"_: {
        auto v = literal_scalar(*e.nodes[1]);
        if (!v) return std::nullopt;
        if (v->tag == TAG_LONG)
          return JitValue{TAG_LONG, static_cast<int64_t>(
                                        0 - static_cast<uint64_t>(v->data))};
        if (v->tag == TAG_FLOAT)
          return JitValue{TAG_FLOAT, _culebra_double_to_bits(
                                         -_culebra_float_to_double(v->data))};
        return std::nullopt;  // `-true` is the runtime's own TypeError
      }
      default:
        return std::nullopt;
    }
  }

  // A second declaration of the same name in this scope writes the cell the
  // first one owns, so a site resolved through it may now call the wrong
  // code — or read the wrong value. Strike every one of them — including
  // the sites that ran before the re-declaration and were right to resolve,
  // since telling those apart means knowing whether a loop wraps both.
  void revoke_known(Binding& b) {
    if (b.known.cell >= 0) {
      auto it = prog_.resolved_by_cell.find(b.known.cell);
      if (it != prog_.resolved_by_cell.end()) {
        for (const auto& s : it->second) {
          // Only the chunk is struck. Where the callee is read matters to
          // the instruction's own operand — the `b` of a borrowed site names
          // a cell either way — so that bit survives the revocation.
          auto& w = chunk_ref(s.chunk).call_targets[s.pc];
          w = decode_call_target(w).callee_in_cell
                  ? encode_call_target({-1, Chunk::Reach::Direct, true})
                  : kNoCallTarget;
        }
        prog_.resolved_by_cell.erase(it);
      }
      auto ct = prog_.const_sites_by_cell.find(b.known.cell);
      if (ct != prog_.const_sites_by_cell.end()) {
        // A folded read becomes the cell read it stood for, into the same
        // register.
        for (const auto& s : ct->second) {
          auto& in = chunk_ref(s.chunk).code[s.pc];
          in = Insn{Op::CellGet, in.a, s.slot};
        }
        prog_.const_sites_by_cell.erase(ct);
      }
    }
    b.known = {};
  }

  // A chunk, whether or not its compile has finished: the one being built
  // lives in `chunk_` and is not in the program yet — the chunk a `fn name`'s
  // own recursive call names, and the one a cell's sites are struck in (a
  // cell only ever reaches sites in the chunk that declared it, still being
  // built, and in the nested chunks that captured it, which finished and
  // moved into the program before the re-declaration could run).
  const Chunk& chunk_ref(int32_t chunk) const {
    return chunk == chunk_idx_ ? chunk_
                               : prog_.chunks[static_cast<size_t>(chunk)];
  }
  Chunk& chunk_ref(int32_t chunk) {
    return chunk == chunk_idx_ ? chunk_
                               : prog_.chunks[static_cast<size_t>(chunk)];
  }

  // Would a positional call of `argc` arguments reach `chunk`'s body through
  // its dispatcher? The window the lone overload accepts is the chunk's own
  // positional bounds — `cb_min`/`cb_max` are that same "regular parameters
  // only, floor opened by a defaulted tail" derivation, computed once when
  // the chunk was compiled (`cb_max < 0` is the `*args` catch-all).
  bool mono_window_admits(int32_t chunk, int32_t argc) const {
    const Chunk& f = chunk_ref(chunk);
    return argc >= f.cb_min && (f.cb_max < 0 || argc <= f.cb_max);
  }

  // How a site reaches a lone overload: through the dispatcher's gate when it
  // has one, straight in when none — the shape `multifn_pick` can never be
  // asked about.
  Chunk::Reach mono_reach(int32_t chunk) const {
    return culebra::mono_needs_gate(chunk_ref(chunk).param_types)
               ? Chunk::Reach::MonoGated
               : Chunk::Reach::Mono;
  }

  // Record that the call at `ix` reaches a named chunk, under the cell its
  // callee traces back to (-1 for a plain slot, which no re-declaration can
  // reach) — and, independently of that, whether the site reads its callee
  // through a cell.
  void record_call_target(size_t ix, StaticCallee target, int32_t argc,
                          bool callee_in_cell = false) {
    int32_t chunk = target.chunk;
    // A dispatcher's body is reached only for the arities its one overload
    // accepts; every other count is the DispatchError the dynamic arm
    // raises, so those sites stay unresolved.
    if (chunk >= 0 && Chunk::via_dispatcher(target.reach) &&
        !mono_window_admits(chunk, argc))
      chunk = -1;
    if (chunk < 0 && !callee_in_cell) return;
    if (chunk_.call_targets.size() <= ix)
      chunk_.call_targets.resize(ix + 1, kNoCallTarget);
    chunk_.call_targets[ix] = encode_call_target(
        {chunk, chunk >= 0 ? target.reach : Chunk::Reach::Direct,
         callee_in_cell});
    if (chunk >= 0 && target.cell >= 0)
      prog_.resolved_by_cell[target.cell].push_back(
          {chunk_idx_, static_cast<uint32_t>(ix)});
  }

  // Runtime string layout via _str_init (rt_string.inc.h — the same header +
  // NUL shape the JIT bakes into .rodata); the value points at the bytes
  // (see the str_arena comment on Chunk). Repeated spellings (a lazy
  // binding's name read at every site) intern to one entry.
  int32_t kconst_str(std::string_view bytes) {
    auto [it, fresh] = str_const_ix_.try_emplace(std::string(bytes), 0);
    if (!fresh) return it->second;
    auto buf =
        std::make_unique<char[]>(sizeof(JitStrHeader) + bytes.size() + 1);
    char* data = _str_init(buf.get(), bytes.size());
    std::memcpy(data, bytes.data(), bytes.size());
    chunk_.str_arena.push_back(std::move(buf));
    it->second = kconst({TAG_STRING, reinterpret_cast<int64_t>(data)});
    return it->second;
  }

  // A name op's constant, which the runtime reads as a C string: no NUL (a
  // key holding one goes by value).
  static bool nameable(std::string_view name) {
    return name.find('\0') == std::string_view::npos;
  }
  int32_t name_const(std::string_view name) {
    assert(nameable(name) && "a property name crosses the C ABI as a C string");
    return kconst_str(name);
  }

  // A fresh Chunk::PropSite for one property-access instruction to name
  // (its `c`): every instruction its own, so each keeps its own caches.
  int32_t prop_site(std::string_view name) {
    auto* key =
        reinterpret_cast<const char*>(chunk_.consts[name_const(name)].data);
    chunk_.prop_sites.push_back({key, culebra::prop_key_kind(name), {}, {}});
    return static_cast<int32_t>(chunk_.prop_sites.size() - 1);
  }

  // The Chunk::type_sites row a check against `type` names (its `b`).
  int32_t type_site(std::string_view type) {
    const auto* a = culebra::shape_registry().intern_annotation(type);
    auto& sites = chunk_.type_sites;
    auto it = std::ranges::find(sites, a);
    if (it == sites.end()) it = sites.insert(it, a);
    return static_cast<int32_t>(it - sites.begin());
  }

  // Freeze what the runtime needs of the frame layout: the slot count, the
  // cell ranks each cleanup step reads to pick its release op, and the
  // scope chain the throw path walks.
  void finalize_chunk() {
    chunk_.num_slots = high_water_;
    chunk_.slot_cell_rank.resize(static_cast<size_t>(high_water_),
                                 Chunk::kNotACell);
    slot_rank_.resize(static_cast<size_t>(high_water_));
    chunk_.slot_rank = slot_rank_;
    if (chunk_.cleanups.empty()) return;
    // The frame scope's segments carry the frame's defers, and the outermost
    // pair stretches over the whole chunk — a throw in the prologue, before
    // any scope opened, still owes those defers and the frame's releases.
    for (size_t ix : frame_segments_) {
      auto& seg = chunk_.cleanups[ix];
      if (seg.defer_mark_slot < 0) seg.defer_mark_slot = frame_defer_mark_;
    }
    if (!frame_segments_.empty()) {
      chunk_.cleanups[frame_segments_.front()].start = 0;
      chunk_.cleanups[frame_segments_.back()].end =
          static_cast<uint32_t>(chunk_.code.size());
    }
    // Chain the scopes: segments are innermost-first, so a scope's encloser is
    // the first later entry whose range contains it (splits close every open
    // scope at once, so the two always nest cleanly). A frame segment has no
    // encloser and keeps parent -1, which is what makes it the frame step.
    for (size_t k = 0; k + 1 < chunk_.cleanups.size(); ++k) {
      auto& cu = chunk_.cleanups[k];
      for (size_t m = k + 1; m < chunk_.cleanups.size(); ++m) {
        const auto& out = chunk_.cleanups[m];
        if (out.start <= cu.start && cu.end <= out.end) {
          cu.parent = static_cast<int32_t>(m);
          break;
        }
      }
    }
  }

  // A scope opens where its first instruction will land, and adopts the mark
  // its DeferScope took just before it (the mark slot belongs to the
  // enclosing scope, so it is established outside this push).
  //
  // Its own first slot is the owned-stack watermark its exit resolves — the
  // JIT's per-scope `owned_mark` SSA value, which a register machine has to
  // keep somewhere. A frame scope takes none here: its slots [0, arity) are
  // the ABI's, so establish_frame_owned_mark places it once the parameters
  // are laid out.
  // The optional init clause of `if` / `while` / `match` (`if mut x = f(); …`)
  // scopes its bindings to the whole construct: one scope around the lot,
  // with the bindings as ordinary declarations inside it. They outlive every
  // arm and every iteration (a captured one is a single cell, not one per
  // turn) and die at the construct's exit, where this scope's ladder runs.
  // The clause registers no defer of its own, so no DeferScope is opened
  // here; an arm or a body inside opens its own.
  struct InitScope {
    Compiler& c;
    bool open;
    InitScope(Compiler& comp, const peg::Ast& at, const peg::Ast* init)
        : c(comp), open(init != nullptr) {
      if (!open) return;
      c.push_scope(at);
      for (const auto& b : init->nodes) c.compile_statement(*b);
    }
    ~InitScope() {
      if (open) c.pop_scope();
    }
    InitScope(const InitScope&) = delete;
    InitScope& operator=(const InitScope&) = delete;
  };

  void push_scope(const peg::Ast& at, bool owned_mark = true) {
    scopes_.push_back({{}, next_slot_, named_top_,
                       static_cast<uint32_t>(chunk_.code.size()),
                       std::exchange(pending_scope_mark_, -1)});
    if (owned_mark) take_owned_mark(at);
  }

  // The one door into a scope's binding list, so the debug table's live
  // ranges cannot drift from what `lookup_name` answers: a name is visible
  // from the instruction its declaration landed at until its scope closes.
  // `name` is the node that declares it. A binding no name node declares —
  // the compiler's own, `self`, `fn`, `__ARGS__`, a capture, the body's own
  // name — goes through push_unnamed_binding instead.
  Binding& push_binding(const peg::Ast& name, Binding b) {
    Binding& pushed = push_unnamed_binding(std::move(b));
    note_declaration(name, pushed);
    return pushed;
  }

  Binding& push_unnamed_binding(Binding b) {
    b.debug_start = static_cast<uint32_t>(chunk_.code.size());
    scopes_.back().bindings.push_back(std::move(b));
    return scopes_.back().bindings.back();
  }

  // ---- the scope agreement check (scope_check.h) ---------------------------

  // A declaration statement binding `b`, pushed for it or already in scope
  // (a pre-declared cell, a captured name's cell, the session's): it has to
  // be the variable resolve.h says the statement declares.
  void note_declaration(const peg::Ast& name, Binding& b) {
    if (!check_ || !check_->covers(name, b.name)) return;
    check_->count_check();
    size_t s = check_->symbol_of(name);
    if (s == scope_check::kUnrecorded) return check_->missing(name, b.name);
    if (b.symbol != s && b.symbol != scope_check::kUnrecorded &&
        b.symbol != culebra::resolve::kNone)
      check_->mismatch("declaration", name, b.name, s, b.symbol);
    b.symbol = s;
    b.declaration_compiled = true;
    check_one_cell(name, b);
  }

  // A variable a closure captured from one cell keeps that cell: the closure
  // would not see what a second one holds.
  void check_one_cell(const peg::Ast& name, const Binding& b) {
    if (!b.is_cell || b.session) return;
    auto it = captured_cell_.find(b.symbol);
    if (it != captured_cell_.end() && it->second != b.slot)
      check_->mismatch("second-cell", name, b.name, b.symbol, b.symbol);
  }

  void note_captured_cell(const peg::Ast& fn, std::string_view name,
                          const Binding& b) {
    if (!check_ || b.session || b.symbol >= check_->resolution().symbols.size())
      return;
    auto [it, fresh] = captured_cell_.try_emplace(b.symbol, b.slot);
    if (!fresh && it->second != b.slot)
      check_->mismatch("second-cell", fn, name, b.symbol, b.symbol);
  }

  // The variable a use of `b` means where it is compiled: a pre-declaration
  // whose declaration has not compiled yet still means what it shadows.
  static size_t static_symbol(const Binding* b) {
    if (!b) return culebra::resolve::kNone;
    if (b->declaration_compiled || !b->lazy || b->session) return b->symbol;
    return b->shadowed ? static_symbol(b->shadowed.get())
                       : culebra::resolve::kNone;
  }

  // A use of the name node `name` that the compiler resolved to `b`
  // (null: nothing in scope binds it).
  void check_use(const peg::Ast& name, const Binding* b) {
    if (!check_ || lookahead_ || !check_->covers(name, name.token)) return;
    check_->count_check();
    size_t expected = check_->symbol_of(name);
    if (expected == scope_check::kUnrecorded)
      return check_->missing(name, name.token);
    size_t actual = static_symbol(b);
    // A spliced body's own name with no binding of its class open (a field
    // run's, lookup_name_mut) means the class the frame splices.
    if (!b && !member_frames_.empty() &&
        name.token == member_frames_.back().own_name)
      actual = check_->symbol_of(
          *class_name_node(*member_frames_.back().class_ast));
    // A binding no name node declared (what `culebra test` supplies around
    // a test file) is a name the program does not declare either.
    if (actual == scope_check::kUnrecorded && expected == culebra::resolve::kNone)
      actual = expected;
    // In a session the top level's names are the session's cells, which
    // carry no resolve.h symbol: both answer "the session".
    if (repl_) {
      const auto& res = check_->resolution();
      auto top = [&](size_t s) {
        return s < res.symbols.size() && res.symbols[s].scope == 0;
      };
      if (top(expected)) expected = culebra::resolve::kNone;
      if ((b && b->session) || top(actual)) actual = culebra::resolve::kNone;
    }
    if (actual != expected)
      check_->mismatch("use", name, name.token, expected, actual);
  }

  // A pre-declaration names the variable its declaration statement will.
  // Its anchor is the declared name, or a whole destructuring statement
  // whose leaf the declaration itself then names (note_declaration).
  void tag_predeclaration(const peg::Ast& at, Binding& b) {
    if (!check_ || !check_->covers(at, b.name)) return;
    size_t s = check_->symbol_of(at);
    if (s == scope_check::kUnrecorded) return;
    b.symbol = s;
    check_one_cell(at, b);
  }

  // A bare write. One to a conditional pre-declaration is that declaration
  // when it is the first to run (emit_rebind decides at run time), so it
  // names the variable the way a `let` would.
  void check_write(const peg::Ast& name, const Binding* b) {
    if (b && b->conditional)
      note_declaration(name, *lookup_name_mut(b->name));
    else
      check_use(name, b);
  }

  void count_dynamic() {
    if (check_) check_->count_dynamic();
  }

  // The symbol a function body's own name (FuncInfo::own_name) stands for:
  // what resolve.h binds the function to, else (a class member's class) the
  // binding the name has where the body is written.
  size_t own_name_symbol(const peg::Ast& body, std::string_view own) const {
    const auto& res = check_->resolution();
    if (auto it = res.body_scope.find(&body); it != res.body_scope.end())
      if (size_t owner = res.scopes[it->second].owner;
          owner != culebra::resolve::kNone)
        return owner;
    const Binding* outer = lookup_name(own);
    return outer ? outer->symbol : culebra::resolve::kNone;
  }

  // A closing scope's bindings, as the ranges a paused frame is read
  // through. Only a unit compiled for debugging carries them.
  void record_slot_debug(const Scope& sc) {
    if (debug_ == Debug::Off) return;
    auto end = static_cast<uint32_t>(chunk_.code.size());
    for (const auto& b : sc.bindings) {
      if (b.slot < 0 || b.session) continue;  // a session cell is not a slot
      chunk_.slot_debug.push_back({b.slot, b.debug_start, end, b.is_mut,
                                   b.is_cell, b.name});
    }
  }

  // The frame's own watermark, taken after the parameter slots and before
  // the prologue runs any user code (a default expression can already build
  // a resource). `return` and the unwind's frame step resolve from it: it is
  // the lowest mark in the frame, so one run covers every scope still open.
  void establish_frame_owned_mark(const peg::Ast& at) {
    take_owned_mark(at);
    chunk_.owned_frame_depth = scopes_.front().owned_mark;
  }

  // The current scope's slot in the frame's mark array: its static depth.
  void take_owned_mark(const peg::Ast& at) {
    auto d = static_cast<int32_t>(scopes_.size()) - 1;
    if (d >= kMaxOwnedDepth)
      reject(at, culebra::format("scopes nested deeper than {}", kMaxOwnedDepth));
    scopes_.back().owned_mark = d;
    chunk_.owned_depths = std::max(chunk_.owned_depths, d + 1);
    emit(Op::OwnedMark, d);
  }

  // The release ladder every scope exit uses (reverse order, mirroring the
  // JIT's frame ladder). Releases only the named slots: statement temps in
  // the range are owned by a live TempScope (or are a frame's return-value
  // slot), which release on their own paths.
  // The compile-time caller of the same release_order_by_rank the runtime
  // unwind uses (the ranks are final by the time any ladder is emitted, so
  // both answer the same order).
  std::vector<int32_t> release_order(int32_t lo, int32_t hi) const {
    return release_order_by_rank(slot_rank_, lo, hi);
  }

  void release_down_to(int32_t watermark) {
    release_range(watermark, next_slot_);
  }

  void release_range(int32_t lo, int32_t hi) {
    for (int32_t s : release_order(lo, hi)) {
      // An open for-in closes its iterator at the rung that frees it, so a
      // `return` out of the body — and the loop's own exit — reach it with
      // the iteration's bindings, released by the rungs above, already gone.
      // The instruction is a no-op once the loop has disposed, so the two
      // ladders a `break` walks cannot double-close it.
      for (int32_t base : for_bases_)
        if (s == base + kForIter) emit(Op::ForDispose, base);
      if (slot_named_[s]) {
        if (slot_cell_[s]) emit(Op::CellRelease, s);
        else emit(Op::Release, s);
      }
    }
  }

  // The ladder a jump walks out of every open scope down to scopes_[floor],
  // innermost first, each the way its own fall-through leaves it: its defers,
  // its slots, its owned mark. So a `break`, `continue` or `return` is the
  // same exit as falling out of the nest one scope at a time — an outer
  // scope's defer never sees an inner scope's binding still alive. `lo` is
  // where the outermost of them starts releasing (a loop's own slots sit
  // below its body scope's watermark), `floor_mark` the mark that scope's
  // defers stand on when it carries none itself (a frame's).
  void leave_scopes(size_t floor, int32_t lo, int32_t floor_mark = -1) {
    int32_t hi = next_slot_;
    for (size_t i = scopes_.size(); i-- > floor;) {
      const Scope& sc = scopes_[i];
      const bool last = i == floor;
      int32_t mark = sc.defer_mark;
      if (mark < 0 && last) mark = floor_mark;
      if (mark >= 0) emit(Op::DeferRunTo, mark);
      int32_t from = last ? lo : sc.slot_watermark;
      release_range(from, hi);
      hi = from;
      if (sc.owned_mark >= 0) emit(Op::OwnedExit, sc.owned_mark);
    }
    release_range(lo, hi);  // a jump taken before the floor scope opened
  }

  // Emits the scope's Releases and returns its slots to the allocator
  // (pinned cell slots stay allocated; their stale named flag only costs an
  // outer ladder a redundant nil-safe release). The scope also leaves behind
  // its cleanup segments — the same defers and the same ladder, for the
  // throw path — and those are what compile_try turns into catching ones.
  std::vector<size_t> pop_scope() {
    auto& sc = scopes_.back();
    record_slot_debug(sc);
    record_cleanup(sc, static_cast<uint32_t>(chunk_.code.size()));
    auto segments = std::move(sc.segments);
    if (scopes_.size() == 1) frame_segments_ = segments;  // the frame scope
    release_down_to(sc.slot_watermark);
    // After the ladder, so anything held only by this scope's bindings has
    // already died through the ordinary refcount-0 path (the JIT's
    // pop_scope order); what is left is escaped or cyclic.
    if (sc.owned_mark >= 0) emit(Op::OwnedExit, sc.owned_mark);
    // Named slots end where they did at entry: a temp the statement took
    // before the scope (a `while` condition, a `match` subject) goes back to
    // the allocator with the statement's sweep, not with the enclosing scope.
    // So does one it took inside the scope (a `match` subject under an init
    // clause), whose slot the rest of the statement must not be handed.
    next_slot_ = std::max({sc.slot_watermark, pin_floor_, live_temps_top()});
    named_top_ = sc.named_top;
    scopes_.pop_back();
    return segments;
  }

  // What the name node `name` reads or writes here. Every lookup of a name
  // the program spells goes through this one (a write that may land in the
  // session: lookup_or_session, then check_use), which the scope agreement
  // check holds against resolve.h.
  const Binding* lookup_at(const peg::Ast& name) {
    const Binding* b = lookup_name(name.token);
    check_use(name, b);
    return b;
  }

  // A question about the scope by name, with no name node behind it: what a
  // pre-declaration shadows, whether a write would declare, a capture list's
  // free variable, a parameter the prologue just bound, a UFCS candidate.
  const Binding* lookup_name(std::string_view name) const {
    return const_cast<Compiler*>(this)->lookup_name_mut(name);
  }

  // The same walk, for a caller that settles or tags a binding it found by
  // name (compile_multifn_decl's grant, a declaration's note_declaration).
  // Inside a member body (MemberFrame) the walk stops at the splice's own
  // scopes, and the body's name for its class finds that class's binding.
  Binding* lookup_name_mut(std::string_view name) {
    const MemberFrame* in =
        member_frames_.empty() ? nullptr : &member_frames_.back();
    for (size_t i = scopes_.size(), floor = in ? in->scope_floor : 0;
         i-- > floor;) {
      auto& bs = scopes_[i].bindings;
      for (auto b = bs.rbegin(); b != bs.rend(); ++b)
        if (b->name == name) return &*b;
    }
    if (in && !in->own_name.empty() && name == in->own_name)
      return field_runs_ ? declaring_binding(*in->class_ast)
                         : value_class_binding(*in->class_ast);
    return nullptr;
  }

  // The binding a flat `@value` class's declaration gave the class to
  // (Known::value_class), whatever a scope in between declares under its
  // name, or null where none is open: a stdlib module's class, which no
  // binding carries, and a class whose run a field's value unboxed
  // (field_runs_), which nothing at the statement need name.
  Binding* declaring_binding(const peg::Ast& cls) {
    for (auto sc = scopes_.rbegin(); sc != scopes_.rend(); ++sc)
      for (auto b = sc->bindings.rbegin(); b != sc->bindings.rend(); ++b)
        if (b->known.value_class == &cls) return &*b;
    return nullptr;
  }
  // The same for a run being reboxed by its class object, which a run a
  // construction made always has within reach: only a stdlib module's class
  // answers null, its name then the unshadowed namespace's.
  Binding* value_class_binding(const peg::Ast& cls) {
    Binding* b = declaring_binding(cls);
    assert((b || std::ranges::any_of(analysis_.stdlib_value_classes,
                                     [&](const auto& e) {
                                       return e.second == &cls;
                                     })) &&
           "a construction's run has its class's declaring binding in scope");
    return b;
  }

  // Emit Releases for (and forget) the temps allocated after `base` — the
  // TempScope dtor body, callable mid-statement where the releases must
  // precede a branch (the while condition). Release is destructive, so a
  // Take'n temp releases as nil.
  void sweep_temps(size_t base, int32_t slot_base) {
    for (size_t i = stmt_temps_.size(); i > base; --i)
      emit(Op::Release, stmt_temps_[i - 1]);
    stmt_temps_.resize(base);
    next_slot_ = std::max({slot_base, named_top_, pin_floor_});
  }

  // Statement temps live until the end of the statement that made them.
  struct TempScope {
    Compiler& c;
    size_t base;
    int32_t slot_base;
    explicit TempScope(Compiler& c_)
        : c(c_), base(c_.stmt_temps_.size()), slot_base(c_.next_slot_) {}
    ~TempScope() { c.sweep_temps(base, slot_base); }
  };

  // One past the highest slot a statement temp still on the sweep list
  // holds (the list ascends, see stmt_temps_).
  int32_t live_temps_top() const {
    return stmt_temps_.empty() ? 0 : stmt_temps_.back() + 1;
  }

  // Forget the consumed temp's sweep-list entry. The list holds each slot
  // once (it ascends, see stmt_temps_); the search runs from the end, where
  // a temp just consumed sits.
  void forget_temp(int32_t slot) {
    for (auto it = stmt_temps_.rbegin(); it != stmt_temps_.rend(); ++it) {
      if (*it == slot) {
        stmt_temps_.erase(std::next(it).base());
        return;
      }
    }
  }

  // Release dst's previous value, then either transfer the temp's +1 or
  // copy-and-retain the borrowed slot. The one store rule every write uses.
  // `dst_is_fresh` skips the Release for a slot known to hold nil (a
  // just-allocated slot, or an if-arm result written once per disjoint path).
  // A Take'n temp is dropped from the statement's sweep list — its +1 moved,
  // so the end-of-statement Release would be a provable no-op.
  //
  // `no_refcount` is the same provable-no-op fact plan_rc_elision computes,
  // and neither subsumes the other: this one is a declaration-time proof over
  // a slot's whole lifetime, where the dataflow drops the slot to Unknown at
  // the first op it does not model. It is the same fact for a whole slot's
  // whole lifetime, not just this one write: a flat `@value` run's own field slot
  // never holds anything but Long/Float/Bool/nil (the decorator's own
  // declaration-time checks forbid a refcounted field, transitively through
  // a nested `@value` field too), so retain/release on it are unconditional
  // no-ops — the Release before AND the retain after both drop out,
  // regardless of `dst_is_fresh`. `copy_run` is the only caller today (an
  // N-slot run copied slot for slot always takes the borrowed, not-owned arm
  // below).
  void store_into(int32_t dst, ExprResult r, bool dst_is_fresh = false,
                  bool no_refcount = false) {
    if (!r.owned && r.slot == dst) return;  // self-assign (`x = x`): the
                                            // Release-then-copy would read
                                            // back the just-nil'd slot
    if (!dst_is_fresh && !no_refcount) emit(Op::Release, dst);
    if (r.owned) {
      emit(Op::Take, dst, r.slot);
      forget_temp(r.slot);
    } else {
      emit(no_refcount ? Op::Move : Op::MoveRetain, dst, r.slot);
    }
  }

  // The cell ops absorb an owned +1 from a register: hand them `r` as an
  // owned temp (retaining a borrowed slot into one first, the ArrayAppend
  // pattern), and drop a consumed temp from the sweep list like store_into.
  int32_t owned_src(const peg::Ast& at, ExprResult r) {
    if (!r.owned) {
      int32_t src = alloc_temp(at);
      emit(Op::MoveRetain, src, r.slot);
      return src;
    }
    forget_temp(r.slot);
    return r.slot;
  }

  // One `self.name = value` per declared field, declaration order, is_init
  // like the JIT's emit_object_set — an initializer that reached the property
  // through a method call is overwritten regardless of its mut flag. Emitted
  // either as the synthetic thunk's body or straight into a `new` body's
  // prologue (see fields_need_a_thunk); one function so the two cannot drift.
  //
  // A maximal run of initializer-less fields is one Op::FieldsInit (their
  // layout is static: names, order, zero values); a field with an
  // initializer is its own store, in place, so declaration order — and what
  // an initializer sees of the fields declared below it — is unchanged. A
  // typed one takes a one-field Op::FieldsInit of its own just before that
  // store, which is how its declared type reaches the slot.
  //
  // `provided` names the fields a field parameter (`new(@x)`) supplies: the
  // slot (or cell) holding the argument, and whether it may be unfilled
  // (`@x?`, or a thunk shared by several `new` overloads). A supplied value
  // is stored at the field's own place in the order, after the same typed
  // layout the zero would have taken, so the slot carries its declared type
  // and the store is checked against it like every other write; an
  // unfilled one falls back to what the declaration says.
  struct ProvidedField {
    int32_t slot;
    bool is_cell;
    bool optional;
  };
  using ProvidedFields = std::map<std::string, ProvidedField, std::less<>>;

  // A supplied field's argument, +1 (retaining the sentinel is a no-op).
  int32_t emit_provided_read(const peg::Ast& at, const ProvidedField& pf) {
    if (!pf.is_cell) return owned_src(at, {pf.slot, /*owned=*/false});
    int32_t v = alloc_temp(at);
    emit(Op::CellGet, v, pf.slot);
    return v;
  }

  void emit_declared_field_stores(const std::vector<const peg::Ast*>& fields,
                                  const ProvidedFields& provided) {
    std::vector<const peg::Ast*> run;
    // The supplied fields of the run: laid out with it (their typed zero
    // and type come from the one FieldsInit, so an untyped one never
    // appends a slot of its own), then overwritten right after.
    std::vector<std::pair<const peg::Ast*, const ProvidedField*>> pending;
    auto flush = [&] {
      if (run.empty()) return;
      emit_declared_field_layout(run);
      run.clear();
      for (auto [f, pf] : pending) {
        TempScope fts(*this);
        int32_t v = emit_provided_read(*f, *pf);
        size_t filled = 0, skip = 0;
        if (pf->optional) {
          filled = emit(Op::JumpIfFilled, v);
          skip = emit(Op::Jump);  // left out: the zero already laid out
          patch_to_here(filled);
        }
        emit(Op::ObjectSet, chunk_.self_slot, v,
             name_const(std::string(culebra::view_method(*f).name)),
             /*mut=*/1);
        if (pf->optional) patch_to_here(skip);
      }
      pending.clear();
    };
    for (const auto* f : fields) {
      auto mv = culebra::view_method(*f);
      auto pf = provided.find(mv.name);
      bool supplied = pf != provided.end();
      if (!mv.value) {
        run.push_back(f);
        if (supplied) pending.emplace_back(f, &pf->second);
        continue;
      }
      flush();
      TempScope fts(*this);
      if (!supplied) {
        emit_declared_field_store(*f, mv);
        continue;
      }
      // An initializer field is only ever supplied through `@x?` (or a
      // thunk parameter): left out, the initializer runs as declared.
      int32_t v = emit_provided_read(*f, pf->second);
      size_t filled = 0, done = 0;
      if (pf->second.optional) {
        filled = emit(Op::JumpIfFilled, v);
        emit_declared_field_store(*f, mv);
        done = emit(Op::Jump);
        patch_to_here(filled);
      }
      if (field_check(field_annotation(mv.type_annotation)).first !=
          culebra::FieldType::Any)
        emit_declared_field_layout({f});
      emit(Op::ObjectSet, chunk_.self_slot, v, name_const(std::string(mv.name)),
           /*mut=*/1);
      if (pf->second.optional) patch_to_here(done);
    }
    flush();
  }

  // One declared field from its declaration alone: the typed zero, or the
  // initializer's value.
  void emit_declared_field_store(const peg::Ast& f, const culebra::MethodView& mv) {
    if (!mv.value) {
      emit_declared_field_layout({&f});
      return;
    }
    // Each initializer is a scope of its own.
    int32_t v = alloc_temp(f);
    compile_scoped_expr_into(*mv.value, v);
    // A slot learns its declared type from the layout op, so a field with
    // an initializer takes its typed zero first and its own store is the
    // overwrite every later write is — checked by the same rule. Emitted
    // after the initializer, which must not see the field it defines.
    if (field_check(field_annotation(mv.type_annotation)).first !=
        culebra::FieldType::Any)
      emit_declared_field_layout({&f});
    emit(Op::ObjectSet, chunk_.self_slot, v, name_const(std::string(mv.name)),
         /*mut=*/1);
    forget_temp(v);  // ObjectSet absorbed the +1
  }

  // The slots for a run of fields as one Op::FieldsInit: the instance takes
  // the whole layout in one step instead of one appended slot per field,
  // each holding its type's zero and carrying its declared type. Semantics
  // are the per-field stores' to the letter; the runtime falls back to those
  // very stores where its fast path does not apply. A field's initializer,
  // if it has one, is the store that follows.
  void emit_declared_field_layout(const std::vector<const peg::Ast*>& fields) {
    Chunk::FieldLayoutSpec spec;
    auto str = [&](std::string_view s) {
      return reinterpret_cast<const char*>(chunk_.consts[kconst_str(s)].data);
    };
    for (const auto* f : fields) {
      auto mv = culebra::view_method(*f);
      spec.keys.push_back(str(mv.name));
      auto declared = field_annotation(mv.type_annotation);
      spec.zeros.push_back(chunk_.consts[zero_const(declared)]);
      auto [type, annotation] = field_check(declared);
      spec.types.push_back(static_cast<uint8_t>(type));
      spec.annotations.push_back(annotation.empty() ? nullptr : str(annotation));
    }
    auto idx = static_cast<int32_t>(chunk_.field_layout_specs.size());
    chunk_.field_layout_specs.push_back(std::move(spec));
    emit(Op::FieldsInit, chunk_.self_slot, idx);
  }

  // A declared field's annotation as its zero and its check read it: as a
  // parameter's is, with the Generic parameters in scope lowered (so `v: T`
  // for a `T: Float` is a Float field), except in a `@packable` class, whose
  // annotations are its byte layout's and read as written, and a `@value`
  // class, which reads its own parameters alone, as its contract does.
  std::string field_annotation(std::string_view annotation) const {
    if (fields_packable_) return std::string(annotation);
    if (value_field_params_)
      return culebra::value_field_annotation(annotation, *value_field_params_);
    return lower_annotation(annotation);
  }

  // What a write to a declared field is checked against, given its
  // field_annotation: a scalar's tag (culebra::field_type_for_annotation),
  // else the annotation by name (FieldType::Named,
  // culebra::field_checked_annotation), else nothing. A `@packable` class's
  // other types are its byte layout's (its packed views check those) and
  // promise a reader nothing (culebra::declared_class_fields).
  std::pair<culebra::FieldType, std::string> field_check(
      std::string_view annotation) const {
    auto type = culebra::field_type_for_annotation(annotation);
    if (type != culebra::FieldType::Any || fields_packable_) return {type, {}};
    auto checked = culebra::field_checked_annotation(annotation);
    if (checked.empty()) return {culebra::FieldType::Any, {}};
    return {culebra::FieldType::Named, std::move(checked)};
  }

  // The constant a typed field with no initializer starts as (the shared
  // zero_kind_for_type table).
  int32_t zero_const(std::string_view type) {
    switch (culebra::zero_kind_for_type(type)) {
      case culebra::ZeroKind::Float:
        return kconst({TAG_FLOAT, _culebra_double_to_bits(0.0)});
      case culebra::ZeroKind::Bool: return kconst({TAG_BOOL, 0});
      case culebra::ZeroKind::String: return kconst_str("");
      case culebra::ZeroKind::Long: return kconst_long(0);
      case culebra::ZeroKind::Nil: break;
    }
    return kconst({TAG_NIL, 0});
  }

  // Declaration point of a captured local: a fresh cell absorbs the value.
  void store_new_cell(const peg::Ast& at, int32_t dst, ExprResult r) {
    emit(Op::CellNew, dst, owned_src(at, r));
  }

  // Every write into an existing cell — a reassignment, and every
  // declaration form that fills the cell a forward reference already
  // minted (`fn`, a decorated `fn`, a class, an enum).
  void store_cell(const peg::Ast& at, int32_t dst, ExprResult r) {
    invalidate_cell(dst);
    emit(Op::CellSet, dst, owned_src(at, r));
  }

  // A write into an existing binding, whichever storage it has — the shape
  // a pre-declaration's fill and every later write share.
  void store_binding(const peg::Ast& at, const Binding& b, ExprResult r) {
    if (b.is_cell) store_cell(at, b.slot, r);
    else store_into(b.slot, r);
  }

  // The value of a lazy binding for a sentinel test: a cell's contents come
  // out into a fresh temp, a plain slot IS the value, so the probe is the
  // slot itself.
  int32_t lazy_probe(const peg::Ast& at, const Binding& b) {
    if (!b.is_cell) return b.slot;
    int32_t probe = alloc_temp(at);
    emit(Op::CellGet, probe, b.slot);
    return probe;
  }

  // A write to a cell a binding was resolved through invalidates what was
  // resolved: the closures already holding that cell now reach other code.
  // `CellNew` needs no such step — its slot is freshly allocated for a
  // binding that does not exist yet.
  // Only `chunk` and `constant` trigger this, deliberately, and `ctor` must
  // not: the grants stand on opposite sides of the write. A `let f = fn …`
  // or `let k = 1` is granted AFTER its store, so any store it must survive
  // is someone else's; a class name is granted BEFORE the class object
  // exists — the chunk index is reserved early so a method constructing its
  // own class can resolve — and the declaration's own `store_cell` would
  // then revoke the grant it just made. Testing `ctor` here turns every
  // `C.new(...)` after a class declaration back into a dynamic call, and
  // does it silently: nothing fails, the resolution simply stops happening.
  void invalidate_cell(int32_t slot) {
    for (auto& sc : scopes_)
      for (auto& b : sc.bindings)
        if (b.slot == slot && (b.known.chunk >= 0 || b.known.constant))
          revoke_known(b);
  }

  // A read of a cell binding: the value comes out retained, so the result
  // is an owned temp, unlike a plain slot's borrow. A lazy
  // dispatcher cell read before its decl ran guards for the unbound
  // sentinel (NameError at the reference, interp parity).
  // `unbound_guard=false` is the UFCS candidate load: a lazy dispatcher
  // cell still holding its sentinel must decline the gate like any other
  // non-Function (interp's env->has is false before the decl ran), not
  // raise the read's NameError — the JIT's optional-candidate rule.
  // The lazy cell this scope pre-declared for `name`, if the declaration
  // has not landed yet — the statement that binds the name fills that
  // cell rather than allocating its own (see predeclare_forward_refs). A
  // capture of a binding that was lazy where the closure was made is lazy
  // too, but its cell is the enclosing frame's variable, not this scope's
  // pre-declaration (owns_cell).
  Binding* predeclared_here(const std::string& name) {
    for (auto& b : scopes_.back().bindings)
      if (b.lazy && b.name == name && (!b.is_cell || b.session || owns_cell(b)))
        return &b;
    return nullptr;
  }

  // Whether `b`'s cell is one this frame made (slot_cell_), rather than one
  // a capture borrows from the closure that runs, which belongs to the frame
  // that made it.
  bool owns_cell(const Binding& b) const {
    return b.slot < static_cast<int32_t>(slot_cell_.size()) &&
           slot_cell_[b.slot];
  }

  // The conditional pre-declaration this scope already holds for `name`.
  // A statement hoists what its skippable expressions declare, and an `if`
  // with an init clause hoists its later tests' again, so an earlier
  // statement in the same scope (or the statement head) has already minted
  // the cell a later one would. The name is a single binding here, so both
  // reuse this cell rather than mint a second one: minting again put the
  // `CellNew` on a path that may not run, leaving a read on another path to
  // walk the shadow chain into a cell never allocated (a segfault), and made
  // a second bare declare of the name a fresh binding instead of the
  // reassignment it is.
  Binding* conditional_here(const std::string& name) {
    auto* b = predeclared_here(name);
    return b && b->conditional ? b : nullptr;
  }

  // A settled cell binding of `name` in this scope — what a re-declaration
  // writes through, since a closure may already hold that cell. Only a cell
  // this frame OWNS (slot_cell_) qualifies: a capture bound from the closure
  // reads as a cell too, but it belongs to the frame that made it, and a
  // declaration shadows such a name rather than writing the enclosing
  // binding — the JIT's rule that a declaration never reuses a borrowed
  // capture. Writing through it made `let sh = 7` visible as 8 outside a
  // `fn () { let sh = sh + 1 }` that ran.
  Binding* captured_here(const std::string& name) {
    for (auto& b : scopes_.back().bindings)
      if (!b.lazy && !b.session && b.is_cell && b.name == name &&
          owns_cell(b))
        return &b;
    return nullptr;
  }

  // A REPL line's own top level — where a declaration binds into the
  // session instead of this program's frame. A block or a function inside
  // the line scopes its locals the ordinary way, exactly as the interp does
  // with a nested Environment.
  bool repl_top() const { return repl_ && !in_function_ && scopes_.size() == 1; }

  // A slot holding the session's cell for `name`. Plain, not a cell slot:
  // the session owns the cell, so the scope's ladder must leave it alone —
  // the borrowed-capture treatment, where Release on a Long is a no-op.
  int32_t session_slot(const peg::Ast& at, std::string_view name) {
    int32_t slot = alloc_slot(at, std::string(name));
    emit(Op::ReplCell, slot, kconst_str(name));
    return slot;
  }

  // Refill a session binding's slot before it is used. The ReplCell that
  // fills it is emitted where the name is FIRST mentioned, which can be inside
  // a branch a later use skips — the binding is scope-wide by design, the
  // instruction is not. Idempotent: the session hands back the one cell it
  // owns. Skipped when it would repeat the instruction just emitted, which is
  // the common case of materializing a binding and reading it at once.
  void ensure_session_slot(const Binding& b) {
    if (!b.session) return;
    if (!chunk_.code.empty()) {
      const auto& last = chunk_.code.back();
      if (last.op == Op::ReplCell && last.a == b.slot) return;
    }
    emit(Op::ReplCell, b.slot, kconst_str(b.name));
  }

  // Register the session's binding for `name` in this scope, so every later
  // read, write and capture in the line goes through the one slot. Lazy: the
  // cell may still hold the unbound sentinel, and then the name means the
  // stdlib global of that name, or nothing at all (`read_shadowing` /
  // `UnboundErr` answer either way, at run time — which is the only time the
  // answer is known).
  Binding& bind_session(const peg::Ast& at, const std::string& name) {
    Binding b{name, session_slot(at, name), repl_session().is_mut(name),
              /*is_cell=*/true, /*lazy=*/true};
    b.shadowed_builtin = is_stdlib_global(name) || is_stdlib_namespace(name);
    b.session = true;
    b.symbol = culebra::resolve::kNone;  // until a declaration here names it
    return push_unnamed_binding(std::move(b));
  }

  // An earlier input of the session declared `name` (the interp's environment
  // chain answering it). Not for a member body being spliced in, which reads
  // no name of the session's (MemberFrame).
  bool session_declared(std::string_view name) const {
    return repl_ && member_frames_.empty() && repl_session().declared(name);
  }

  // Whether a bare write to `name`, bound by nothing in scope, is the
  // session's: always at a line's top level (Op::ReplBind decides
  // declare-or-reassign when the write runs); in a block or function only
  // when an earlier input declared it — otherwise it declares a local, as
  // in a script.
  bool session_owns(std::string_view name) const {
    return repl_top() || session_declared(name);
  }

  // The binding a bare write to `name` lands in: what is in scope, else the
  // session's cell when it owns the name. Null for `self` and the stdlib
  // globals (bound already, nothing here to write) — and, off the REPL, for
  // any name nothing binds.
  const Binding* lookup_or_session(const peg::Ast& at, const std::string& name) {
    if (const Binding* b = lookup_name(name)) return b;
    return session_owns(name) ? &bind_session(at, name) : nullptr;
  }

  // What `name` already holds: what is in scope, else the session's cell when
  // an earlier input declared it. A compound step and a UFCS candidate ask
  // this; binding a cell for every unbound name, as a plain read does, would
  // gate every built-in method call of a session unit.
  const Binding* lookup_or_declared(const peg::Ast& at,
                                    const std::string& name) {
    if (const Binding* b = lookup_name(name)) return b;
    return session_declared(name) ? &bind_session(at, name) : nullptr;
  }

  // Record what a declaration just bound. Only session bindings need it:
  // a frame binding's mutability is settled by the `let` / `mut` the
  // compiler is looking at, while a session name outlives this line and may
  // have been declared the other way by an earlier one.
  void emit_session_decl_bind(const Binding& b, bool is_mut) {
    if (!b.session) return;
    emit(Op::ReplBind,
         static_cast<int32_t>(is_mut ? ReplBindMode::Mut : ReplBindMode::Let),
         kconst_str(b.name));
  }

  // A declaration of a name a closure here already captured writes the cell
  // the closures hold (captured_here); what the earlier declaration promised
  // about its value does not carry over.
  void redeclare_held(const peg::Ast& name, Binding& held, ExprResult v,
                      bool is_mut) {
    note_declaration(name, held);
    store_cell(name, held.slot, v);
    slot_rank_[held.slot] = next_rank_++;  // redeclared here
    emit_session_decl_bind(held, is_mut);
    held.is_mut = is_mut;
    held.decl_fields = nullptr;
    held.decl_field_classes = nullptr;
  }

  // Whether a bare `x = v` on this name declares rather than reassigns —
  // interp's assign_name, where a name the environment chain cannot answer is
  // bound by the write. `self` is bound in every frame there, and a stdlib
  // global is an ordinary immutable binding of the root env, so both are
  // reassignments (and refuse).
  bool declares_implicitly(const std::string& name) {
    if (session_owns(name)) return false;
    // A cell pre-declared for this very write (a closure above captured the
    // name ahead of it): the write is still the declaration, so it fills the
    // cell rather than being mut-checked against the placeholder.
    // A conditional one cannot answer here at all: whether an arm already
    // declared the name is this call's fact, so emit_rebind asks the cell
    // when the write runs.
    if (Binding* pre = predeclared_here(name))
      return !pre->conditional && pre->awaits_implicit;
    if (lookup_name(name)) return false;
    return name != "self" && !is_stdlib_namespace(name) &&
           !is_stdlib_global(name);
  }

  // Every write to a binding already in scope: `x = v`, `x op= v`, a
  // destructuring leaf. The write half of read_shadowing: while a lazy
  // binding still holds the sentinel no declaration of it has run, so the
  // write goes to what the name means until then, under that binding's own
  // rules (a stdlib global's is that it refuses), and a conditional name
  // that shadows nothing is declared by the write, immutably, as a bare
  // declare is. Only one arm ever executes, so both may consume the RHS
  // temp. Returns false when the check is a compile-time one and already
  // lost, so the caller knows its own trailing code is unreachable.
  bool emit_rebind(const peg::Ast& at, const Binding& b, ExprResult r) {
    // A session binding's ReplBind asks for the stdlib global itself.
    bool shadows =
        b.lazy && (b.shadowed || (b.shadowed_builtin && !b.session));
    if (!shadows && b.mut_slot < 0) return emit_bound_rebind(at, b, r);
    count_dynamic();
    // The probe belongs to the enclosing statement's temps: a scope of its
    // own here would roll the slot number back, and the read this assignment
    // returns would take the same number and overwrite the probe's `+1`
    // instead of releasing it.
    int32_t probe = lazy_probe(at, b);
    size_t to_unbound = emit(Op::JumpIfTag, probe, 0, TAG_NO_SELF);
    emit_bound_rebind(at, b, r);
    size_t to_join = emit(Op::Jump, 0);
    patch_to_here(to_unbound);
    if (!shadows) {
      store_binding(at, b, r);
      emit(Op::LoadConst, b.mut_slot, kconst({TAG_BOOL, 0}));
    } else if (b.shadowed) {
      emit_rebind(at, *b.shadowed, r);
    } else {
      emit(Op::ImmutErr, kconst_str(b.name));
    }
    patch_to_here(to_join);
    return true;
  }

  // emit_rebind once a declaration of the name has run: checked against its
  // `mut`, which for a conditional name is the one the declaration that ran
  // wrote (Binding::mut_slot).
  bool emit_bound_rebind(const peg::Ast& at, const Binding& b, ExprResult r) {
    ensure_session_slot(b);
    if (b.session) {
      emit(Op::ReplBind, static_cast<int32_t>(ReplBindMode::Assign),
           kconst_str(b.name), b.shadowed_builtin ? 1 : 0);
    } else if (b.mut_slot >= 0) {
      size_t to_store = emit(Op::JumpIfTrue, b.mut_slot);
      emit(Op::ImmutErr, kconst_str(b.name));
      patch_to_here(to_store);
    } else if (!b.is_mut) {
      emit(Op::ImmutErr, kconst_str(b.name));
      return false;
    }
    store_binding(at, b, r);
    return true;
  }

  // Read a forward-ref pre-declaration that shadows an outer binding:
  // while the cell still holds the unbound sentinel the declaration has
  // not run, so the name means the shadowed binding — what the interp's
  // environment chain answers.
  ExprResult read_shadowing(const peg::Ast& at, const Binding& b) {
    count_dynamic();
    return read_until_declared(
        at,
        [&](int32_t out) {
          if (b.is_cell) {
            emit(Op::CellGet, out, b.slot);
          } else {
            emit(Op::MoveRetain, out, b.slot);
          }
        },
        [&](int32_t out) {
          if (b.shadowed) {
            store_into(out, read_binding(at, *b.shadowed));
          } else {
            emit(Op::Release, out);
            emit(Op::NsGet, out, kconst_str(b.name));
          }
        });
  }

  // A value that holds the unbound sentinel until a declaration has run,
  // read into a fresh temp: `load` fills it, and `outer` replaces the
  // sentinel with what the name means above the declaration.
  ExprResult read_until_declared(const peg::Ast& at, auto load, auto outer) {
    int32_t out = alloc_temp(at);
    load(out);
    size_t to_outer = emit(Op::JumpIfTag, out, 0, TAG_NO_SELF);
    size_t to_join = emit(Op::Jump, 0);
    patch_to_here(to_outer);
    outer(out);
    patch_to_here(to_join);
    return {out, true};
  }

  // Structure of a statement rather than an operand of it: an arm list, an
  // arm, a catch or nobreak clause — whatever runs from it is one of its
  // steps.
  static bool is_clause(const peg::Ast& t) {
    using namespace peg::udl;
    return t.tag == "MATCH_ARMS"_ || t.tag == "MATCH_ARM"_ ||
           t.tag == "CATCH_CLAUSE"_ || t.tag == "COND_ARM"_ ||
           t.tag == "NOBREAK_CLAUSE"_;
  }

  // Whether `parent.nodes[i]` is a step the statement runs as a statement of
  // its own (compile_statement / compile_value_into): a block, a member of a
  // statement list or an init clause, an arm's body.
  static bool is_body(const peg::Ast& parent, size_t i) {
    using namespace peg::udl;
    const auto& c = *parent.nodes[i];
    return parent.tag == "STATEMENTS"_ || parent.tag == "INIT_CLAUSE"_ ||
           c.tag == "STATEMENTS"_ || c.tag == "INIT_CLAUSE"_ ||
           c.tag == "LEXICAL_SCOPE"_ || c.tag == "BLOCK"_ ||
           c.original_tag == "BLOCK"_ ||
           ((parent.tag == "MATCH_ARM"_ || parent.tag == "COND_ARM"_) &&
            i + 1 == parent.nodes.size());
  }

  // A name an assignment binds, and the source offset standing for when that
  // takes effect in evaluation order: a read placed before it may still be
  // held, as an operand, when the write lands.
  struct Rebind {
    std::string_view name;
    size_t at;
  };
  static constexpr size_t kUnpinned = static_cast<size_t>(-1);

  // When what `t.nodes[i]` assigns takes effect, if not at its own offset.
  // A block runs after the rest of its parent, whose parts are consumed by
  // then, so for anything outside it lands when the parent starts; an
  // assignment's right side runs before its target chain, so what the chain
  // assigns lands when the assignment ends. An outer pin holds.
  static size_t child_pin(const peg::Ast& t, size_t i, size_t pin) {
    using namespace peg::udl;
    if (pin != kUnpinned) return pin;
    if (is_body(t, i)) return t.position;
    size_t chain_from = 0, chain_to = 0;
    if (t.tag == "ASSIGNMENT"_) {
      auto av = culebra::view_assignment(t);
      if (av.lvalcnt > 1) chain_from = av.lvaloff, chain_to = av.lvaloff + av.lvalcnt;
    } else if (t.tag == "PLACE_ASSIGN"_) {
      chain_to = culebra::view_place_assign(t).count;
    }
    return i >= chain_from && i < chain_to ? t.position + t.length : kUnpinned;
  }

  // A function, method or type declaration: its bodies compile in a Compiler
  // of their own, and what they assign of ours is a cell, read by copy anyway.
  static bool compiles_apart(const peg::Ast& t) {
    using namespace peg::udl;
    switch (t.tag) {
      case "FUNCTION"_: case "LAMBDA"_: case "MULTIFN_DECL"_: case "METHOD"_:
      case "TRAIT_METHOD"_: case "CLASS_DECL"_: case "TRAIT_DECL"_: case "ENUM_DECL"_:
        return true;
      default:
        return false;
    }
  }

  // Every assignment inside `t`, with when it takes effect: its own offset,
  // or `pin`.
  static void assigned_names(const peg::Ast& t, std::vector<Rebind>& out,
                             size_t pin = kUnpinned) {
    using namespace peg::udl;
    if (compiles_apart(t)) return;
    size_t at = pin != kUnpinned ? pin : t.position;
    switch (t.tag) {
      case "ASSIGNMENT"_:
        if (auto* tgt = culebra::assign_name_target(t, culebra::view_assignment(t)))
          out.push_back({tgt->token, at});
        break;
      case "DESTRUCTURE_ASSIGN"_:
        culebra::for_each_pattern_binding(
            *culebra::view_destructure(t).pattern,
            [&](std::string_view n, auto, auto) { out.push_back({n, at}); });
        break;
      case "PLACE_ASSIGN"_:
        culebra::for_each_place_target(
            t, [](const peg::Ast&) {}, [&](const peg::Ast& n) { out.push_back({n.token, at}); });
        break;
      default: break;
    }
    for (size_t i = 0; i < t.nodes.size(); ++i)
      assigned_names(*t.nodes[i], out, child_pin(t, i, pin));
  }

  // What a statement may rebind while its evaluation still holds an operand
  // that reads it in place: what its parts assign. Not its own target
  // (stored after every read), and not its steps, which compile as
  // statements with lists of their own — `deep` adds those lists too.
  static void statement_writes(const peg::Ast& stmt, std::vector<Rebind>& out,
                               bool deep = false) {
    using namespace peg::udl;
    // A declaration's decorators are its only parts compiled here; the rest
    // (bodies, default parameters) compiles apart.
    if (compiles_apart(stmt)) {
      for (const auto& c : stmt.nodes)
        if (c->tag == "DECORATOR"_) assigned_names(*c, out);
      return;
    }
    for (size_t i = 0; i < stmt.nodes.size(); ++i) {
      const auto& c = *stmt.nodes[i];
      if (is_body(stmt, i)) {
        if (deep) statement_writes(c, out, true);
      } else if (is_clause(c)) {
        statement_writes(c, out, deep);
      } else {
        assigned_names(c, out, child_pin(stmt, i, kUnpinned));
      }
    }
  }

  // The statement_writes of the statement being compiled. A statement in a
  // block an expression runs has its own list — what it assigns is already
  // in the enclosing statement's, pinned to where the block's parent starts.
  std::vector<Rebind> rebound_;
  struct StatementWrites {
    Compiler& c;
    std::vector<Rebind> outer;
    StatementWrites(Compiler& compiler, const peg::Ast& stmt)
        : c(compiler), outer(std::exchange(compiler.rebound_, {})) {
      statement_writes(stmt, c.rebound_);
    }
    ~StatementWrites() { c.rebound_ = std::move(outer); }
    StatementWrites(const StatementWrites&) = delete;
    StatementWrites& operator=(const StatementWrites&) = delete;
  };
  // Whether a read of `name` at `at` comes before a write to it that its
  // statement makes while the read may still be held.
  bool rebound_after(std::string_view name, const peg::Ast& at) const {
    return std::any_of(rebound_.begin(), rebound_.end(), [&](const Rebind& r) {
      return r.name == name && at.position < r.at;
    });
  }

  ExprResult read_binding(const peg::Ast& at, const Binding& b,
                          bool unbound_guard = true) {
    ensure_session_slot(b);
    if (b.lazy && unbound_guard && (b.shadowed || b.shadowed_builtin))
      return read_shadowing(at, b);
    if (!b.is_cell) {
      // A plain slot can carry the sentinel too: a frame that captured `self`
      // where no enclosing frame had a receiver holds one until a call
      // supplies a dynamic one, and reading it there is the interp's
      // NameError.
      if (b.lazy && unbound_guard)
        emit(Op::UnboundErr, b.slot, kconst_str(b.name));
      // Operands evaluate left to right: a read that a later assignment in
      // the same expression could overwrite is taken by value, now —
      // `n + (n = 10)` adds the 1 it read.
      if (rebound_after(b.name, at)) return {owned_src(at, {b.slot, false}), true};
      return {b.slot, false};
    }
    int32_t t = alloc_temp(at);
    if (b.known.constant) {
      // The cell's contents are known (never granted to a lazy binding, so
      // no sentinel to test): load them, and remember the site for the
      // re-declaration that would have to write the cell read back.
      assert(b.known.cell >= 0 && "a constant fact is anchored to its cell");
      size_t ix = emit(Op::LoadConst, t, kconst(*b.known.constant));
      prog_.const_sites_by_cell[b.known.cell].push_back(
          {chunk_idx_, static_cast<uint32_t>(ix), b.slot});
      return {t, true};
    }
    emit(Op::CellGet, t, b.slot);
    if (b.lazy && unbound_guard) emit(Op::UnboundErr, t, kconst_str(b.name));
    return {t, true};
  }

  // The same read for a callee, without the copy. A call borrows what it
  // calls (the register's `+1` is never handed over), so a name whose value
  // cannot change while the call runs needs no register of its own: the Call
  // reads the cell itself, and the retain — plus the release that pays for
  // it at the end of the statement — are both gone. The guard the lazy read
  // owes still runs, and at the name's own position; it just asks the cell.
  //
  // What makes it safe is the cell, not the value. Two halves:
  //   - nothing writes it under the call. `binding_writes_once` leaves only
  //     the declaration as a writer (store_cell, whose invalidate_cell is
  //     the same revocation the resolved-callee grants rely on), and a
  //     declaration is a statement of this frame — which is blocked inside
  //     the call it would have to interleave with.
  //   - nothing frees it under the call: the cell is released by the ladder
  //     of the frame that owns the slot, and that is this same frame.
  // A CAPTURE has the first half but not the second — its cell belongs to
  // the running closure, and nothing here says the closure outlives the call
  // — so the test is `slot_cell_`, not `is_cell` alone. Exec::BorrowWitness
  // checks the claim in the assert lanes.
  const Binding* borrowed_call_head(const peg::Ast& ast) {
    using namespace peg::udl;
    if (ast.nodes.size() < 2 || ast.nodes[0]->tag != "IDENTIFIER"_)
      return nullptr;
    const auto& post = *ast.nodes[1];
    if (post.original_tag != "ARGUMENTS"_ || has_kwargs(post)) return nullptr;
    const Binding* b = lookup_at(*ast.nodes[0]);
    if (!b || !b->is_cell || b->shadowed || !binding_writes_once(*b) ||
        !owns_cell(*b))
      return nullptr;
    return b;
  }

  ExprResult read_borrowed_head(const peg::Ast& at, const Binding& b) {
    guard_lazy(at, b);
    return {b.slot, false};
  }

  // The guard a lazy read owes, at the name's own position, with no value
  // taken: the name is only asked whether its declaration has run.
  void guard_lazy(const peg::Ast& at, const Binding& b) {
    if (!b.lazy) return;
    ensure_session_slot(b);
    StampGuard pos(*this, at);
    emit(Op::UnboundErr, b.slot, kconst_str(b.name), /*in_cell=*/b.is_cell);
  }

  // Scope-level defer mark, established around a block whose scope declares
  // its own defers (scan_eh_defer's scope_has_defer, keyed by `key` — the
  // block node for loop bodies and arms, the LEXICAL_SCOPE node for
  // `{ ... }`). The mark slot lives in the ENCLOSING scope (it must survive
  // this scope's release ladder); DeferMark re-executes per entry, so one
  // slot serves a loop body's every iteration. Exits run before the scope's
  // releases — fall-through here, a jump out via the scope's own mark
  // (leave_scopes), a throw via the region handler's mark (compile_try) or
  // the frame's (run_frame).
  struct DeferScope {
    Compiler& c;
    int32_t mark = -1;
    DeferScope(Compiler& c_, const peg::Ast& key) : c(c_) {
      if (c.analysis_.scope_has_defer.contains(&key)) {
        mark = c.alloc_slot(key, "(defer.mark)");
        c.emit(Op::DeferMark, mark);
        c.pending_scope_mark_ = mark;  // the scope this brackets adopts it
      }
    }
    // Emit the fall-through run, ahead of the caller's pop_scope.
    void close() {
      if (mark >= 0) c.emit(Op::DeferRunTo, mark);
    }
  };

  void compile_block(const peg::Ast& ast, const peg::Ast* defer_key = nullptr) {
    using namespace peg::udl;
    DeferScope ds(*this, defer_key ? *defer_key : ast);
    push_scope(ast);
    predeclare_forward_refs(ast);
    if (ast.tag == "STATEMENTS"_) {
      for (size_t i = 0; i < ast.nodes.size(); i++) {
        precheck_value_bindings_at(ast.nodes, i);
        compile_statement(*ast.nodes[i]);
      }
    } else {
      compile_statement(ast);
    }
    ds.close();
    pop_scope();
  }

  // A block in value position: statements run normally, and the last one's
  // value lands in `dst` (nil for the valueless statements) before the block
  // scope's bindings are released. Every path writes `dst` at most once and
  // arrives with it still nil, so the stores skip the pre-Release.
  // `read` is whether anything reads `dst` afterwards (compile_unread).
  void compile_block_into(const peg::Ast& ast, int32_t dst,
                          const peg::Ast* defer_key = nullptr,
                          bool read = true) {
    using namespace peg::udl;
    DeferScope ds(*this, defer_key ? *defer_key : ast);
    push_scope(ast);
    predeclare_forward_refs(ast);
    compile_body_into(ast, dst, read);
    ds.close();
    pop_scope();
  }

  // An expression that is a scope of its own (resolve.h): what it declares
  // ends with it, so its value lands in `dst`, a slot taken before the scope.
  void compile_scoped_expr_into(const peg::Ast& expr, int32_t dst) {
    push_scope(expr);
    predeclare_conditional_decls(expr);
    {
      TempScope ts(*this);
      store_into(dst, compile_expr(expr), /*dst_is_fresh=*/true);
    }
    pop_scope();
  }

  // compile_block_into's core, scope management left to the caller —
  // compile_try brackets it with the region's own mark/end placement.
  void compile_body_into(const peg::Ast& ast, int32_t dst, bool read = true) {
    using namespace peg::udl;
    if (ast.tag == "STATEMENTS"_) {
      for (size_t i = 0; i + 1 < ast.nodes.size(); i++) {
        precheck_value_bindings_at(ast.nodes, i);
        compile_statement(*ast.nodes[i]);
      }
      if (!ast.nodes.empty())
        compile_value_into(*ast.nodes.back(), dst, read);
    } else {
      compile_value_into(ast, dst, read);
    }
  }

  // One statement in value position. FOR/WHILE evaluate to nil; BREAK /
  // CONTINUE jump away before `dst` is ever read, so they store nothing.
  void compile_value_into(const peg::Ast& ast, int32_t dst, bool read = true) {
    using namespace peg::udl;
    stamp(ast);
    emit_dbg_stmt(ast);
    predeclare_conditional_decls(ast);
    TempScope ts(*this);
    StatementWrites sw(*this, ast);
    switch (ast.tag) {
      case "STATEMENTS"_:
        compile_block_into(ast, dst, /*defer_key=*/nullptr, read);
        break;
      case "FOR"_:
      case "WHILE"_:
      case "YIELD_FROM"_:
      case "BREAK"_:
      case "CONTINUE"_:
      case "RETURN"_:
      case "LEXICAL_SCOPE"_:
      case "DEFER"_:
      case "MULTIFN_DECL"_:  // a decl evaluates to nil (interp parity)
      case "CLASS_DECL"_:
      case "ENUM_DECL"_:
      case "TRAIT_DECL"_:
      case "DEBUGGER"_:
        compile_statement_inner(ast);
        break;
      case "ASSIGNMENT"_: {
        // A run has no one slot to hand over: read, it is reboxed, and the
        // binding goes on as a run; unread, it stays where it is.
        auto r = compile_assignment(ast);
        if (r.unboxed_class && read) r = materialize_run(ast, r);
        if (!r.unboxed_class) store_into(dst, r, /*dst_is_fresh=*/true);
        break;
      }
      case "DESTRUCTURE_ASSIGN"_:
      case "PLACE_ASSIGN"_:
        // Unread, a literal right side builds no value, and `dst` stays nil.
        if (read || !compile_literal_destructure(ast))
          store_into(dst, compile_expr(ast), /*dst_is_fresh=*/true);
        break;
      default:
        store_into(dst, read ? compile_expr(ast) : compile_unread(ast),
                   /*dst_is_fresh=*/true);
        break;
    }
  }

  // An expression whose value nothing reads: a statement's own, and the
  // last statement of an arm of a construct that is one. The construct
  // compiles the same either way; what its arms are told is that a run
  // ending one need not become an instance (compile_value_into).
  ExprResult compile_unread(const peg::Ast& ast) {
    using namespace peg::udl;
    StampGuard pos(*this, ast);
    switch (ast.tag) {
      case "IF"_:
      case "CONDITIONAL"_:
        return compile_if(ast, /*read=*/false);
      case "COND"_:
        return compile_cond(ast, /*read=*/false);
      case "TRY"_:
        return compile_try(ast, /*read=*/false);
      case "MATCH"_:
        return compile_match(ast, /*read=*/false);
      default:
        return compile_expr(ast);
    }
  }

  // The statement boundary a debugger stops at — the interpreter's
  // statement_boundary, in instruction form. Only statements written in the
  // entry module carry one: the stdlib prologues compile into this same
  // chunk, and a debugger stops in user source (the interp's hook skips its
  // `<builtin>` path for the same reason). `debugger` breaks under plain
  // `--debug` too, which is all that mode emits.
  void emit_dbg_stmt(const peg::Ast& ast) {
    using namespace peg::udl;
    if (debug_ == Debug::Off || ast.tag == "STATEMENTS"_) return;
    bool force = ast.tag == "DEBUGGER"_;
    if (!force && debug_ != Debug::Step) return;
    if (ast.path != prog_.source_path) return;
    emit(Op::DbgStmt, force ? 1 : 0);
    chunk_.has_dbg = true;
  }

  void compile_statement(const peg::Ast& ast) {
    if (culebra::is_lowered_frame_marker(ast))
      return compile_lowered_frame_marker(ast);
    stamp(ast);
    emit_dbg_stmt(ast);
    predeclare_conditional_decls(ast);
    TempScope ts(*this);
    StatementWrites sw(*this, ast);
    compile_statement_inner(ast);
  }

  // A lowered frame's marker (parser.h): what it says the prologue already
  // did, so it compiles to nothing.
  void compile_lowered_frame_marker(const peg::Ast& ast) {
    check_use(*ast.nodes[0], nullptr);  // the marker's name binds nothing
  }

  void compile_statement_inner(const peg::Ast& ast) {
    using namespace peg::udl;
    switch (ast.tag) {
      case "STATEMENTS"_:
        // A statement list in STATEMENT position is a transform's expansion
        // of one statement into several (the effects decl lowers to a pair),
        // not a block: what it declares belongs to the enclosing scope, the
        // way the one statement it replaced would have. A real `{ … }` is a
        // LEXICAL_SCOPE and opens its own scope below.
        predeclare_forward_refs(ast);
        for (const auto& n : ast.nodes) compile_statement(*n);
        break;
      case "ASSIGNMENT"_:
        compile_assignment(ast);
        break;
      case "FOR"_:
        compile_for(ast);
        break;
      case "WHILE"_:
        compile_while(ast);
        break;
      case "YIELD_FROM"_:
        compile_yield_from(ast);
        break;
      case "LEXICAL_SCOPE"_:
        // `{ ... }` statement: its own scope, and its own defer scope
        // (scan_eh_defer keys the LEXICAL_SCOPE node; the child is the
        // STATEMENTS list, or a lone collapsed statement).
        compile_block(*ast.nodes[0], /*defer_key=*/&ast);
        break;
      case "DEBUGGER"_:
        // The break itself is emit_dbg_stmt's, at the head of the statement:
        // one boundary, forced. Without `--debug` the statement compiles to
        // nothing at all, which is what it does on the other two backends.
        break;
      case "IMPORT_STMT"_:
        compile_import(ast);
        break;
      case "EXPORT_STMT"_:
        // Nothing at the point it is written: emit_module_export walks the
        // module's statements once its body is done, so the whole binding
        // dance lives in one place (the interp's eval, the JIT's
        // emit_build_and_register_export).
        break;
      case "DEFER"_: {
        // `defer { ... }` — the body becomes a 0-arity chunk (the same
        // closure machinery as a fn literal, captures included), pushed
        // onto the global defer stack. DeferPush borrows; the statement
        // temp's sweep drops our +1 (compile_defer's push-then-drop).
        int32_t t = alloc_temp(ast);
        emit(Op::MakeClosure, t, compile_defer_chunk(ast));
        emit(Op::DeferPush, t);
        break;
      }
      case "MULTIFN_DECL"_:
        compile_multifn_decl(ast);
        break;
      case "CLASS_DECL"_:
        compile_class_decl(ast);
        break;
      case "ENUM_DECL"_:
        compile_enum_decl(ast);
        break;
      case "TRAIT_DECL"_:
        compile_trait_decl(ast);
        break;
      case "BREAK"_:
      case "CONTINUE"_: {
        bool brk = ast.tag == "BREAK"_;
        if (loops_.empty())
          reject(ast, brk ? "break outside a loop" : "continue outside a loop");
        auto& lc = *resolve_loop_target(ast);
        // Every watermark below is the *target* loop's, so a labelled jump
        // out of a nest needs no extra teardown of its own: the wider
        // release range covers the loops it abandons on the way, and
        // release_down_to closes an inner for-in's iterator as it frees the
        // slot holding it. The target's own iterator sits below its
        // watermark and stays open — its exit path disposes it.
        // A break/continue jumps out mid-statement: the enclosing
        // statements' in-flight temps still hold values (interp frees them
        // as the signal unwinds the eval frames). Release nils them, which
        // both frees a heap temp and keeps a later generation of the slot
        // honest — a stale scalar left behind reads as a cell pointer once
        // the slot is reused as a loop variable's cell (CellNew releases
        // the previous generation blindly). Only this iteration's temps are
        // ours; an enclosing statement below the loop still needs its own.
        for (int32_t t : stmt_temps_)
          if (t >= lc.slot_watermark) emit(Op::Release, t);
        // Then every scope the jump abandons, from the body scope up.
        leave_scopes(lc.body_scope_index, lc.slot_watermark);
        if (brk && lc.broke_slot >= 0)
          emit(Op::LoadConst, lc.broke_slot, kconst_long(1));
        (brk ? lc.break_jumps : lc.continue_jumps).push_back(emit(Op::Jump));
        break;
      }
      case "RETURN"_: {
        if (!in_function_) reject(ast, "return outside a function");
        // The return value survives its statement's temp sweep in a
        // dedicated slot (the while-condition pattern), then every named
        // slot of the frame releases before the value leaves — a return
        // from any depth tears the whole frame scope stack down.
        int32_t rv = alloc_temp(ast);
        {
          size_t base = stmt_temps_.size();
          int32_t slot_base = next_slot_;
          if (!ast.nodes.empty())
            store_into(rv, compile_expr(*ast.nodes[0]), /*dst_is_fresh=*/true);
          else
            emit(Op::LoadConst, rv, kconst({TAG_NIL, 0}));
          sweep_temps(base, slot_base);
        }
        emit_return_type_check(rv);
        // In-flight temps of enclosing statements (a match subject held
        // across arms, a half-built array) still hold their +1s; the frame
        // is exiting, so release them here like break/continue do instead
        // of leaving them to the GC backstop. `rv` rides past.
        for (int32_t t : stmt_temps_)
          if (t != rv) emit(Op::Release, t);
        // Every scope of the frame, the frame's own last: its defers stand
        // on the fn.mark.
        leave_scopes(0, 0, frame_defer_mark_);
        emit(Op::Ret, rv);
        break;
      }
      case "DESTRUCTURE_ASSIGN"_:
      case "PLACE_ASSIGN"_:
        if (!compile_literal_destructure(ast)) compile_unread(ast);
        break;
      default:
        compile_unread(ast);  // expression statement; temps swept by the caller
        break;
    }
  }

  // A generator's suspension point. Closing a suspended generator is a
  // `return` at the point it is suspended at: the instruction's `b` register
  // is true on a closing resume, and what follows is the exit a `return`
  // written there compiles to — the temporaries in flight, every scope's
  // defers and bindings, the frame's last. One ladder for the three lanes,
  // and no unwinder in it.
  void emit_gen_suspend(const peg::Ast& at, Op op, int32_t src) {
    int32_t closing = alloc_temp(at);
    // Its place in the chunk's stack map (Chunk::gen_owned), counted from 1.
    emit(op, src, closing, ++gen_points_);
    size_t go_on = emit(Op::JumpIfFalse, closing);
    for (int32_t t : stmt_temps_)
      if (t != closing) emit(Op::Release, t);
    leave_scopes(0, 0, frame_defer_mark_);
    emit(Op::LoadConst, closing, kconst({TAG_NIL, 0}));
    emit(Op::Ret, closing);
    patch_to_here(go_on);
  }

  // The declared return type's check, at every exit the frame has: ahead of
  // the defers and the scope teardown, where the JIT emits it. No-op for a
  // function without one.
  void emit_return_type_check(int32_t rv) {
    if (ret_type_ < 0) return;
    if (ret_ctx_ < 0) ret_ctx_ = kconst_str("return value");
    std::vector<size_t> skip;
    emit_type_check_gate(ret_type_, rv, skip);
    emit(Op::ChkTypeAt, rv, ret_type_, ret_ctx_, ret_pos_slot_);
    for (size_t ix : skip) patch_to_here(ix);
  }

  // Frame-level defer mark (the JIT's fn.mark, gated on has_any_defer):
  // allocated and taken as the chunk's FIRST instruction, so the executor's
  // catch-all / the lowering's frame pad can trust the slot at any pc.
  void establish_frame_defer_mark(const peg::Ast& at, const FuncInfo& info) {
    establish_frame_defer_mark(at, info.has_any_defer);
  }
  void establish_frame_defer_mark(const peg::Ast& at, bool has_any_defer) {
    if (!has_any_defer) return;
    frame_defer_mark_ = alloc_slot(at, "(defer.mark)");
    chunk_.defer_mark_slot = frame_defer_mark_;
    emit(Op::DeferMark, frame_defer_mark_);
  }

  // Scope-entry pre-declaration of `fn name` dispatcher cells: every name a
  // MULTIFN_DECL in this statement list declares gets an owned cell holding
  // the unbound sentinel before any statement runs, so a closure built
  // earlier in the list captures a real cell (mutual recursion resolves)
  // and a read before the decl statement ran raises NameError through the
  // binding's lazy guard. One reused temp feeds every CellNew, so the only
  // lasting slots are the pinned cells themselves.
  // Every name a function literal inside this subtree closes over. The
  // analysis already computed each literal's free_vars, so this is just a
  // union over the nodes it keyed.
  void collect_literal_frees(const peg::Ast& node,
                             std::set<std::string>& out) const {
    if (auto it = analysis_.func_info.find(&node);
        it != analysis_.func_info.end()) {
      out.insert(it->second.free_vars.begin(), it->second.free_vars.end());
    }
    for (const auto& c : node.nodes) collect_literal_frees(*c, out);
  }

  // One name a statement list will declare, and how. `implicit` marks a bare
  // `x = v` site: that statement IS the declaration, so the write must fill
  // the cell rather than be checked against it.
  struct Decl {
    const peg::Ast* at;
    std::string name;
    bool is_mut;
    bool implicit;
  };
  using DeclList = std::vector<Decl>;

  static void add_decl(DeclList& decls, const peg::Ast* at, std::string name,
                       bool is_mut, bool implicit = false) {
    for (const auto& d : decls)
      if (d.name == name) return;  // overloads share the first decl's cell
    decls.push_back({at, std::move(name), is_mut, implicit});
  }

  // Mint one lazy binding per name and register it in the current scope,
  // shadowing whatever the name meant here. A read before the declaration
  // runs finds the sentinel and falls through to the shadowed binding (or to
  // the NameError); the declaration statement fills the binding it finds
  // rather than minting its own (predeclared_here).
  void predeclare_cells(const peg::Ast& ast, const DeclList& decls,
                        bool conditional = false) {
    if (decls.empty()) return;
    // What each name means until its declaration runs, captured before
    // any of the new bindings shadow it.
    std::vector<std::shared_ptr<Binding>> shadowed;
    std::vector<bool> shadowed_builtin;
    for (const auto& d : decls) {
      const Binding* prev = lookup_name(d.name);
      shadowed.push_back(prev ? std::make_shared<Binding>(*prev) : nullptr);
      shadowed_builtin.push_back(!prev && is_stdlib_global(d.name));
    }
    // At the REPL's top level the cell is the session's and already holds
    // whatever an earlier line put in the name, so a pre-declaration does not
    // blank it: until this line's declaration runs the name still means what
    // it meant, which is what the read guards below would have said anyway.
    if (repl_top()) {
      for (size_t k = 0; k < decls.size(); ++k) {
        Binding& b = bind_session(*decls[k].at, decls[k].name);
        b.is_mut = decls[k].is_mut;
        b.shadowed = shadowed[k];
        b.conditional = conditional;
      }
      return;
    }
    TempScope ts(*this);
    // A cell only where a closure can hold the name (a forward reference
    // always can: that is what pre-declared it). A conditional declaration
    // nobody captures takes a plain slot holding the same sentinel: the
    // reads keep their guard, and the lowering's mem2reg then sees the value
    // itself instead of a load from heap memory, so the tag it carries folds
    // like any local's.
    std::vector<int32_t> cslots;
    std::vector<bool> plain;
    for (const auto& d : decls) {
      bool cell = !conditional || info_->captured_locals.contains(d.name);
      cslots.push_back(cell ? alloc_cell_slot(*d.at, d.name)
                            : alloc_slot(*d.at, d.name));
      plain.push_back(!cell);
    }
    // A conditional binding's mutability is decided when a declaration runs,
    // so it needs a slot to say so in (Binding::mut_slot). Taken before the
    // shared temp below so it outlives the statement, like the cells.
    std::vector<int32_t> mslots;
    if (conditional)
      for (const auto& d : decls)
        mslots.push_back(alloc_slot(*d.at, "(" + d.name + ".decl_mut)"));
    int32_t tmp = -1;
    for (size_t k = 0; k < decls.size(); ++k) {
      if (plain[k]) {
        emit(Op::LoadConst, cslots[k], kconst({TAG_NO_SELF, 0}));
      } else {
        if (tmp < 0) tmp = alloc_temp(ast);
        emit(Op::LoadConst, tmp, kconst({TAG_NO_SELF, 0}));
        emit(Op::CellNew, cslots[k], tmp);  // nils tmp; reloaded per name
      }
      Binding b{decls[k].name, cslots[k], decls[k].is_mut,
                /*is_cell=*/!plain[k], /*lazy=*/true};
      b.shadowed = shadowed[k];
      b.shadowed_builtin = shadowed_builtin[k];
      b.conditional = conditional;
      b.awaits_implicit = decls[k].implicit;
      if (conditional) {
        b.mut_slot = mslots[k];
        emit(Op::LoadConst, b.mut_slot, kconst({TAG_BOOL, 0}));
      }
      tag_predeclaration(*decls[k].at, push_unnamed_binding(std::move(b)));
    }
  }

  // predeclare_cells for the declarations a statement may skip: the names
  // this scope already pre-declared conditionally keep the cell they have
  // (conditional_here). A forward reference's unfilled cell (a closure above
  // already holds it) is the variable the declaration fills, so it becomes
  // conditional itself rather than shadowed by a second; it comes first, as
  // the settled cell of a parameter or a loop variable of the same name may
  // sit beside it, which is what it shadows. Otherwise a name whose cell a
  // closure here already holds is that same variable, which the declaration
  // writes (captured_here), and any other binding here is shadowed.
  void predeclare_conditional_cells(const peg::Ast& ast,
                                    const DeclList& decls) {
    DeclList fresh;
    for (const auto& d : decls) {
      if (conditional_here(d.name)) continue;
      if (Binding* pre = predeclared_here(d.name); pre && !pre->session) {
        pre->conditional = true;
        pre->mut_slot = alloc_slot(*d.at, "(" + d.name + ".decl_mut)");
        emit(Op::LoadConst, pre->mut_slot, kconst({TAG_BOOL, 0}));
        continue;
      }
      if (captured_here(d.name)) continue;
      fresh.push_back(d);
    }
    predeclare_cells(ast, fresh, /*conditional=*/true);
  }

  // A declaration of `name` (a `let` / `mut` or a leaf of one) filling the
  // cell a pre-declaration minted for it. A conditional binding is shared by
  // every declaration of the name that may be skipped, so its mutability is
  // whatever the one that RAN said — recorded where a later write can read
  // it rather than in `is_mut`, which the last one compiled would otherwise
  // answer for all of them.
  void fill_predeclared(const peg::Ast& at, const peg::Ast& name, Binding& pre,
                        ExprResult v, bool is_mut) {
    note_declaration(name, pre);
    store_binding(at, pre, v);
    slot_rank_[pre.slot] = next_rank_++;  // released as declared here
    emit_session_decl_bind(pre, is_mut);
    if (pre.mut_slot >= 0)
      emit(Op::LoadConst, pre.mut_slot, kconst({TAG_BOOL, is_mut}));
    else
      pre.is_mut = is_mut;
    settle_predeclared(pre);
  }

  // A declaration filling a pre-declared cell settles the binding — unless
  // the pre-declaration was a conditional one, which stays lazy forever.
  static void settle_predeclared(Binding& pre) {
    if (pre.conditional) return;
    pre.lazy = false;
    unshadow(pre);
  }

  // The name stops meaning what it shadowed, whether or not its own cell is
  // filled yet. A conditional pre-declaration keeps what it shadows.
  static void unshadow(Binding& b) {
    if (b.conditional) return;
    b.shadowed.reset();
    b.shadowed_builtin = false;
  }

  // What `node` declares where it may not run (resolve::walk_declaring_sites
  // names where that is). None of those places opens a scope, so whether the
  // declaration ran is a run-time fact, and the names take a conditional
  // pre-declaration (predeclare_conditional_cells): a closure built after it
  // captures a cell that exists either way, and a read the skipped
  // declaration never bound finds the sentinel. A scope of its own keeps what
  // it declares, and a function body runs elsewhere; a `while` condition, a
  // `match` subject and a `for` iterable, compiled outside their bodies, are
  // hoisted by compile_while, compile_match and compile_for themselves, and
  // a guard by compile_arm_head in its arm. A `fn`, a class and an enum
  // are statements, which only a scope of its own holds.
  struct ConditionalDecls {
    Compiler& c;
    DeclList& decls;
    void site(const peg::Ast& node, bool conditional) {
      using namespace peg::udl;
      if (!conditional) return;
      // A destructuring's leaves are anchored at the statement
      // (compile_destructure_assign's own reading of the node). A bare write
      // declares only where nothing already answers the name.
      bool whole = node.tag == "DESTRUCTURE_ASSIGN"_;
      culebra::for_each_site_declaration(
          node, [&](const peg::Ast& id, bool is_mut, bool implicit) {
            auto name = std::string(id.token);
            if (!implicit || c.declares_implicitly(name))
              add_decl(decls, whole ? &node : &id, std::move(name), is_mut,
                       implicit);
          });
    }
    void scope(const peg::Ast&) {}
  };
  void collect_conditional_decls(const peg::Ast& node, DeclList& decls,
                                 bool conditional) {
    ConditionalDecls v{*this, decls};
    culebra::resolve::walk_declaring_sites(node, conditional, v);
  }

  // The same over a whole statement list, for its forward references: a
  // `while` condition's, a `match` subject's and a `for` iterable's too,
  // which compile_while, compile_match and compile_for pre-declare at the
  // statement around them.
  struct ListConditionalDecls : ConditionalDecls {
    void scope(const peg::Ast& node) {
      using namespace peg::udl;
      const peg::Ast* hoisted = nullptr;
      if (node.tag == "WHILE"_) {
        auto wv = culebra::view_while(node);
        if (!wv.init) hoisted = wv.cond;
      } else if (node.tag == "FOR"_) {
        hoisted = culebra::view_for(node).iter;
      } else if (node.tag == "MATCH"_) {
        auto mv = culebra::view_match(node);
        if (!mv.init) hoisted = mv.subject;
      }
      if (hoisted) culebra::resolve::walk_declaring_sites(*hoisted, false, *this);
    }
  };

  // What the tests of an `if` / `?:` / `cond` declare: each one past the
  // first may not run.
  void collect_test_decls(const peg::Ast& node, DeclList& decls,
                          bool conditional) {
    ConditionalDecls v{*this, decls};
    culebra::resolve::walk_test_declaring_sites(node, conditional, v);
  }

  // At the head of a statement (or of an expression that is a scope of its
  // own), the cells for what it declares where it may not run.
  void predeclare_conditional_decls(const peg::Ast& ast) {
    DeclList decls;
    collect_conditional_decls(ast, decls, /*conditional=*/false);
    predeclare_conditional_cells(ast, decls);
  }

  void predeclare_forward_refs(const peg::Ast& ast) {
    using namespace peg::udl;
    // `fn name` always pre-declares (its dispatcher cell is how self- and
    // mutual recursion resolve); every other declaration only when a
    // nested closure in this list captures the name.
    DeclList decls;
    auto add = [&](const peg::Ast* at, std::string name, bool is_mut,
                   bool implicit = false) {
      add_decl(decls, at, std::move(name), is_mut, implicit);
    };
    // `referenced` grows with the free vars of every function literal
    // already passed, so a declaration is pre-declared only when its name
    // is genuinely referred to ahead of it. Widening it to every captured
    // local would move the cell's slot — and with it the release ladder's
    // position — ahead of locals declared earlier, reordering their drops.
    std::set<std::string> referenced;
    // How many `fn name` declarations this list has per name — the count,
    // not the set, since one is the interesting number (Scope::sole_multifn).
    // A decorated declaration counts too: it binds what its decorators
    // returned, so a name that has one is not a plain dispatcher.
    std::map<std::string, int> multifn_count;
    auto handle = [&](const peg::Ast& node) {
      std::set<std::string> here;
      collect_literal_frees(node, here);
      auto forward_ref = [&](const std::string& name) {
        return referenced.contains(name) || here.contains(name);
      };
      // A declaration the statement may skip is a forward reference too when
      // a closure ahead holds its name: the closure takes the cell made here,
      // which the declaration's own pre-declaration then makes conditional
      // (predeclare_conditional_cells), rather than whatever the name meant
      // before.
      DeclList skippable;
      ListConditionalDecls v{{*this, skippable}};
      culebra::resolve::walk_declaring_sites(node, false, v);
      for (auto& d : skippable)
        if (info_->captured_locals.contains(d.name) && forward_ref(d.name))
          add(d.at, std::move(d.name), d.is_mut, d.implicit);
      if (node.tag == "MULTIFN_DECL"_ || node.tag == "CLASS_DECL"_ ||
          node.tag == "ENUM_DECL"_) {
        size_t i = 0;
        while (i < node.nodes.size() && node.nodes[i]->tag == "DECORATOR"_) i++;
        auto name = std::string(
            culebra::parse_generic_head(node.nodes[i]->token).outer);
        // `fn name` always pre-declares: its dispatcher cell is how self-
        // and mutual recursion resolve, and a dispatcher has no drop.
        if (node.tag == "MULTIFN_DECL"_) multifn_count[name]++;
        if (node.tag == "MULTIFN_DECL"_ ||
            (info_->captured_locals.contains(name) && forward_ref(name))) {
          add(node.nodes[i].get(), std::move(name), /*is_mut=*/false);
        }
        referenced.insert(here.begin(), here.end());
        return;
      }
      if (node.tag != "ASSIGNMENT"_) {
        referenced.insert(here.begin(), here.end());
        return;
      }
      auto av = culebra::view_assignment(node);
      const auto* target =
          av.compound ? nullptr : culebra::assign_name_target(node, av);
      if (target) {
        auto name = std::string(target->token);
        // A bare `x = ...` declares only where nothing named `x` is in
        // scope; otherwise the statement reassigns, and pre-declaring
        // here would shadow what it means to write.
        bool implicit = !av.is_let && !av.is_mut;
        if (!culebra::is_sink_name(name) &&
            info_->captured_locals.contains(name) && forward_ref(name) &&
            (!implicit || !lookup_name(name))) {
          add(target, std::move(name), av.is_mut, implicit);
        }
      }
      referenced.insert(here.begin(), here.end());
    };
    if (ast.tag == "STATEMENTS"_) {
      // One level of list nesting, like the JIT's pre-pass: a `{ ... }`
      // block statement carries its list one child down.
      for (const auto& n : ast.nodes) {
        if (n->tag == "STATEMENTS"_) {
          for (const auto& inner : n->nodes) handle(*inner);
        } else {
          handle(*n);
        }
      }
    } else {
      handle(ast);
    }
    for (const auto& [name, n] : multifn_count)
      if (n == 1) scopes_.back().sole_multifn.insert(name);
    predeclare_cells(ast, decls);
  }

  // `fn name(params) { body }` — a free named-function declaration. The
  // slice registers arity-dispatch overloads through the same runtime
  // multimethod registry the JIT uses (multifn_register_and_install):
  // same-scope overloads merge into one dispatcher, a nested-scope decl —
  // or another activation of this one — gets its own, a same-arity re-decl
  // replaces its table entry, and DispatchError kind/message/position come
  // from the shared dispatcher thunk. Installing stores the dispatcher
  // into the cell predeclare_forward_refs created, flipping it from the
  // unbound sentinel.
  void compile_multifn_decl(const peg::Ast& ast) {
    using namespace peg::udl;
    size_t dec_end = 0;
    while (dec_end < ast.nodes.size() &&
           ast.nodes[dec_end]->tag == "DECORATOR"_)
      dec_end++;
    auto head = culebra::parse_generic_head(ast.nodes[dec_end]->token);
    // `fn id<T>(x: T)`: the name is the outer half — the type parameters are
    // erased everywhere but the annotations they lower (FnAnalysis::
    // type_params), so two arities of `id` still overload.
    auto name = std::string(head.outer);
    MemberOpts mo;
    mo.plain = true;
    // At the REPL the session IS the enclosing scope: a `fn f(a)` line
    // appends to the dispatcher an earlier `fn f()` installed, so the name
    // is not the sole declaration of its dispatcher however this line reads.
    // Settled before the body compiles, because the body's own recursive
    // calls stand on the same answer (compile_fn_chunk's own-name block).
    Binding* b = lookup_name_mut(name);
    bool session_overload =
        b && b->session && repl_session().value(name).tag == TAG_FUNC;
    // Nor is one that appends to a dispatcher this scope already declared,
    // which the list's count did not see when a transform expanded one
    // statement into a list of its own (the first one's grant is struck by
    // the store_cell below, like any re-declaration's).
    mo.sole_multifn = scopes_.back().sole_multifn.contains(name) &&
                      !scopes_.back().multifn_decls.contains(name) &&
                      !session_overload;
    if (dec_end > 0) {
      // A decorated declaration binds what the decorators return, so it
      // never reaches the multimethod registry: the name holds the
      // outermost wrapper, and the innermost decorator is applied first.
      compile_decorated_fn(ast, dec_end, name, mo);
      return;
    }
    int32_t idx = compile_fn_chunk(ast, ast.nodes[1].get(),
                                   *ast.nodes.back(), mo);
    // An effect fn's maker is named as the effect fn (Chunk::multifn_name).
    const auto& fn_from = analysis_.func_info.at(&ast).fn_from;
    prog_.chunks[idx].multifn_name = fn_from.empty() ? name : fn_from;
    int32_t cls = alloc_temp(ast);
    emit(Op::MakeClosure, cls, idx);
    if (!b || !b->is_cell)
      reject(ast, culebra::format("fn '{}' declared here", name));
    // A same-scope overload appends to the dispatcher the binding already
    // holds (the binding's scope is the current one — predeclare ran at its
    // entry); the first decl passes none and mints a fresh one. The session
    // overload above is that same append one REPL line later (probed); the
    // registry sorts out a value that is not one of its dispatchers, so the
    // test is only that the name holds a function at all.
    int32_t into = -1;
    if (scopes_.back().multifn_decls.contains(name) || session_overload) {
      into = alloc_temp(ast);
      emit(Op::CellGet, into, b->slot);
    }
    scopes_.back().multifn_decls.insert(name);
    int32_t t = alloc_temp(ast);
    emit(Op::MultifnReg, t, cls, into, idx);
    forget_temp(cls);  // the registry absorbed the body's +1 (reg is nil)
    store_cell(ast, b->slot, {t, true});
    note_declaration(*ast.nodes[dec_end], *b);
    emit_session_decl_bind(*b, /*is_mut=*/false);
    // The name now reads as a dispatcher over exactly one untyped overload,
    // and will for as long as the binding lives — nothing else can append
    // to its table, and store_cell above already struck whatever an earlier
    // declaration of the same name had resolved.
    if (mo.sole_multifn) grant_mono_chunk(*b, idx);
  }

  // Feed `val` through the declaration's decorators, innermost first: the one
  // nearest the declaration sees the raw value, and each above wraps what the
  // one below returned — `@a @b fn f` is `a(b(f))`, so the expressions
  // themselves evaluate top-down first, as that call's callees would.
  // `@packable`, `@value` and `@derive(...)` are compiler directives, not
  // callable, and are the reason the first loop skips an entry. Returns the slot
  // holding the outermost result (+1).
  int32_t apply_decorators(const peg::Ast& ast, size_t dec_end, int32_t val) {
    std::vector<std::pair<const peg::Ast*, int32_t>> callees;
    for (size_t i = 0; i < dec_end; ++i) {
      const auto& dec = *ast.nodes[i];
      if (culebra::is_compile_time_decorator(dec)) continue;
      callees.emplace_back(dec.nodes[0].get(), compile_expr(*dec.nodes[0]).slot);
    }
    for (auto it = callees.rbegin(); it != callees.rend(); ++it) {
      int32_t arg = alloc_temp(ast);  // the one-argument run
      store_into(arg, {val, true}, /*dst_is_fresh=*/true);
      int32_t out = alloc_temp(ast);
      StampGuard pos(*this, *it->first);
      emit(Op::Call, out, it->second, arg, 1);
      val = out;
    }
    return val;
  }

  // `@dec fn name(...) {…}` — the declaration binds the decorator's result.
  void compile_decorated_fn(const peg::Ast& ast, size_t dec_end,
                            const std::string& name, MemberOpts mo) {
    int32_t idx = compile_fn_chunk(ast, ast.nodes[dec_end + 1].get(),
                                   *ast.nodes.back(), mo);
    // The declaration's own name, as the undecorated path sets it: what the
    // decorator receives is still `fn <name>`, and a decorator that dispatches
    // on `f.name` is the ordinary reason to have written one.
    prog_.chunks[idx].multifn_name = name;
    int32_t val = alloc_temp(ast);
    emit(Op::MakeClosure, val, idx);
    val = apply_decorators(ast, dec_end, val);
    Binding* b = lookup_name_mut(name);
    if (!b || !b->is_cell)
      reject(ast, culebra::format("fn '{}' declared here", name));
    note_declaration(*ast.nodes[dec_end], *b);
    store_cell(ast, b->slot, {val, true});
    emit_session_decl_bind(*b, /*is_mut=*/false);
  }

  // Group same-named class members, in first-appearance order: each entry
  // lists the positions that share one name. A name declared once keeps its
  // bare closure (no dispatcher, no overhead), the rest merge.
  static std::vector<std::vector<size_t>> group_overloads(
      const std::vector<std::string>& names) {
    std::vector<std::vector<size_t>> groups;
    std::vector<std::string> seen;
    for (size_t i = 0; i < names.size(); i++) {
      auto it = std::find(seen.begin(), seen.end(), names[i]);
      if (it == seen.end()) {
        seen.push_back(names[i]);
        groups.push_back({i});
      } else {
        groups[static_cast<size_t>(it - seen.begin())].push_back(i);
      }
    }
    return groups;
  }

  static std::vector<std::string> grouped_names(
      const std::vector<std::vector<size_t>>& groups,
      const std::vector<std::string>& names) {
    std::vector<std::string> out;
    out.reserve(groups.size());
    for (const auto& g : groups) out.push_back(names[g.front()]);
    return out;
  }

  // The well-known contract's error for `name`, at the member that breaks it
  // (a class method or a trait default, by its name's position).
  void emit_wk_err(const peg::Ast& member, std::string_view name, size_t line,
                   size_t col) {
    StampGuard pos(*this, member);
    stamp_at(line, col);
    emit(Op::SetOpPos);
    emit(Op::WkErr, kconst_str(name));
  }

  // Materialize one member name into `dst`: a lone closure, or — for an
  // overload set — the dispatcher its arms register into. Each arm's body
  // rides a scratch temp the registry empties, and every append after the
  // first hands back a duplicate +1 to the same dispatcher, so that one
  // rides a temp too; `dst` is the single reference that outlives the
  // statement.
  void emit_member_closure(int32_t dst, const std::vector<size_t>& arms,
                           const std::vector<const peg::Ast*>& asts,
                           const std::vector<int32_t>& chunks) {
    // Getter-ness rides the chunk (Chunk::is_getter), so MakeClosure alone
    // says it. An overloaded getter still loses the bare-read invoke: the
    // dispatcher that replaces its arms is a closure of its own, and not one
    // of them.
    if (arms.size() == 1) {
      emit(Op::MakeClosure, dst, chunks[arms.front()]);
      return;
    }
    int32_t into = -1;
    for (size_t k = 0; k < arms.size(); k++) {
      TempScope ats(*this);
      int32_t body = alloc_temp(*asts[arms[k]]);
      emit(Op::MakeClosure, body, chunks[arms[k]]);
      int32_t out = k == 0 ? dst : alloc_temp(*asts[arms[k]]);
      emit(Op::MultifnReg, out, body, into, chunks[arms[k]]);
      forget_temp(body);  // the registry absorbed the body's +1 (reg is nil)
      into = dst;
    }
  }

  // `class Name { new(...) {...}  m(...) {...}  get g() {...}
  //               static f(...) {...}  static K = e  x = e  y: T = e }`.
  // The runtime shape is the JIT's: one shared meta Object holding the
  // instance methods (getters among them, whose own closures say so, so a
  // bare read invokes them), instances delegating to it through `proto`, and
  // a class namespace Object carrying `new` plus the statics, marked so
  // `C(args)` reaches the constructor. Field initializers become a synthetic thunk the `new` body
  // runs after its parameters bound. Same-named members with distinct
  // signatures merge into one dispatcher through the runtime multimethod
  // registry, exactly as a free `fn name` overload set does.
  // The declaration cell a class or enum name binds through before its body
  // compiles: fill the cell an earlier forward reference already minted (so
  // both readers see the same value), bind in the session at the REPL's top
  // level, or mint a fresh cell. The name means this declaration from here
  // on, but the cell holds the unbound sentinel until the finished value
  // lands, and the declaration runs user code before that (a static value, a
  // decorator): the binding stays lazy, so whatever reads the name in
  // between asks the sentinel, and store_decl_cell settles it. (The
  // session's cell keeps what an earlier REPL line bound, so a
  // redeclaration there reads the previous value until then.)
  Binding& bind_decl_cell(const peg::Ast& ast, const std::string& name) {
    const peg::Ast& head = *ast.nodes[culebra::first_non_decorator_index(ast)];
    if (Binding* pre = predeclared_here(name)) {
      note_declaration(head, *pre);
      slot_rank_[pre->slot] = next_rank_++;
      unshadow(*pre);
      return *pre;
    }
    if (repl_top()) {
      Binding& sb = bind_session(ast, name);
      note_declaration(head, sb);
      unshadow(sb);
      return sb;
    }
    int32_t slot = alloc_cell_slot(ast, name);
    {
      TempScope ts(*this);
      int32_t t = alloc_temp(ast);
      emit(Op::LoadConst, t, kconst({TAG_NO_SELF, 0}));
      emit(Op::CellNew, slot, t);
    }
    return push_binding(head, {name, slot, /*is_mut=*/false, /*is_cell=*/true,
                               /*lazy=*/true});
  }

  // The declaration's value lands in the cell bind_decl_cell bound, and the
  // name reads as it from here on.
  void store_decl_cell(const peg::Ast& ast, Binding& decl, int32_t val) {
    store_cell(ast, decl.slot, {val, true});
    settle_predeclared(decl);
    emit_session_decl_bind(decl, /*is_mut=*/false);
  }

  // What each type NAME promises for this compile, registered over every
  // declaration the analysis met before any reader compiles, so the answer
  // does not turn on which declaration is compiled first. An annotation is
  // checked by name at run time (§14), and everything that carries the name
  // passes: a name answers for the fields every class of it declares alike
  // (culebra::register_class_fields), and for none where an enum, a variant
  // or a trait carries it too.
  //
  // The stdlib's types reach every lane the same way or not at all. Its
  // `@value` classes are registered from their declarations, which every
  // lane parses (parse_baked_value_decls). Its other types are known by name
  // only (culebra::is_stdlib_type_name), since a lane that calls a module's
  // baked entry reads no declaration of them: a program's class of such a
  // name, of an error kind's (culebra::is_error_kind_name: a classless
  // Object carrying the kind answers to it too), or of a primitive type's,
  // promises nothing through the name.
  static void settle_class_names(FnAnalysis& analysis) {
    static const culebra::ClassFields none;
    for (const auto& [cls, fields] : analysis.class_fields) {
      const bool is_value = culebra::is_value_class_decl(*cls);
      const bool library = culebra::is_library_path(cls->path);
      if (library && !is_value) continue;
      auto name = culebra::type_decl_name(*cls);
      culebra::register_class_fields(name, fields);
      if (library) continue;
      if (culebra::is_stdlib_type_name(name) ||
          culebra::is_error_kind_name(name) || _culebra_type_tags(name))
        culebra::register_class_fields(name, none);
    }
    culebra::TypeNames others;
    for (const peg::Ast* decl : analysis.enum_trait_decls)
      if (!culebra::is_library_path(decl->path))
        culebra::add_type_decl_names(*decl, others);
    for (const auto& name : others) culebra::register_class_fields(name, none);
  }

  // A `@value` class's compile-time registration: its layout, by its
  // declaration (FnAnalysis::value_layouts). Refused for a class with no
  // declared field (nothing to lay out) or with a field initializer — an
  // initializer is evaluated by the field-init thunk, which is a culebra
  // frame, and a frame is what unboxing is here to remove. Absent simply
  // means "compile the ordinary way", so every refusal here is safe by
  // construction. `stdlib`: the class belongs to a stdlib module, whose name
  // no binding carries, so it is also entered under its name
  // (FnAnalysis::stdlib_value_classes).
  static void register_value_class_layout(
      const peg::Ast& ast, const std::string& class_name,
      const std::vector<const peg::Ast*>& fields, FnAnalysis& analysis,
      bool stdlib) {
    FnAnalysis::FlatLayout flat;
    bool eligible = !fields.empty();
    auto type_params = culebra::class_type_params(ast);
    for (const auto* f : fields) {
      auto mv = culebra::view_method(*f);
      auto type = culebra::value_field_annotation(mv.type_annotation, type_params);
      if (mv.value || !culebra::is_flat_value_field_type(type)) {
        eligible = false;
        break;
      }
      flat.fields.emplace_back(mv.name);
      flat.types.push_back(
          static_cast<uint8_t>(culebra::field_type_for_annotation(type)));
    }
    if (!eligible) return;
    analysis.value_layouts.insert_or_assign(&ast, std::move(flat));
    if (stdlib)
      analysis.stdlib_value_classes.insert_or_assign(class_name, &ast);
  }

  // Walk a parsed stdlib module for `@value` class declarations and register
  // each exactly as compiling it would (register_value_class_layout above):
  // the decl-only twin of compile_class_decl, for a lane that calls a baked
  // entry and so never compiles the module's source
  // (parse_baked_value_decls, stdlib_preamble.h). Validity checks are
  // skipped — the same source already compiled when the entry was baked.
  static void register_stdlib_value_decls(const peg::Ast& ast,
                                          FnAnalysis& analysis) {
    using namespace peg::udl;
    if (ast.tag == "CLASS_DECL"_ && culebra::is_value_class_decl(ast)) {
      // Its name is a value's already (culebra::is_stdlib_value_class_name).
      auto class_name = std::string(culebra::type_decl_name(ast));
      // The same field list compile_class_decl lays the class out from.
      // (Its field types reach the name through settle_class_names, as the
      // compiled lane's do.)
      auto fields = culebra::collect_instance_fields(
          ast, culebra::first_non_decorator_index(ast) + 1);
      register_value_class_layout(ast, class_name, fields, analysis,
                                  /*stdlib=*/true);
    }
    for (const auto& n : ast.nodes)
      register_stdlib_value_decls(*n, analysis);
  }

  void compile_class_decl(const peg::Ast& ast) {
    using namespace peg::udl;
    size_t dec_end = 0;
    while (dec_end < ast.nodes.size() &&
           ast.nodes[dec_end]->tag == "DECORATOR"_)
      dec_end++;
    // `@derive(...)`, `@packable` and `@value` are compiler-recognized
    // directives, not callable decorators — apply_decorators skips them; every
    // other one is called on the finished class value below.
    bool is_packable = false;
    bool is_value = false;
    for (size_t i = 0; i < dec_end; i++) {
      if (culebra::is_packable_decorator(*ast.nodes[i])) is_packable = true;
      if (culebra::is_value_decorator(*ast.nodes[i])) is_value = true;
    }
    auto class_name = std::string(culebra::type_decl_name(ast));
    // The one clause of the `@value` contract that is about the decorators
    // rather than a member; the per-member half is require_value_member,
    // called from the collection loop below. lint reports both pre-eval.
    if (is_value && is_packable)
      throw culebra::CulebraError("SyntaxError",
                                  culebra::value_packable_message(class_name));

    // Names may repeat: same-named members with distinct signatures are an
    // overload set (lint has already rejected two identical signatures, so
    // within the slice — where a typed parameter is itself rejected — the
    // arms always differ in arity).
    std::vector<const peg::Ast*> new_asts;
    std::vector<std::string> method_names;
    std::vector<const peg::Ast*> method_asts;
    std::vector<std::string> static_names;
    std::vector<const peg::Ast*> static_asts;
    std::vector<const peg::Ast*> static_fields;
    // The instance fields in declaration order: the body's, and the ones the
    // `new` overloads' field parameters declare (collect_instance_fields).
    // The shared per-field checks run over that one list: a @packable field
    // carries the type its bytes are laid out from, a @value field holds a
    // value (lint reports both first; this is the same safety net the other
    // backends keep).
    auto fields = culebra::collect_instance_fields(ast, dec_end + 1);
    // The names a `@value` field reads against: its module's own types, as
    // lint holds it to. A stdlib module's class is held to none: a lane that
    // calls its baked entry never compiles it at all.
    static const culebra::DeclaredTypeNames no_names;
    const culebra::DeclaredTypeNames& declared =
        is_value && !library_ && module_root_
            ? analysis_.declared_types(*module_root_)
            : no_names;
    // Declared (name, type) pairs in field order — the @packable layout spec.
    std::vector<std::pair<std::string, std::string>> packable_fields;
    auto type_params = culebra::class_type_params(ast);
    for (const auto* f : fields) {
      auto mv = culebra::view_method(*f);
      if (is_packable && mv.is_field)
        culebra::require_typed_packable_field(mv, class_name);
      if (is_value)
        culebra::require_value_member(mv, class_name, declared, type_params);
      if (is_packable && mv.is_typed_field)
        packable_fields.emplace_back(mv.name, mv.type_annotation);
    }
    for (size_t i = dec_end + 1; i < ast.nodes.size(); i++) {
      const auto& m = *ast.nodes[i];
      auto mv = culebra::view_method(m);
      // A getter takes no parameters (and is a method, not a field form).
      if (mv.is_getter) culebra::require_getter_no_params(mv, class_name);
      if (mv.instance_field()) continue;
      if (mv.is_field) {
        culebra::require_static_field_value(mv, class_name);
        static_fields.push_back(&m);
        continue;
      }
      if (is_value)
        culebra::require_value_member(mv, class_name, declared, type_params);
      if (mv.is_static) {
        static_names.emplace_back(mv.name);
        static_asts.push_back(&m);
        continue;
      }
      if (mv.name == "new") {
        new_asts.push_back(&m);
        continue;
      }
      method_names.emplace_back(mv.name);
      method_asts.push_back(&m);
    }
    // The clause the per-member scan cannot answer on its own: a member that
    // writes `self.<undeclared>` gives one instance a field its siblings
    // lack, which is the fixed shape the contract is for. Needs the whole
    // field set, so it runs after the loop — lint reports it in the same
    // place, from the same scan.
    if (is_value) {
      std::set<std::string, std::less<>> declared;
      for (const auto* f : fields)
        declared.emplace(culebra::view_method(*f).name);
      auto writes = culebra::find_value_self_writes_in_members(
          ast, dec_end + 1, declared);
      if (!writes.empty())
        throw culebra::CulebraError(
            "SyntaxError",
            culebra::value_undeclared_self_write_message(class_name,
                                                         writes.front().field),
            static_cast<long>(writes.front().line),
            static_cast<long>(writes.front().col));
    }
    // What this class's own members may assume about `self` (verified at
    // each read, since a method value can be moved onto a foreign object):
    // this declaration's fields, whatever else carries its name.
    const culebra::ClassFields& own = analysis_.class_fields.at(&ast);
    const culebra::ClassFieldTypes* own_fields = &own.types;
    const culebra::ClassFieldClasses* own_field_classes = &own.classes;
    // The class joins the registry only once its own members have passed, and
    // after the scan above rather than before it, so a field naming the class
    // being declared is still refused — a value cannot contain itself. A
    // stdlib class answers by name instead (culebra::is_stdlib_value_class_name),
    // the same on a lane that never compiles it.
    if (is_value && !library_) culebra::register_value_class(class_name);
    // And, when its shape allows it, the layout an unboxed construction lays
    // the instance out as: one slot per declared field, in declaration order.
    if (is_value)
      register_value_class_layout(ast, class_name, fields, analysis_,
                                  /*stdlib=*/library_);
    const peg::Ast* new_ast = new_asts.empty() ? nullptr : new_asts.front();
    // Resolve `@derive(...)` into the (method name, runtime kind) pairs to
    // append to the meta, after the members so a name the class declares
    // itself wins (collect_class_members' user_defined rule). An unknown
    // trait name is lint's, reported before anything runs; the throw here is
    // the same safety net the other backends keep.
    std::vector<std::pair<std::string, int>> derive_methods;
    auto declares = [&](std::string_view n) {
      return std::find(method_names.begin(), method_names.end(), n) !=
             method_names.end();
    };
    auto derives = [&](std::string_view n) {
      return std::any_of(derive_methods.begin(), derive_methods.end(),
                         [&](const auto& d) { return d.first == n; });
    };
    for (size_t i = 0; i < dec_end; i++) {
      for (auto trait : culebra::view_derive(*ast.nodes[i])) {
        auto dm = culebra::derive_method_for(trait);
        if (!declares(dm.name))
          derive_methods.emplace_back(std::string(dm.name), dm.kind);
      }
    }
    // A value compares by its fields, not by identity, so `@value` implies
    // the Eq the user would otherwise write out: @derive(Eq, Hash)'s methods,
    // which make it a key matched by its fields while `==` compares it by
    // structure. Writing an equality of your own opts out of both.
    if (is_value && !declares("eq") && !declares("__eq__")) {
      if (!derives("eq")) derive_methods.emplace_back("eq", 0);
      if (!declares("hash") && !derives("hash"))
        derive_methods.emplace_back("hash", 1);
    }
    // The class name binds before any body compiles: a method that says
    // `Name.new(...)` captures this cell, which the finished class value
    // lands in below (the JIT's pre-allocated class slot). When a closure
    // earlier in the statement list already forward-referenced the name,
    // predeclare_forward_refs minted that cell — fill it rather than mint
    // a second one, so both readers see the same class.
    Binding& decl = bind_decl_cell(ast, class_name);
    // `Name.new(...)` reaches one chunk, and the compiler can say which —
    // unless an overload set makes the constructor a dispatcher, or a
    // decorator that is not a compile-time one is free to hand back
    // something that is not this class (is_compile_time_decorator, the same
    // predicate apply_decorators skips on). Reserved before the methods
    // compile so a method constructing
    // its own class resolves too, which is where the constructions in a
    // `@value` operator live.
    int32_t ctor_chunk_idx = -1;
    if (new_asts.size() < 2 && culebra::decorators_all_compile_time(ast)) {
      ctor_chunk_idx = static_cast<int32_t>(prog_.chunks.size());
      prog_.chunks.emplace_back();
      // The name answers for the class only where this declaration is its
      // scope's one writer of it: a `fn Name` or a `let Name` beside the
      // class writes the same cell, before it or after, and what a read of
      // the name finds is then a run-time question. (A member asks its
      // receiver rather than the name, and keeps the chunk either way.)
      if (analysis_.sole_class_decls.contains(&ast))
        grant_known_ctor(decl, ctor_chunk_idx);
      // The same grant carries the declaration itself when the class can be
      // laid out as its fields, which is what an inlined construction reads
      // the member bodies from. Only where the grant took: a refused
      // constructor is a name whose value can move, and unboxing it would
      // rest on the same answer the refusal just withheld.
      if (decl.known.ctor >= 0 && analysis_.value_layouts.contains(&ast))
        decl.known.value_class = &ast;
    }

    TempScope ts(*this);
    // Static field values evaluate here, at the declaration, in the
    // enclosing scope (the JIT's static_field_vals) — the only user code a
    // class declaration runs, so it stays ahead of the closure building,
    // which keeps the method run below contiguous. Each is a scope of its
    // own.
    std::vector<int32_t> static_field_vals;
    {
      // A static field is the class's code, value and annotation alike: it
      // names the class's Generic parameters with every enclosing one.
      TypeParamsIn tps(*this, analysis_.type_params_in(ast));
      for (auto* m : static_fields) {
        auto mv = culebra::view_method(*m);
        int32_t dst = alloc_temp(*m);
        compile_scoped_expr_into(*mv.value, dst);
        if (!mv.type_annotation.empty()) {
          StampGuard pos(*this, *m);
          emit_type_check(lower_annotation(mv.type_annotation), dst,
                          culebra::format("static field '{}'", mv.name));
        }
        static_field_vals.push_back(dst);
      }
    }
    std::vector<int32_t> method_chunks;
    for (auto* m : method_asts) {
      auto mv = culebra::view_method(*m);
      method_chunks.push_back(
          compile_fn_chunk(*m, mv.params, **mv.body,
                           {.receiver = true,
                            .owner_ctor_chunk = ctor_chunk_idx,
                            .owner_fields = own_fields,
                            .owner_field_classes = own_field_classes}));
      auto& ch = prog_.chunks[method_chunks.back()];
      ch.multifn_name = std::string(mv.name);
      if (mv.is_getter) ch.is_getter = true;
    }
    std::vector<int32_t> static_chunks;
    for (auto* m : static_asts) {
      auto mv = culebra::view_method(*m);
      // A static body is a receiver frame too: `S.f()` binds the class
      // object as its `self`, which is what the interp's namespace call
      // does (probed — a detached `let f = S.f` keeps that receiver).
      static_chunks.push_back(
          compile_fn_chunk(*m, mv.params, **mv.body, {.receiver = true}));
      prog_.chunks[static_chunks.back()].multifn_name = std::string(mv.name);
    }
    // The field-init thunk is compiled — and bound under its hidden name —
    // before the `new` body, whose capture list fn_analysis already points
    // at it. A `new` body that reaches it pays a culebra frame per
    // construction, so it has to earn that: an initializer expression has to
    // be evaluated somewhere, and a plain `x: Float` does not. (A class with
    // no `new` body needs the thunk regardless — build_class_instance
    // invokes it, there being nothing else to do the stores.) fn_analysis
    // decides the hidden capture on this same question; keep the two
    // answers together.
    const bool fields_need_a_thunk =
        std::any_of(fields.begin(), fields.end(), [](const peg::Ast* f) {
          return culebra::view_method(*f).value != nullptr;
        });
    // The field parameters each `new` declares, against the fields: lint
    // reports the same violations pre-eval; this is the compile-time
    // safety net, thrown at the first. The union of their fields, in
    // declaration order, is the thunk's parameter list.
    auto declared_fields = culebra::declared_instance_fields(fields);
    for (const auto* m : new_asts)
      culebra::check_field_params(
          *culebra::view_method(*m).params, declared_fields, class_name,
          [](std::string msg, size_t line, size_t col) {
            throw culebra::CulebraError("SyntaxError", std::move(msg),
                                        static_cast<long>(line),
                                        static_cast<long>(col));
          });
    auto field_params = culebra::field_param_names(new_asts, fields);
    int32_t finit_slot = -1;
    if (!fields.empty() && (fields_need_a_thunk || !new_ast)) {
      int32_t idx = compile_fn_chunk(ast, /*params=*/nullptr, ast,
                                     {.receiver = true,
                                      .thunk_fields = &fields,
                                      .fields_packable = is_packable,
                                      .fields_value_params =
                                          is_value ? &type_params : nullptr,
                                      .thunk_params = &field_params});
      int32_t t = alloc_temp(ast);
      emit(Op::MakeClosure, t, idx);
      finit_slot = alloc_cell_slot(ast, "(field.init)");
      emit(Op::CellNew, finit_slot, owned_src(ast, {t, true}));
      if (new_ast) {
        push_unnamed_binding(
            {culebra::field_init_slot_name(ast), finit_slot,
             /*is_mut=*/false, /*is_cell=*/true});
      }
    }
    std::vector<int32_t> body_chunks;
    for (auto* m : new_asts) {
      auto mv = culebra::view_method(*m);
      body_chunks.push_back(compile_fn_chunk(
          *m, mv.params, **mv.body,
          {.receiver = true,
           .ctor = true,
           .field_init_owner = fields_need_a_thunk ? &ast : nullptr,
           .prologue_fields =
               (!fields.empty() && !fields_need_a_thunk) ? &fields : nullptr,
           .fields_packable = is_packable,
           .fields_value_params = is_value ? &type_params : nullptr,
           .finit_params = fields_need_a_thunk ? &field_params : nullptr,
           .owner_ctor_chunk = ctor_chunk_idx,
           .owner_fields = own_fields,
           .owner_field_classes = own_field_classes}));
    }

    // The shared meta: one closure per member name in a contiguous run —
    // an overloaded name contributing its dispatcher instead, and each
    // @derive method its captureless thunk closure, appended after the user
    // methods as the JIT appends them.
    auto groups = group_overloads(method_names);
    int32_t meta = alloc_temp(ast);
    {
      auto n_run = static_cast<int32_t>(groups.size() + derive_methods.size());
      int32_t run = next_slot_;
      for (int32_t k = 0; k < n_run; k++) alloc_temp(ast);
      for (size_t g = 0; g < groups.size(); g++)
        emit_member_closure(run + static_cast<int32_t>(g), groups[g],
                            method_asts, method_chunks);
      auto names = grouped_names(groups, method_names);
      for (size_t d = 0; d < derive_methods.size(); d++) {
        emit(Op::DeriveFn,
             run + static_cast<int32_t>(groups.size() + d),
             derive_methods[d].second);
        names.push_back(derive_methods[d].first);
      }
      auto table = static_cast<int32_t>(chunk_.name_tables.size());
      chunk_.name_tables.push_back(std::move(names));
      // A method that names its class (in its body, or in a closure it
      // builds) needs the class object with it: the send path ships the
      // two together. It reads the class through its receiver (own_name),
      // or, where a decorator decides what the name binds, through that
      // binding.
      bool names_class = false;
      for (auto* m : method_asts) {
        const auto& mi = analysis_.func_info.at(m);
        if (mi.own_name.empty()
                ? std::find(mi.free_vars.begin(), mi.free_vars.end(),
                            class_name) != mi.free_vars.end()
                : mi.own_name_used || mi.captured_locals.contains(mi.own_name))
          names_class = true;
      }
      chunk_.name_table_class.push_back(class_name);
      chunk_.name_table_decl.push_back(class_decl_index(ast));
      chunk_.name_table_flags.push_back(static_cast<uint8_t>(
          (culebra::is_lowered_state_class(ast)
               ? kClassMetaLoweredState
               : 0) |
          (names_class ? kClassMetaNamesClass : 0) |
          (is_value ? kClassMetaValue : 0)));
      // A member that breaks a well-known name's contract is refused here, at
      // its name: build_class_meta's own check has no position to give, and
      // never sees the arms a dispatcher replaces.
      if (auto bad = culebra::well_known_contract_breaches(ast); !bad.empty()) {
        auto mv = culebra::view_method(*bad.front());
        emit_wk_err(*bad.front(), mv.name, mv.name_line, mv.name_col);
      }
      // What the build itself throws is positionless: the declaration's.
      emit(Op::SetOpPos);
      emit(Op::ClassMeta, meta, run, n_run, table);
      for (int32_t k = 0; k < n_run; k++)
        forget_temp(run + k);  // the meta took each +1
    }

    // The constructor closure captures {meta, field-init, `new` body}; each
    // capture is a cell in this frame, like every other closure's.
    int32_t meta_cell = alloc_cell_slot(ast, "(class.meta)");
    emit(Op::CellNew, meta_cell, owned_src(ast, {meta, true}));
    int32_t nil_cell = -1;
    auto cell_or_nil = [&](int32_t cell) {
      if (cell >= 0) return cell;
      if (nil_cell < 0) {
        TempScope nts(*this);
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
        nil_cell = alloc_cell_slot(ast, "(class.absent)");
        emit(Op::CellNew, nil_cell, t);
      }
      return nil_cell;
    };
    // A `new` body reaches the field-init through its own hidden capture,
    // so the constructor passes one or the other, never both — the split
    // build_class_instance expects. One constructor closure per `new`: an
    // overload set registers them all under a shared dispatcher, so the arm
    // is picked before any instance is allocated. They share one meta cell
    // (the JIT gives each closure its own cell and so has to hand out one
    // meta reference apiece).
    int32_t ctor = alloc_temp(ast);
    int32_t into = -1;
    for (size_t k = 0; k < std::max<size_t>(new_asts.size(), 1); k++) {
      const peg::Ast* na = new_asts.empty() ? nullptr : new_asts[k];
      int32_t body_cell = -1;
      if (na) {
        TempScope bts(*this);
        int32_t t = alloc_temp(*na);
        emit(Op::MakeClosure, t, body_chunks[k]);
        body_cell = alloc_cell_slot(*na, "(class.new)");
        emit(Op::CellNew, body_cell, owned_src(*na, {t, true}));
      }
      std::vector<int32_t> ctor_caps{
          meta_cell, na ? cell_or_nil(-1) : cell_or_nil(finit_slot),
          na ? body_cell : cell_or_nil(-1)};
      int32_t ctor_chunk = compile_ctor_chunk(
          ast, class_name, ctor_caps, na ? body_chunks[k] : -1, ctor_chunk_idx);
      if (new_asts.size() < 2) {
        emit(Op::MakeClosure, ctor, ctor_chunk);
        break;
      }
      prog_.chunks[ctor_chunk].multifn_name = "new";
      TempScope cts(*this);
      int32_t c = alloc_temp(*na);
      emit(Op::MakeClosure, c, ctor_chunk);
      int32_t out = k == 0 ? ctor : alloc_temp(*na);
      emit(Op::MultifnReg, out, c, into, ctor_chunk);
      forget_temp(c);  // the registry absorbed the constructor's +1
      into = ctor;
    }
    int32_t cls = alloc_temp(ast);
    {
      int32_t m = alloc_temp(ast);
      emit(Op::CellGet, m, meta_cell);
      emit(Op::ClassObj, cls, m);
      forget_temp(m);  // the class object absorbed the +1
    }
    // The class namespace: `new`, then the statics and their fields. The raw
    // bind is deliberate — a static named `__drop__` is an ordinary function
    // here, so neither the well-known contract nor the drop registration
    // applies (the JIT's emit_bind_static).
    emit(Op::BindStatic, cls, name_const("new"), owned_src(ast, {ctor, true}));
    // The class's own name, so a class object reached through `class_of`
    // can say what it is (`type_of` of a class object is `Class`). Bound
    // before the statics, so a `static name` shadows it the way a static
    // shadows anything else.
    {
      int32_t nm = alloc_temp(ast);
      emit(Op::LoadConst, nm, kconst_str(class_name));
      emit(Op::BindStatic, cls, name_const("name"), nm);
      forget_temp(nm);
    }
    // Statics overload the same way, on their own dispatcher — the class
    // object and the instance meta are separate namespaces.
    for (const auto& arms : group_overloads(static_names)) {
      int32_t t = alloc_temp(*static_asts[arms.front()]);
      emit_member_closure(t, arms, static_asts, static_chunks);
      emit(Op::BindStatic, cls, name_const(static_names[arms.front()]),
           owned_src(*static_asts[arms.front()], {t, true}));
    }
    for (size_t i = 0; i < static_fields.size(); i++) {
      emit(Op::BindStatic, cls,
           name_const(std::string(culebra::view_method(*static_fields[i]).name)),
           static_field_vals[i]);
      forget_temp(static_field_vals[i]);  // the slot absorbed the +1
    }
    // @packable: register the byte layout and mark the class object so
    // `SharedBuffer.new(n, Cls)` can recover the class name from it. The
    // marker is a plain String, which is not refcounted, so the bind's
    // absorbed +1 costs nothing.
    if (is_packable) {
      std::string spec;
      for (const auto& [fname, ftype] : packable_fields) {
        if (!spec.empty()) spec += ';';
        spec += fname;
        spec += ':';
        spec += ftype;
      }
      emit(Op::RegPack, kconst_str(class_name), kconst_str(spec), cls);
      int32_t marker = alloc_temp(ast);
      emit(Op::LoadConst, marker, kconst_str(class_name));
      emit(Op::BindStatic, cls, name_const("__packable__"), marker);
      forget_temp(marker);  // the slot absorbed the +1
    }
    // The name binds what the decorators return — the class object itself when
    // they hand it back, as `@mark` does, and anything else when they do not.
    cls = apply_decorators(ast, dec_end, cls);
    store_decl_cell(ast, decl, cls);
  }

  // `enum Name { A(Long), B }` — a namespace object whose members are the
  // variants: a nullary one is the singleton instance it always is, a
  // payload one the constructor that builds an instance with positional
  // `_0.._n` fields. Both other backends build exactly this object, so
  // `E.A(5)`, `E.B`, `type_of`, matching and `@packable` all follow from it
  // with nothing else to teach. The name binds through a cell first, like a
  // class's, so a variant referenced from inside the declaration resolves.
  void compile_enum_decl(const peg::Ast& ast) {
    using namespace peg::udl;
    size_t dec_end = culebra::first_non_decorator_index(ast);
    auto enum_name =
        std::string(culebra::parse_generic_head(ast.nodes[dec_end]->token).outer);
    bool is_packable = false;
    for (size_t i = 0; i < dec_end; i++) {
      if (culebra::is_packable_decorator(*ast.nodes[i])) is_packable = true;
      // Lint's, pre-eval; the throws are the class form's safety net.
      if (!culebra::view_derive(*ast.nodes[i]).empty())
        throw culebra::CulebraError("SyntaxError",
                                    culebra::derive_on_enum_message(enum_name));
      if (culebra::is_value_decorator(*ast.nodes[i]))
        throw culebra::CulebraError("SyntaxError",
                                    culebra::value_on_enum_message(enum_name));
    }
    StampGuard pos(*this, ast);
    // A closure earlier in the list may already hold this name's cell
    // (predeclare_forward_refs); fill that one, as compile_class_decl does.
    Binding& decl = bind_decl_cell(ast, enum_name);

    TempScope ts(*this);
    int32_t obj = alloc_temp(ast);
    emit(Op::ObjectNew, obj);
    std::string spec;
    for (size_t i = dec_end + 1; i < ast.nodes.size(); i++) {
      auto vv = culebra::view_variant(*ast.nodes[i]);
      std::string variant(vv.name);
      if (is_packable) {
        if (!spec.empty()) spec += ';';
        spec += variant;
        spec += ':';
        for (size_t f = 0; f < vv.field_types.size(); f++) {
          if (f) spec += ',';
          spec += std::string(vv.field_types[f]);
        }
      }
      StampGuard vpos(*this, *ast.nodes[i]);
      emit(Op::EnumVariant, obj, static_cast<int32_t>(vv.arity),
           kconst_str(variant), kconst_str(enum_name));
    }
    // @packable: the tagged-union layout has to land in the process that
    // RUNS, which under AOT is not the one that compiled — so it registers
    // at the declaration, like a class's.
    if (is_packable)
      emit(Op::RegPack, kconst_str(enum_name), kconst_str(spec), 0, 1);
    obj = apply_decorators(ast, dec_end, obj);
    store_decl_cell(ast, decl, obj);
  }

  // `trait Name: Super { req(); def() { ... } }` — a contract in the shared
  // registry plus one closure per default body, and no binding: a trait is
  // not a value (`inspect(T)` is the undeclared name's error on every
  // backend), so the whole declaration is a run of registrations in the
  // order the interp performs them.
  void compile_trait_decl(const peg::Ast& ast) {
    auto spec = culebra::trait_decl_spec(ast);
    int32_t name_k = kconst_str(spec.name);
    emit(Op::TraitReset, name_k);
    for (size_t i = culebra::first_non_decorator_index(ast) + 1;
         i < ast.nodes.size(); i++) {
      const auto& m = *ast.nodes[i];
      auto tv = culebra::view_trait_method(m);
      if (!tv.body) continue;  // signature-only: contract, no body
      // A default reaches every conforming instance without passing the
      // object_set chokepoint, so the well-known contract is enforced at
      // the declaration — before the closure exists for a +1 to strand on.
      // A default under the release hook's name would never run, so it is
      // refused whatever it takes.
      if (culebra::is_drop_hook_trait_default(tv)) {
        StampGuard pos(*this, m);
        emit_raise("DropContractError",
                   "type error: " + culebra::drop_hook_trait_default_text(),
                   tv.name_line, tv.name_col);
      } else if (culebra::trait_default_breaks_contract(tv)) {
        emit_wk_err(m, tv.name, tv.name_line, tv.name_col);
      }
      // A default is a method: its frame owns the ABI receiver as `self`.
      int32_t idx =
          compile_fn_chunk(m, tv.params, *tv.body, {.receiver = true});
      TempScope ts(*this);
      int32_t t = alloc_temp(m);
      emit(Op::MakeClosure, t, idx);
      emit(Op::TraitDefault, name_k, name_const(std::string(tv.name)), t);
      forget_temp(t);  // the registry took the +1
    }
    emit(Op::TraitReg, name_k, kconst_str(spec.methods),
         kconst_str(spec.supers));
  }

  // The synthetic constructor: `build_class_instance` over the captured
  // {meta, field-init, body} triple and the frame's own arguments, which it
  // forwards untouched: the instance is allocated FIRST and the `new` body's own
  // prologue binds the arguments, so an arity or typed-param error reports
  // that body's parameter names, fires before any field initializer, and
  // leaves a half-built instance behind for its `drop`.
  // `reserved` is an index compile_class_decl took before the methods
  // compiled, so a method that constructs its own class resolves against a
  // chunk that does not exist yet — the same reserve-then-fill order
  // compile_fn_chunk already uses for nested chunks. -1 appends as usual.
  int32_t compile_ctor_chunk(const peg::Ast& ast, const std::string& class_name,
                             const std::vector<int32_t>& caps,
                             int32_t body_chunk, int32_t reserved = -1) {
    int32_t idx = reserved;
    if (idx < 0) {
      idx = static_cast<int32_t>(prog_.chunks.size());
      prog_.chunks.emplace_back();
    }
    Compiler fc(prog_, analysis_, /*in_function=*/true, info_, idx);
    fc.repl_ = repl_;
    fc.check_ = check_;
    fc.debug_ = debug_;
    fc.stamp(ast);
    fc.push_scope(ast, /*owned_mark=*/false);
    fc.chunk_.capture_src_slots = caps;
    fc.chunk_.forwards_args = true;
    // The receiver is the class object — `C(...)` and `C.new(...)` both
    // hand it over — and the instance keeps a +1 on it (JitObject::cls).
    // Raw: a call with no receiver builds an instance of no class.
    fc.chunk_.self_slot = fc.alloc_slot(ast, "self");
    fc.chunk_.self_raw = true;
    // `C.new(...)` binds against this closure, so the constructor publishes
    // the `new` body's signature verbatim — the overload registry reads it
    // off the chunk, and so does the keyword resolver, whose view of which
    // parameters carry a default decides an ArityError from a bind. The
    // body's own prologue is the one that binds; describing the signature
    // twice is what let the two drift.
    if (body_chunk >= 0) fc.chunk_.adopt_signature(prog_.chunks[body_chunk]);
    int32_t cap0 = -1;
    for (size_t i = 0; i < caps.size(); i++) {
      int32_t s = fc.alloc_slot(ast, "(class.capture)");
      if (i == 0) cap0 = s;
      fc.emit(Op::BindCapture, s, static_cast<int32_t>(i));
    }
    // The instance rides a temp: the scope ladder below releases named
    // slots, and the frame's result must outlive it.
    int32_t rv = fc.alloc_temp(ast);
    {
      TempScope ts(fc);
      int32_t run = fc.next_slot_;
      for (size_t i = 0; i < caps.size(); i++)
        fc.emit(Op::CellGet, fc.alloc_temp(ast),
                cap0 + static_cast<int32_t>(i));
      fc.emit(Op::MakeInst, rv, run, fc.kconst_str(class_name),
              fc.chunk_.self_slot);
    }  // the sweep drops the three borrowed reads
    fc.pop_scope();
    fc.emit(Op::Ret, rv);
    fc.finalize_chunk();
    prog_.chunks[idx] = std::move(fc.chunk_);
    return idx;
  }

  // Resolve a nested chunk's capture list in the creating frame. The callee
  // re-derives nothing about a capture, so every flag its binding needs rides
  // along; a capture of a capture keeps the original's by construction.
  struct CaptureList {
    std::vector<int32_t> slots;
    std::vector<bool> muts;
    std::vector<bool> lazys;
    std::vector<bool> shadowed_builtins;  // unbound cell => the stdlib global
    // The chunk the captured cell's value is known to hold, and that cell's
    // identity — a capture of a capture keeps the original's, so every site
    // stays reachable from the one cell a re-declaration would overwrite.
    std::vector<Binding::Known> knowns;
    // The resolve.h symbol each capture holds (the scope agreement check).
    std::vector<size_t> symbols;

    // A capture with nothing behind it (a sentinel cell): every flag off but
    // `lazy`, when reading it is the NameError.
    void push(int32_t slot, bool lazy = false) {
      symbols.push_back(culebra::resolve::kNone);
      slots.push_back(slot);
      muts.push_back(false);
      lazys.push_back(lazy);
      shadowed_builtins.push_back(false);
      knowns.emplace_back();
    }
    void push(const Binding& b) {
      symbols.push_back(b.symbol);
      slots.push_back(b.slot);
      muts.push_back(b.is_mut);
      lazys.push_back(b.lazy);
      shadowed_builtins.push_back(b.shadowed_builtin);
      knowns.push_back(b.known);
    }
  };
  // A capture with nothing to capture: a cell holding `v`, in a slot shared
  // by every such site in this chunk. The contents never change — nothing can
  // assign to `self`, and a name with no binding has nothing to assign
  // through — so one slot serves them all, which is what keeps a chunk full
  // of such closures inside the 256 a frame has (a cell slot is pinned for
  // the frame's life). Each site still writes it, so the cell is always
  // created on the path that captures it.
  int32_t self_none_slot_ = -1;
  int32_t ufcs_none_slot_ = -1;

  int32_t none_cell(const peg::Ast& at, JitValue v, int32_t& slot,
                    const char* name) {
    if (slot < 0) slot = alloc_cell_slot(at, name);
    TempScope ts(*this);
    int32_t t = alloc_temp(at);
    emit(Op::LoadConst, t, kconst(v));
    emit(Op::CellNew, slot, t);
    return slot;
  }

  CaptureList resolve_captures(const peg::Ast& ast, const FuncInfo& info) {
    CaptureList caps;
    for (const auto& fv : info.free_vars) {
      const Binding* b = lookup_name(fv);
      // A UFCS candidate read only as a method name is an OPTIONAL free
      // variable: the enclosing frames may not bind it at all, and that is
      // not an error — the call site's Function gate simply declines and the
      // receiver answers for itself. Feed the closure a fresh nil cell, the
      // same thing emit_closure_build does for a candidate out of reach.
      // `self` is a free variable of any function that mentions it, and no
      // enclosing frame need have a receiver: a call may still supply one
      // dynamically, and where none does, reading it is a NameError rather
      // than a compile-time matter. Feed the closure a sentinel cell — what
      // emit_closure_build hands the same capture.
      if (!b && fv == "self") {
        caps.push(none_cell(ast, {TAG_NO_SELF, 0}, self_none_slot_,
                            "(self.none)"));
        continue;
      }
      // A lowered frame's `fn` with no function around it, as `fn` at the
      // top level: the same sentinel, read as the NameError where it is read.
      if (!b && fv == "fn" && !session_declared("fn")) {
        caps.push(none_cell(ast, {TAG_NO_SELF, 0}, self_none_slot_,
                            "(self.none)"),
                  /*lazy=*/true);
        continue;
      }
      // A REPL line's free variable that nothing here binds is the session's.
      // The captured cell is the one a later line's declaration fills, which
      // is what lets a closure see a name declared after it (probed) — and it
      // subsumes the UFCS-candidate case below, since an unbound session cell
      // holds the sentinel that declines the call site's Function gate just
      // as a nil one does.
      if (!b && repl_) b = &bind_session(ast, fv);
      if (!b && info.optional_free_vars.contains(fv)) {
        caps.push(none_cell(ast, {TAG_NIL, 0}, ufcs_none_slot_,
                            "(ufcs.none)"));
        continue;
      }
      // predeclare_forward_refs put a lazy cell in place for every name
      // this statement list declares and a closure here captures, so a
      // forward reference resolves above. Anything still missing is a
      // name no statement list on the way in declares.
      if (!b) {
        if (check_ && check_->covers(ast, fv))
          check_->mismatch("capture-unbound", ast, fv, scope_check::kUnrecorded,
                           culebra::resolve::kNone);
        reject(ast, culebra::format("forward-reference capture of '{}'", fv));
      }
      // A captured local is a cell because FnAnalysis marked it captured; a
      // plain slot here means the two disagree on a scope, and handing it
      // over as a cell would corrupt memory.
      if (!b->is_cell) {
        if (check_ && check_->covers(ast, fv))
          check_->mismatch("capture-not-cell", ast, fv, b->symbol, b->symbol);
        reject(ast, culebra::format("capture of '{}', which is not a cell", fv));
      }
      // Same reason a read refills it: MakeClosure may sit in a branch the
      // slot's own ReplCell does not dominate.
      ensure_session_slot(*b);
      caps.push(*b);
      note_captured_cell(ast, fv, *b);
    }
    return caps;
  }

  // One function literal -> one chunk, compiled by a fresh Compiler (frame
  // state is per chunk; the program and analysis are shared). free_vars
  // resolve against THIS frame's bindings — each must already be a declared
  // cell binding (its own CellNew slot, or a capture passed through) —
  // and become the callee chunk's capture list. uses_fn places the
  // recursion-handle slot. A MULTIFN_DECL body reuses this whole path with
  // its own params/body children (its name child shifts them by one); a
  // `defer` body reuses it with `params` null — a 0-arity thunk over the
  // same closure machinery and frame epilogue.
  //
  // A function literal is also where the slice stops being fatal: anything
  // inside one that the slice does not cover collapses the chunk to the
  // rejection itself (see emit_poison_chunk), so the module still compiles
  // and only a call that reaches the construct raises VmError. The chunks a
  // discarded body appended are discarded with it — nothing outside it holds
  // their indices.
  int32_t compile_fn_chunk(const peg::Ast& ast, const peg::Ast* params,
                           const peg::Ast& body, MemberOpts mo = MemberOpts()) {
    size_t mark = prog_.chunks.size();
    try {
      return compile_fn_chunk_impl(ast, params, body, mo);
    } catch (const Unsupported& u) {
      // The chunks the abandoned attempt appended go away, and with them
      // any call site it resolved: the refs kept for revocation must not
      // outlive the chunks they index.
      for (auto& [cell, sites] : prog_.resolved_by_cell)
        std::erase_if(sites, [&](const auto& s) {
          return static_cast<size_t>(s.chunk) >= mark;
        });
      for (auto& [cell, sites] : prog_.const_sites_by_cell)
        std::erase_if(sites, [&](const auto& s) {
          return static_cast<size_t>(s.chunk) >= mark;
        });
      prog_.chunks.resize(mark);
      return emit_poison_chunk(ast, u);
    }
  }

  // The whole body of a chunk the slice rejected: raise, at the position the
  // rejected construct sits on. It declares no parameters and no captures —
  // the caller's MakeClosure reads both from here — and `variadic` keeps
  // every call shape (and every callback-arity probe) from reporting an
  // arity error in front of the rejection.
  int32_t emit_poison_chunk(const peg::Ast& ast, const Unsupported& u) {
    int32_t idx = static_cast<int32_t>(prog_.chunks.size());
    prog_.chunks.emplace_back();
    Compiler fc(prog_, analysis_, /*in_function=*/true, info_, idx);
    fc.repl_ = repl_;
    fc.check_ = check_;
    fc.debug_ = debug_;
    fc.chunk_.variadic = true;
    fc.chunk_.cb_max = -1;
    int32_t rv = fc.alloc_raw(ast, "(unsupported)", /*named=*/false);
    fc.emit_raise("VmError", "--vm: unsupported: " + u.what, u.line, u.col);
    fc.emit(Op::Ret, rv);  // dead: the raise above never falls through
    fc.finalize_chunk();
    prog_.chunks[idx] = std::move(fc.chunk_);
    return idx;
  }

  int32_t compile_fn_chunk_impl(const peg::Ast& ast, const peg::Ast* params,
                                const peg::Ast& body, MemberOpts mo) {
    using namespace peg::udl;
    const FuncInfo& info = analysis_.func_info.at(&ast);
    std::string_view return_type;
    for (const auto& n : ast.nodes)
      if (n->tag == "RETURN_TYPE"_) return_type = n->token;
    auto caps = resolve_captures(ast, info);

    int32_t idx = static_cast<int32_t>(prog_.chunks.size());
    prog_.chunks.emplace_back();  // reserve the index; nested fns append
    Compiler fc(prog_, analysis_, /*in_function=*/true, &info, idx);
    fc.self_fields_ = mo.owner_fields;
    fc.self_field_classes_ = mo.owner_field_classes;
    fc.type_params_ = analysis_.type_params_in(ast);
    fc.fields_packable_ = mo.fields_packable;
    fc.value_field_params_ = mo.fields_value_params;
    fc.repl_ = repl_;
    fc.check_ = check_;
    fc.debug_ = debug_;
    fc.library_ = library_;
    fc.module_root_ = module_root_;
    fc.stamp(ast);
    // The frame scope: params + captures + the `fn` handle. Its owned mark
    // waits until the ABI slots are laid out (establish_frame_owned_mark).
    fc.push_scope(ast, /*owned_mark=*/false);
    fc.chunk_.arity =
        params ? static_cast<int32_t>(culebra::closure_arity(*params)) : 0;
    fc.chunk_.capture_src_slots = std::move(caps.slots);
    fc.chunk_.selfless =
        mo.plain && std::find(info.free_vars.begin(), info.free_vars.end(),
                              "self") == info.free_vars.end();
    for (size_t i = 0; i < caps.muts.size() && i < info.free_vars.size(); ++i)
      if (caps.muts[i]) fc.chunk_.mut_capture_names.push_back(info.free_vars[i]);
    // A captured receiver gets a cell of its own, copied from self_slot.
    struct CellPromo {
      std::string name;
      int32_t abi_slot;
      bool is_mut;
      const peg::Ast* at;
    };
    std::vector<CellPromo> promos;
    // A destructuring param (`fn ([a, b])`) is one positional ABI slot under
    // the JIT's synthetic name (which also feeds the ArityError message);
    // the prologue below unpacks it. No binding: the synthetic name is not
    // referencable (interp/JIT NameError; here the usual unresolved reject).
    struct PatParam {
      const peg::Ast* pat;
      int32_t slot;
      size_t before_plan;  // unpacked ahead of plans[before_plan]
    };
    std::vector<PatParam> pat_params;
    // The declared parameters, in ABI order. Slots and the name/type tables
    // are laid out here; binding them (default fill, type check, cell
    // promotion) waits until the captures are in place, since a default
    // expression reads them — the JIT prologue's order.
    struct ParamPlan {
      const peg::Ast* at;
      std::string name;
      std::string type;
      const peg::Ast* default_expr;
      int32_t slot;
      int32_t abi_index;
      bool is_mut;
      bool sink;
      bool optional;          // has a default, or is a `@x?` field param
      bool is_field;          // `@x`: also stored into the field
      int32_t pos_slot = -1;  // PosSnap's eager snapshot, -1 = cold path
    };
    std::vector<ParamPlan> plans;
    // The `**rest` slot, bound at the end of the prologue: it is the one
    // parameter no positional can fill, so its slot arrives holding either
    // the resolver's marked Object or nothing at all.
    int32_t rest_slot = -1;
    std::string rest_name;
    const peg::Ast* rest_at = nullptr;
    std::string args_rest_name;
    const peg::Ast* args_rest_at = nullptr;
    // An ABI slot the caller cannot name: the `**rest` Object, a
    // destructuring pattern's argument, a field-init thunk's value.
    auto push_synthetic_param = [&](const peg::Ast& at, std::string name,
                                    uint8_t has_default) {
      int32_t slot = fc.alloc_slot(at, name);
      fc.chunk_.param_names.push_back(std::move(name));
      fc.chunk_.param_types.emplace_back();
      fc.chunk_.param_declared_types.emplace_back();
      fc.chunk_.param_has_default.push_back(has_default);
      fc.chunk_.param_mut.push_back(0);
      return slot;
    };
    if (params) {
      for (const auto& p : params->nodes) {
        auto pv = culebra::view_parameter(*p);
        if (culebra::is_kw_only_sep(*p)) {
          // `*` takes no ABI slot: it only says where the keyword-only run
          // begins, which is the cap on how many positionals may arrive.
          if (fc.chunk_.first_kw_only_idx < 0)
            fc.chunk_.first_kw_only_idx =
                static_cast<int32_t>(fc.chunk_.param_names.size());
          continue;
        }
        if (pv.is_args_rest) {
          // `*args` takes no ABI slot: it names the overflow Array the
          // prologue builds, the same one `__ARGS__` reads.
          args_rest_name = std::string(pv.name);
          args_rest_at = p.get();
          continue;
        }
        if (pv.is_kwargs_rest) {
          rest_name = std::string(pv.name);
          rest_at = p.get();
          fc.chunk_.kwargs_rest_idx =
              static_cast<int32_t>(fc.chunk_.param_names.size());
          rest_slot = push_synthetic_param(*p, rest_name,
                                           /*has_default=*/1);  // the empty Object
          continue;
        }
        if (pv.pattern) {
          auto synth = std::string(
              culebra::destructure_param_name(fc.chunk_.param_names.size()));
          int32_t slot = push_synthetic_param(*p, synth, /*has_default=*/0);
          pat_params.push_back({pv.pattern, slot, plans.size()});
          continue;
        }
        // Lint's rule, kept as the compile-time safety net every backend
        // shares (the same shape as the class-contract rejects).
        if (pv.is_field && !mo.ctor)
          reject(*p, "a field parameter outside a class's `new`");
        auto name = std::string(pv.name);
        int32_t slot = fc.alloc_slot(*p, name);
        auto type = fc.lower_annotation(pv.type_annotation);
        auto abi = static_cast<int32_t>(fc.chunk_.param_names.size());
        fc.chunk_.param_names.push_back(name);
        fc.chunk_.param_types.push_back(type);
        fc.chunk_.param_declared_types.emplace_back(pv.type_annotation);
        // `@x?` is optional without a default expression of its own: the
        // slot stays unfilled and the field's declaration supplies the value.
        bool optional = pv.default_value || pv.is_optional;
        fc.chunk_.param_has_default.push_back(optional ? 1 : 0);
        fc.chunk_.param_mut.push_back(pv.is_mut ? 1 : 0);
        if (!culebra::TypeAnnotation::checks_anything(type)) type.clear();
        plans.push_back({p.get(), name, std::move(type), pv.default_value,
                         slot, abi, pv.is_mut, is_sink_name(name), optional,
                         pv.is_field});
      }
    }
    // The field-init thunk's parameters: one ABI slot per field a `new`
    // overload supplies, every one optional (an overload that takes no
    // argument for it passes the unfilled sentinel). Not bound under the
    // field's name — an initializer expression must keep resolving a bare
    // name to the class's defining scope, never to a constructor argument.
    ProvidedFields thunk_provided;
    if (mo.thunk_params) {
      for (const auto& n : *mo.thunk_params) {
        int32_t slot = push_synthetic_param(
            ast, culebra::format("(field.arg.{})", n), /*has_default=*/1);
        thunk_provided[n] = {slot, /*is_cell=*/false, /*optional=*/true};
      }
      fc.chunk_.arity = static_cast<int32_t>(mo.thunk_params->size());
    }
    // Required parameters are the leading run without a default (lint
    // rejects a required one after a defaulted one), so the arity guard is
    // a single count and the unsupplied tail is exactly the defaulted one.
    fc.chunk_.required = mo.thunk_params ? 0 : fc.chunk_.arity;
    for (const auto& pl : plans)
      if (pl.optional) {
        fc.chunk_.required = pl.abi_index;
        break;
      }
    // A destructuring parameter carries no default, so it is required
    // wherever it sits — lint rejects one after a defaulted parameter, and
    // this is the same safety net the JIT prologue keeps.
    for (const auto& pp : pat_params)
      if (pp.slot >= fc.chunk_.required) fc.chunk_.required = pp.slot + 1;
    // A `**rest` slot is never required: a call with no keyword content
    // never reaches the resolver, and the prologue binds an empty Object.
    if (fc.chunk_.kwargs_rest_idx >= 0 &&
        fc.chunk_.kwargs_rest_idx < fc.chunk_.required)
      fc.chunk_.required = fc.chunk_.kwargs_rest_idx;
    // Positional callback-arity bounds: the regular parameters are those
    // before the keyword-only run and the `**rest` slot (`*args` is out of
    // slice, so the upper bound is always finite).
    {
      int32_t regular_end = fc.chunk_.first_kw_only_idx >= 0
                                ? fc.chunk_.first_kw_only_idx
                            : fc.chunk_.kwargs_rest_idx >= 0
                                ? fc.chunk_.kwargs_rest_idx
                                : fc.chunk_.arity;
      fc.chunk_.variadic = !args_rest_name.empty();
      fc.chunk_.cb_max = fc.chunk_.variadic ? -1 : regular_end;
      fc.chunk_.cb_min = 0;
      for (int32_t i = 0; i < regular_end; i++)
        if (i >= static_cast<int32_t>(fc.chunk_.param_has_default.size()) ||
            !fc.chunk_.param_has_default[i])
          fc.chunk_.cb_min++;
    }
    // The ABI receiver. A receiver frame owns it in a slot of its own —
    // immutable, so `self = v` raises the interp's ImmutableError — and the
    // frame teardown releases it; every other frame releases it on entry.
    bool captures_self =
        !mo.receiver && std::find(info.free_vars.begin(), info.free_vars.end(),
                                  "self") != info.free_vars.end();
    if (mo.receiver || captures_self) {
      fc.chunk_.self_slot = fc.alloc_slot(ast, captures_self ? "(self.arg)"
                                                             : "self");
      fc.chunk_.self_raw = captures_self;
    }
    if (mo.receiver) {
      if (info.captured_locals.contains("self")) {
        promos.push_back({"self", fc.chunk_.self_slot, false, &ast});
      } else {
        fc.push_unnamed_binding({"self", fc.chunk_.self_slot, false});
      }
    }
    // The frame's own closure: the `fn` handle, and a literal's own `let`
    // name (bound below, once the captures are in place).
    bool own_name_live =
        !info.own_name.empty() &&
        (info.own_name_used || info.captured_locals.contains(info.own_name));
    if (info.uses_fn ||
        (own_name_live &&
         info.own_name_source == FuncInfo::OwnNameSource::Closure))
      fc.chunk_.fn_slot = fc.alloc_slot(ast, "fn");
    if (info.uses_fn) {
      Binding& fnb = fc.push_unnamed_binding({"fn", fc.chunk_.fn_slot, false});
      // A method's `fn` IS the bound wrapper (interp: the handle a method
      // call binds), so recursion and any escapee keep the original
      // receiver. The cache makes repeated reads compare equal and leaves
      // exactly one +1 for the frame to release.
      if (fc.chunk_.self_slot >= 0)
        fc.chunk_.fn_bound_slot = fc.alloc_slot(ast, "(fn.bound)");
      // The recursion handle is this frame's own closure, so its code is
      // this chunk. Where the wrapper stands in, a read yields that
      // instead — compile_call resolves the direct `fn(...)` call itself.
      if (fc.chunk_.fn_bound_slot < 0) fc.grant_known_chunk(fnb, idx);
    }
    // A lowered frame inside reads this frame's `fn` (FnAnalysis::
    // propagate_fn): the value a read here yields, in a cell like any
    // captured local's, made once per call. The bound wrapper is no closure
    // over this chunk, so only the raw closure's chunk is known.
    if (info.uses_fn && info.captured_locals.contains("fn")) {
      int32_t cslot = fc.alloc_cell_slot(ast, "fn");
      {
        TempScope fts(fc);
        int32_t t = -1;
        if (fc.chunk_.fn_bound_slot >= 0) {
          t = fc.alloc_temp(ast);
          fc.emit(Op::FnHandle, t, fc.chunk_.self_slot, fc.chunk_.fn_slot,
                  fc.chunk_.fn_bound_slot);
        } else {
          t = fc.owned_src(ast, {fc.chunk_.fn_slot, /*owned=*/false});
        }
        fc.emit(Op::CellNew, cslot, t);
        fc.forget_temp(t);  // CellNew absorbed the +1
      }
      Binding& cb = fc.push_unnamed_binding({"fn", cslot, false, true});
      if (fc.chunk_.fn_bound_slot < 0) fc.grant_known_chunk(cb, idx);
    }
    fc.establish_frame_defer_mark(ast, info);
    fc.establish_frame_owned_mark(ast);
    // A library function keeps its entering call site (vm.md §6.2), taken
    // before a default expression's own calls clobber it. The slot reads nil
    // until then, which the frame step skips.
    int32_t site = -1;
    if (fc.library_) {
      site = fc.alloc_slot(ast, "(site)");
      fc.emit(Op::PosSnap, site, fc.def_pos_const(ast), -1);
      fc.scopes_.front().site_slot = site;
    }
    // Where a return-value type error reports: resolved once here, as the
    // JIT's prologue snapshot does (see PosSnap).
    if (!return_type.empty()) {
      // Two forms, as the parameters have: the chunk keeps the annotation as
      // written, which is what `f.return_type` reports, while the check runs
      // against the lowered one — a Generic's unbounded `T` checks as Any.
      fc.chunk_.return_type = std::string(return_type);
      auto ret_type = fc.lower_annotation(return_type);
      if (culebra::TypeAnnotation::checks_anything(ret_type)) {
        fc.ret_type_ = fc.type_site(ret_type);
        fc.ret_pos_slot_ = site;  // the same snapshot, when there is one
        if (site < 0) {
          fc.ret_pos_slot_ = fc.alloc_slot(ast, "(ret.pos)");
          fc.emit(Op::PosSnap, fc.ret_pos_slot_, fc.def_pos_const(ast), -1);
        }
      }
    }
    // The body's own name: delivered by the frame rather than captured —
    // the capture would ring cell → dispatcher/closure/class → body → cell
    // (see FuncInfo::own_name). A multifn's arrives through the dispatch
    // and a class member's through its receiver, lazy either way so the
    // escaped-past-its-owner corners read as the undeclared name's
    // NameError; a literal's is the closure the prologue already put in
    // fn_slot. Each becomes a cell when a nested closure captures it, like
    // any local's.
    if (own_name_live) {
      using Src = FuncInfo::OwnNameSource;
      bool captured = info.captured_locals.contains(info.own_name);
      if (info.own_name_source == Src::Closure && !captured) {
        fc.grant_known_chunk(
            fc.push_unnamed_binding({info.own_name, fc.chunk_.fn_slot, false}),
            idx);
      } else if (!captured) {
        // A member's or a dispatch's own name, read off the receiver into a
        // plain slot of this frame: nothing captures it, so it needs no
        // cell — a construction inside an operator pays no cell per call.
        // Lazy, as below: the slot may hold the unbound sentinel.
        int32_t slot = fc.alloc_slot(ast, info.own_name);
        if (info.own_name_source == Src::Dispatch)
          fc.emit(Op::MfSelf, slot);
        else
          fc.emit(Op::ClsSelf, slot, fc.chunk_.self_slot);
        Binding& ob = fc.push_unnamed_binding(
            {info.own_name, slot, /*is_mut=*/false, /*is_cell=*/false,
             /*lazy=*/true});
        if (info.own_name_source == Src::Receiver && mo.owner_ctor_chunk >= 0)
          ob.known.ctor = mo.owner_ctor_chunk;
        else if (info.own_name_source == Src::Dispatch && mo.sole_multifn)
          fc.grant_mono_chunk(ob, idx);
      } else {
        int32_t cslot = fc.alloc_cell_slot(ast, info.own_name);
        {
          TempScope mts(fc);
          if (info.own_name_source == Src::Closure) {
            fc.emit(Op::CellNew, cslot,
                    fc.owned_src(ast, {fc.chunk_.fn_slot, false}));
          } else {
            int32_t t = fc.alloc_temp(ast);
            if (info.own_name_source == Src::Dispatch)
              fc.emit(Op::MfSelf, t);
            else
              fc.emit(Op::ClsSelf, t, fc.chunk_.self_slot);
            fc.emit(Op::CellNew, cslot, t);  // nils t; the sweep is a no-op
          }
        }
        Binding& ob = fc.push_unnamed_binding(
            {info.own_name, cslot, /*is_mut=*/false, /*is_cell=*/true,
             /*lazy=*/info.own_name_source != Src::Closure});
        // `Name.new(...)` in a member. The name is read from the receiver,
        // so the value is a run-time question and the site takes the guard —
        // but the chunk it would reach is known, which is what an unboxed
        // representation needs at the constructions inside an operator.
        if (info.own_name_source == Src::Receiver && mo.owner_ctor_chunk >= 0)
          ob.known.ctor = mo.owner_ctor_chunk;
        // A literal's own `let` name reads as the very closure running the
        // frame; a dispatch's or a class member's is the dispatcher/class,
        // which the lazy flag already keeps out of grant_known_chunk.
        if (info.own_name_source == Src::Closure) {
          fc.grant_known_chunk(ob, idx);
        } else if (info.own_name_source == Src::Dispatch && mo.sole_multifn) {
          // The dispatcher this body was registered into, and — this being
          // the only declaration of its name — the one whose table holds
          // this body alone. So `name(...)` inside the body reaches this
          // very chunk, which is what makes plain recursion a direct call.
          // Nothing can rewrite the cell MfSelf was just stored in, so the
          // grant needs no revocation site of its own.
          fc.grant_mono_chunk(ob, idx);
        }
      }
    }
    // The body's own name is the variable its function is bound to.
    if (check_ && own_name_live) {
      if (Binding* ob = fc.lookup_name_mut(info.own_name)) {
        ob->symbol = own_name_symbol(body, info.own_name);
        ob->declaration_compiled = true;
      }
    }
    // The cell takes a copy: self_slot keeps the receiver the call
    // delivered for the whole frame, which is what the `fn` handle, a direct
    // `fn(...)`, and the field stores read.
    for (const auto& pr : promos) {
      int32_t cslot = fc.alloc_cell_slot(*pr.at, pr.name);
      {
        TempScope pts(fc);  // the copy's temp is free again right after
        int32_t src = fc.owned_src(*pr.at, {pr.abi_slot, /*owned=*/false});
        fc.emit(Op::CellNew, cslot, src);
        fc.forget_temp(src);  // CellNew absorbed the +1
      }
      fc.push_unnamed_binding({pr.name, cslot, pr.is_mut, true});
    }
    // Bind the captures: borrowed cell pointers out of the closure. The
    // slots are named-but-not-cell, so frame teardown's Release is a no-op
    // on them (the closure owns the refs). The lazy flag rides along so a
    // captured dispatcher cell read before its decl still NameErrors.
    int32_t self_cap = -1;
    for (size_t i = 0; i < info.free_vars.size(); ++i) {
      int32_t s = fc.alloc_slot(ast, info.free_vars[i]);
      fc.emit(Op::BindCapture, s, static_cast<int32_t>(i));
      // A captured enclosing `self` feeds the merge below instead of
      // binding directly: a call that supplies a receiver still wins.
      if (info.free_vars[i] == "self") {
        self_cap = s;
        continue;
      }
      Binding cap{info.free_vars[i], s, caps.muts[i], true, caps.lazys[i]};
      cap.symbol = caps.symbols[i];
      cap.declaration_compiled = true;
      cap.shadowed_builtin = caps.shadowed_builtins[i];
      cap.known = caps.knowns[i];
      // An effect fn's maker: its `fn` is this capture (FuncInfo::fn_from),
      // looked up by name where the maker is made — the statement list the
      // lowering wrote the maker and `f` into side by side, where the name is
      // that `f`, whatever the maker's own parameters are called.
      if (info.free_vars[i] == info.fn_from) {
        Binding as_fn = cap;
        as_fn.name = "fn";
        fc.push_unnamed_binding(std::move(as_fn));
      }
      fc.push_unnamed_binding(std::move(cap));
    }
    assert(!info.fn_from_read ||
           std::find(info.free_vars.begin(), info.free_vars.end(),
                     info.fn_from) != info.free_vars.end());
    if (self_cap >= 0) {
      int32_t s = fc.alloc_slot(ast, "self");
      fc.emit(Op::SelfMerge, s, fc.chunk_.self_slot, self_cap);
      // Guarded either way: the merge yields the sentinel when neither the
      // call nor the capture supplied a receiver, and reading it is the
      // interp's NameError. A real receiver is never the sentinel, so the
      // guard costs a compare on the frames that do have one.
      if (info.captured_locals.contains("self")) {
        int32_t cslot = fc.alloc_cell_slot(ast, "self");
        fc.emit(Op::CellNew, cslot, s);
        fc.push_unnamed_binding({"self", cslot, false, true, /*lazy=*/true});
      } else {
        fc.push_unnamed_binding(
            {"self", s, false, /*is_cell=*/false, /*lazy=*/true});
      }
    }
    // The overflow arguments move into their Array ahead of everything in the
    // prologue that can throw (a default expression, a type check): the
    // frame's ladder owns the slot, where the caller's `+1`s would strand.
    // `__ARGS__` and a named `*args` are two names for it, so it is built
    // once and both bindings share it.
    fc.chunk_.keeps_args = info.uses_args || !args_rest_name.empty();
    int32_t args_slot = -1;
    if (fc.chunk_.keeps_args) {
      args_slot = fc.alloc_slot(ast, "(args.rest)");
      fc.emit(Op::ArgsRest, args_slot);
    }
    // Bind the declared parameters, now that the captures, `self` and `fn`
    // are in place for a default expression to read. Where a typed param's
    // error reports resolves per call: the common case (no earlier default)
    // on the check's failure path, but from the first default — or `_` sink,
    // whose release can run a drop — onward user code runs inside this loop
    // and would overwrite the caller's position, so those snapshot it here
    // first. The JIT prologue's eagerPosFrom, instruction for instruction.
    {
      size_t eager_from = plans.size();
      for (size_t i = 0; i < plans.size(); ++i)
        if (plans[i].default_expr || plans[i].sink) {
          eager_from = i;
          break;
        }
      for (size_t i = eager_from; i < plans.size(); ++i) {
        if (plans[i].type.empty()) continue;
        plans[i].pos_slot =
            fc.alloc_slot(*plans[i].at, plans[i].name + ".errpos");
        fc.emit(Op::PosSnap, plans[i].pos_slot, fc.def_pos_const(ast),
                plans[i].abi_index);
      }
    }
    // Unpack a destructuring param where it stands among the others, so a
    // later default reads its names: the test-then-bind walks of
    // compile_destructure_assign against the synthetic slot (borrowed — it
    // stays behind as an anonymous drained slot). Every throw anchors at the
    // pattern node (interp/JIT's destructure_mismatch anchor), and the
    // leaves declare immutable frame bindings, cells included.
    size_t next_pat = 0;
    auto unpack_patterns_before = [&](size_t plan) {
      for (; next_pat < pat_params.size() &&
             pat_params[next_pat].before_plan <= plan;
           ++next_pat) {
        const auto& pp = pat_params[next_pat];
        StampGuard pos(fc, *pp.pat);
        TempScope ts(fc);
        std::vector<size_t> fail;
        fc.compile_pattern_test(*pp.pat, pp.slot, fail);
        fc.compile_pattern_bind(*pp.pat, pp.slot, /*subj_owned=*/false, fail,
                                /*is_mut=*/false, /*declares=*/true);
        size_t done = fc.emit(Op::Jump);
        for (size_t ix : fail) fc.patch_to_here(ix);
        fc.emit(Op::DestrErr);
        fc.patch_to_here(done);
      }
    };
    for (size_t i = 0; i < plans.size(); ++i) {
      unpack_patterns_before(i);
      const auto& pl = plans[i];
      if (pl.default_expr) {
        // The slot the prologue left TAG_UNFILLED takes the default's own
        // +1 — the same ownership a passed argument transfers. The frame is
        // not counted yet, so the evaluation counts as one of its own (a
        // default that re-enters its function would otherwise overflow the
        // C stack uncounted); a throw skips the leave and the enclosing
        // frame's restore corrects the count, as in the JIT.
        size_t filled = fc.emit(Op::JumpIfFilled, pl.slot);
        {
          StampGuard pos(fc, *pl.default_expr);
          fc.emit(Op::RecEnter, 0);
          fc.compile_scoped_expr_into(*pl.default_expr, pl.slot);
          fc.emit(Op::RecLeave);
        }
        fc.patch_to_here(filled);
      }
      if (!pl.type.empty()) {
        int32_t ty = fc.type_site(pl.type);
        int32_t ctx = fc.kconst_str(culebra::format("parameter '{}'", pl.name));
        std::vector<size_t> skip;
        fc.emit_type_check_gate(ty, pl.slot, skip);
        if (pl.pos_slot >= 0)
          fc.emit(Op::ChkTypeAt, pl.slot, ty, ctx, pl.pos_slot);
        else
          fc.emit(Op::ChkArg, pl.slot, ty, ctx, pl.abi_index);
        for (size_t ix : skip) fc.patch_to_here(ix);
        // Past the check and past the gate that skips it: whichever route
        // got here, the value satisfies the annotation. When the annotation's
        // tags decide it, the value's tag is one of them for every read below
        // — except in a `mut` parameter, whose reassignment is not re-checked
        // (§14).
        if (!pl.is_mut)
          if (auto t = _culebra_type_tags(pl.type); t.exact)
            fc.emit(Op::ArgTag, pl.slot, t.set);
      }
      if (!pl.is_mut && !pl.sink && !pl.type.empty())
        fc.grant_number(culebra::param_name_node(*pl.at),
                        culebra::resolve::Form::Parameter,
                        annotation_is_number(pl.type));
      if (pl.sink) {
        // `fn (_, x)`: the argument's +1 is dropped rather than bound, so a
        // repeated `_` needs no slot of its own.
        fc.emit(Op::Release, pl.slot);
      } else if (info.captured_locals.contains(pl.name)) {
        // A captured param moves into a fresh cell; the ABI slot stays
        // behind as an anonymous drained one.
        int32_t cslot = fc.alloc_cell_slot(*pl.at, pl.name);
        fc.emit(Op::CellNew, cslot, pl.slot);
        fc.push_binding(culebra::param_name_node(*pl.at),
                        {pl.name, cslot, pl.is_mut, true});
      } else {
        auto& b = fc.push_binding(culebra::param_name_node(*pl.at),
                                  {pl.name, pl.slot, pl.is_mut});
        // The entry check has already refused anything but an instance of
        // this class (a same-shaped different class included), so what the
        // class declares about its fields holds for every read below. Not a
        // `mut` one: the check is the entry's alone, and a reassignment is
        // not re-checked (§14), so the promise would outlive what earns it.
        if (!pl.is_mut && !pl.type.empty()) {
          b.decl_fields = culebra::class_field_types_of(pl.type);
          b.decl_field_classes = culebra::class_field_classes_of(pl.type);
        }
      }
    }
    unpack_patterns_before(plans.size());
    // The overflow Array's names, after the parameters' own.
    if (fc.chunk_.keeps_args) {
      const int32_t aslot = args_slot;
      auto bind_args = [&](const std::string& nm, const peg::Ast& at,
                           int32_t src) {
        int32_t slot = src;
        if (info.captured_locals.contains(nm)) {
          slot = fc.alloc_cell_slot(at, nm);
          fc.emit(Op::CellNew, slot, src);
          fc.push_binding(at, {nm, slot, false, true});
        } else {
          fc.push_binding(at, {nm, slot, false});
        }
      };
      if (info.uses_args && !args_rest_name.empty()) {
        // Both live: the second binding needs a `+1` of its own.
        int32_t second = fc.alloc_slot(ast, "(args.rest.2)");
        fc.emit(Op::MoveRetain, second, aslot);
        bind_args("__ARGS__", ast, aslot);
        bind_args(args_rest_name, *args_rest_at, second);
      } else if (info.uses_args) {
        bind_args("__ARGS__", ast, aslot);
      } else {
        bind_args(args_rest_name, *args_rest_at, aslot);
      }
    }
    // The `**rest` slot last: it is the resolver's alone, so the prologue
    // either adopts the Object it marked or binds a fresh empty one.
    if (rest_slot >= 0) {
      fc.emit(Op::KwRest, rest_slot);
      fc.push_binding(*rest_at, {rest_name, rest_slot, false});
      if (info.captured_locals.contains(rest_name)) {
        int32_t cslot = fc.alloc_cell_slot(*rest_at, rest_name);
        fc.emit(Op::CellNew, cslot, rest_slot);
        fc.scopes_.back().bindings.pop_back();
        fc.push_binding(*rest_at, {rest_name, cslot, false, true});
      }
    }
    // Count the frame, after the parameters bound and their types checked
    // (a TypeError there outranks RecursionError — the interp checks
    // caller-side, before entering the body closure) and before any user
    // code the body runs.
    fc.emit(Op::RecEnter, 1);
    fc.chunk_.counts_frame = true;
    // The field parameters, now bound: what this `new` supplies to the
    // field stores below, wherever they are emitted.
    ProvidedFields provided;
    std::vector<const ParamPlan*> optional_fields;
    for (const auto& pl : plans) {
      if (!pl.is_field || pl.sink) continue;
      const Binding* b = fc.lookup_name(pl.name);
      provided[pl.name] = {b->slot, b->is_cell, pl.optional};
      if (pl.optional) optional_fields.push_back(&pl);
    }
    // A `new` body runs the class's field initializers here — after the
    // parameters bound, before the first body statement (interp's
    // init_instance_fields timing: an arity error leaves no field behind).
    if (mo.field_init_owner) {
      TempScope fts(fc);
      const Binding* fb =
          fc.lookup_name(culebra::field_init_slot_name(*mo.field_init_owner));
      int32_t t = fc.alloc_temp(ast);
      fc.emit(Op::CellGet, t, fb->slot);
      if (mo.finit_params && !mo.finit_params->empty()) {
        // The thunk takes the supplied fields as arguments: a method call
        // whose run is the receiver (+1, as FieldInit's retain) then one
        // value per thunk parameter — the argument where this `new` has
        // one, the unfilled sentinel where it does not.
        int32_t base = fc.next_slot_;
        fc.owned_src(ast, {fc.chunk_.self_slot, /*owned=*/false});
        for (const auto& n : *mo.finit_params) {
          auto it = provided.find(n);
          if (it != provided.end()) {
            fc.emit_provided_read(ast, it->second);
            continue;
          }
          fc.emit(Op::LoadConst, fc.alloc_temp(ast),
                  fc.kconst({TAG_UNFILLED, 0}));
        }
        int32_t r = fc.alloc_temp(ast);
        fc.emit(Op::CallM, r, t, base,
                static_cast<int32_t>(mo.finit_params->size()));
      } else {
        fc.emit(Op::FieldInit, t, fc.chunk_.self_slot);
      }
    } else if (mo.prologue_fields) {
      // The same stores, in this frame instead of a thunk's. A declaration
      // with no initializer only has to put the field there, and a whole
      // culebra frame to do it was the reason declared fields cost MORE than
      // assigning in the constructor — the opposite of what a value type
      // wants (docs/language.md §21). A store's type error reports at the
      // `new`, as a spliced construction's does (emit_inline_body).
      StampGuard pos(fc, ast);
      fc.emit_declared_field_stores(*mo.prologue_fields, provided);
    }
    // `@x?` left out by the caller: the parameter reads as the field the
    // declaration just initialized, so the body never sees the sentinel.
    for (const ParamPlan* pl : optional_fields) {
      const Binding* b = fc.lookup_name(pl->name);
      TempScope fts(fc);
      size_t filled = fc.emit(Op::JumpIfFilled, fc.lazy_probe(*pl->at, *b));
      int32_t v = fc.alloc_temp(*pl->at);
      fc.emit(Op::PropVal, v, fc.chunk_.self_slot, fc.prop_site(pl->name),
              fc.self_field_read_tag(pl->name));
      fc.store_binding(*pl->at, *b, {v, true});
      fc.patch_to_here(filled);
    }
    int32_t rv = fc.alloc_temp(ast);
    if (mo.thunk_fields) {
      // The synthetic field-init thunk's whole body.
      fc.emit_declared_field_stores(*mo.thunk_fields, thunk_provided);
    } else {
      // The body compiles INTO the frame scope rather than a nested one (the
      // JIT's "the body BLOCK is this frame's scope"): its locals belong to
      // the frame, so they are released after the frame's defers run, not
      // before — and the unwind ladder covers them.
      // A generator's body runs when it is first resumed.
      if (culebra::can_be_generator(ast.tag) &&
          culebra::fn_body_has_yield(body)) {
        fc.chunk_.is_generator = true;
        fc.emit_gen_suspend(ast, Op::GenStart, 0);
      }
      fc.predeclare_forward_refs(body);
      fc.compile_body_into(body, rv);
    }
    fc.emit_return_type_check(rv);
    // Frame defers run before the frame scope's releases;
    // `return` emits its own copy.
    if (fc.frame_defer_mark_ >= 0)
      fc.emit(Op::DeferRunTo, fc.frame_defer_mark_);
    fc.pop_scope();
    fc.emit(Op::Ret, rv);
    fc.finalize_chunk();
    prog_.chunks[idx] = std::move(fc.chunk_);
    return idx;
  }

  // One `defer { ... }` body -> one 0-arity chunk (analyze_defer's FuncInfo
  // drives the same capture cells; the thunk's +1 result crosses the ABI
  // like any return and defer_run_to releases it right after the invoke).
  // `return` inside exits only the thunk (interp's flow_discard, the JIT
  // thunk's local ret) — in_function_=true gives exactly that.
  // Its `fn` is the enclosing function's, a free variable like any other
  // (FuncInfo::lowered_frame).
  int32_t compile_defer_chunk(const peg::Ast& ast) {
    return compile_fn_chunk(ast, /*params=*/nullptr, *ast.nodes[0]);
  }

  // `import name from './rel.cul'` — the dependency already ran (the loader
  // orders every module after the ones it imports), so its export Object is
  // in the runtime table under the absolute path both sides spell through
  // resolve_module_path. The name binds immutably here, like the interp's
  // env->initialize, and so does each member the module reads, which the
  // loader names after the path (module_members.h): read out of the
  // namespace first, as `name.member` would read it, declared in the order
  // the resolver declares them.
  void compile_import(const peg::Ast& ast) {
    if (ast.path.empty()) {
      // No module to resolve against: the REPL and a direct eval, in the
      // wording both other engines use.
      throw CulebraError(
          "ImportError",
          "`import` is not supported in this context (REPL or direct "
          "eval); run via `culebra script.cul`",
          static_cast<int>(ast.line), static_cast<int>(ast.column));
    }
    auto canon = culebra::resolve_module_path(
        std::string(ast.nodes[1]->token),
        std::filesystem::path(ast.path).parent_path());
    StampGuard pos(*this, ast);
    int32_t t = alloc_temp(ast);
    emit(Op::ModGet, t, kconst_str(canon.string()));
    for (size_t i = 2; i < ast.nodes.size(); i++) {
      const peg::Ast& name = *ast.nodes[i];
      auto m = compile_property_read(ast, name,
                                     culebra::module_member_of(name.token),
                                     {t, /*owned=*/false});
      bind_pattern_name(ast, name, m.slot, m.owned, /*is_mut=*/false,
                        /*declares=*/true);
    }
    bind_pattern_name(ast, *ast.nodes[0], t, /*src_owned=*/true,
                      /*is_mut=*/false, /*declares=*/true);
  }

  // A dependency module's body is done: collect what its `export` statements
  // name into one Object and hand it to the module table. Read through
  // compile_expr, so a name no statement bound raises the same NameError the
  // interp's extract_export does — at run time, where the read happens.
  void emit_module_export(const peg::Ast& mod) {
    StampGuard pos(*this, mod);
    TempScope temps(*this);  // a statement of its own, after the module's
    int32_t obj = alloc_temp(mod);
    emit(Op::ObjectNew, obj);
    culebra::for_each_export(mod, [&](const peg::Ast& id) {
      auto v = compile_expr(id);
      emit(Op::ObjectSet, obj, owned_src(id, v), name_const(id.token),
           /*mut=*/0);
    });
    emit(Op::ModReg, obj, kconst_str(std::string(mod.path)));
  }

  // An entry module's exports have no importer, so nothing compiles them;
  // the scope agreement check still looks each up where a dependency's
  // would be read.
  void check_entry_exports(const peg::Ast& mod) {
    if (check_)
      culebra::for_each_export(mod, [&](const peg::Ast& id) { lookup_at(id); });
  }

  // An assignment's RHS, with `x: T = e`'s annotation checked the moment the
  // value exists. Every shape the annotation is grammatical on — a
  // declaration, a rebind, a property or index write, `op=`, `??=` — checks
  // the RHS and nothing else: `x: Long += 1.0` throws on the 1.0 even where
  // the sum would be a Long, and a Float sum passes silently (probed on both
  // backends). This is the JIT's compile_rhs lambda, at the one point every
  // caller here already funnels through. `??=` inherits the short-circuit for
  // free, because it compiles its RHS inside the nil branch.
  ExprResult compile_assign_rhs(const peg::Ast& ast,
                                const culebra::AssignmentView& av) {
    auto r = compile_expr(*av.rhs);
    if (!av.type_annotation.empty()) {
      StampGuard pos(*this, ast);
      emit_type_check(lower_annotation(av.type_annotation), r.slot,
                      "assignment");
    }
    return r;
  }

  // Evaluates to the assigned value (interp parity: `let c = if true
  // { let x = 5 }` reads 5) — returned as a borrow of the target slot.
  ExprResult compile_assignment(const peg::Ast& ast) {
    auto av = culebra::view_assignment(ast);
    auto* tgt = culebra::assign_name_target(ast, av);
    if (!tgt) {
      if (av.lvalcnt == 2)
        if (auto v = lowered_target(*ast.nodes[av.lvaloff],
                                    *ast.nodes[av.lvaloff + 1]))
          return compile_lowered_assign(ast, av, *v);
      if (av.lvalcnt > 1) return compile_assign_index(ast, av);
      reject(ast, "non-identifier assignment target");
    }
    // Sink: `let _ = expr` / `_ = expr` binds nothing. The RHS runs for its
    // effects and its value is the assignment's, held by the statement temp
    // that releases it — so a resource written to `_` is dropped where the
    // statement ends, not at the end of the scope. A COMPOUND assignment is
    // not a sink: it reads its target, and nothing ever binds `_`, so it
    // takes the undefined-name path below.
    if (tgt->token == "_" && !av.compound) return compile_assign_rhs(ast, av);
    if (av.compound) return compile_compound_assign(ast, av, *tgt);
    // interp's assign_name: `let` / `mut` declares, and so does a bare write
    // to a name nothing here binds — immutably, in this scope, so a second
    // write refuses. `self` and the stdlib globals are bound already (below).
    const auto name = std::string(tgt->token);
    bool declares = av.is_let || av.is_mut || declares_implicitly(name);
    bool decl_mut = av.is_mut;
    if (declares) {
      // Slot reserved before the RHS so temps stack above it; the name only
      // becomes visible after the RHS (let x = x reads the outer x).
      // A forward reference already gave this name its cell — closures
      // built above hold it, so the declaration fills that cell instead
      // of minting a second one, and the binding stops being lazy.
      if (Binding* pre = predeclared_here(name)) {
        auto rhs = compile_assign_rhs(ast, av);
        fill_predeclared(*tgt, *tgt, *pre, rhs, decl_mut);
        grant_known_chunk(*pre, rhs.chunk);
        grant_known_const(*pre, *av.rhs);
        return read_binding(*tgt, *pre);
      }
      // Re-declaring a captured name in the same scope writes the cell the
      // closures already hold, rather than minting a second one: the interp
      // overwrites the environment's entry, so a closure built before the
      // second declaration reads its value (probed on both backends).
      if (Binding* held = captured_here(name)) {
        auto rhs = compile_assign_rhs(ast, av);
        redeclare_held(*tgt, *held, rhs, decl_mut);
        grant_known_chunk(*held, rhs.chunk);
        grant_known_const(*held, *av.rhs);
        grant_declared_class(*held, *av.rhs, av.type_annotation);
        return read_binding(*tgt, *held);
      }
      // A REPL line's top-level declaration binds in the session, so the
      // next line still finds it — and a redeclaration lands in the very
      // cell the closures of earlier lines hold, which is what makes them
      // read the new value (probed).
      // It is registered before the RHS compiles, and still lazy there, so
      // `let x = x` reads what the name meant before this statement — the
      // store is what changes it, as everywhere else.
      if (repl_top()) {
        Binding& sb = bind_session(*tgt, name);
        store_cell(*tgt, sb.slot, compile_assign_rhs(ast, av));
        note_declaration(*tgt, sb);
        emit_session_decl_bind(sb, decl_mut);
        sb.is_mut = decl_mut;
        sb.lazy = false;
        sb.shadowed_builtin = false;
        return read_binding(*tgt, sb);
      }
      // Stage 3 (spec §15.3): `let [mut] v = <unboxed rhs>`, proven by
      // precheck_value_bindings_at — before this statement, or any other, ever
      // compiled — to stay unboxed for its whole lexical scope. `rhs` is
      // the freshly built run itself (a construction, fold or negation),
      // in its own home slots (alloc_slot, named — released at scope pop
      // like any other local, not swept as a statement temp), so this
      // binding simply adopts them as its slot; nothing to copy.
      if (auto it = value_unboxed_.find(&ast); it != value_unboxed_.end()) {
        const auto& cand = it->second;
        auto rhs = compile_run_versions(*av.rhs);
        assert(rhs.unboxed == cand.layout && rhs.unboxed_class == cand.cls &&
              "precheck_value_bindings_at promised this RHS resolves to v's class");
        Binding b{name, rhs.slot, decl_mut, /*is_cell=*/false};
        b.unboxed_layout = cand.layout;
        b.unboxed_class = cand.cls;
        push_binding(*tgt, std::move(b));
        return {rhs.slot, /*owned=*/false, -1, cand.layout, cand.cls};
      }
      bool cell = info_->captured_locals.contains(name);
      int32_t slot = cell ? alloc_cell_slot(*tgt, name) : alloc_slot(*tgt, name);
      auto rhs = compile_rhs_versions(ast, av);
      if (cell) {
        store_new_cell(*tgt, slot, rhs);
      } else {
        store_into(slot, rhs, /*dst_is_fresh=*/true);
      }
      push_binding(*tgt, {name, slot, decl_mut, cell});
      grant_known_chunk(scopes_.back().bindings.back(), rhs.chunk);
      grant_known_const(scopes_.back().bindings.back(), *av.rhs);
      grant_declared_class(scopes_.back().bindings.back(), *av.rhs,
                           av.type_annotation);
      return read_binding(*tgt, scopes_.back().bindings.back());
    }
    const Binding* b = lookup_or_session(*tgt, name);
    check_write(*tgt, b);
    // Stage 3 (spec §15.3): reassigning a `let mut v` proven unboxed for
    // its whole scope. The RHS compiles into its OWN fresh run (the same
    // splice machinery `v`'s declaration used) and is copied field by
    // field into `v`'s permanent home — the only copy this mechanism ever
    // pays, since every READ of `v` in between (its own reassignment RHS
    // included) reaches those home slots directly, no copy at all. Every
    // reference that reaches this point was independently proven eligible
    // by the whole-scope walk before `v` was ever marked (value_ref_ok,
    // re-derived here by compile_unboxed_value_expr), so there is nothing
    // left to decide — mutability, laziness, shadowing and sessions never
    // apply to a binding this mechanism marks (precheck_value_bindings_at only
    // marks a plain, non-predeclared, non-captured, non-REPL declaration).
    if (b && b->unboxed_layout) {
      return compile_run_versions(*av.rhs, b);
    }
    // `self` is a binding of every frame, and a stdlib global an immutable
    // root-env one, so a write to either is a reassignment even where nothing
    // bound it here — the same ImmutableError, after the RHS has run.
    if (!b) {
      compile_assign_rhs(ast, av);
      StampGuard pos(*this, ast);
      emit(Op::ImmutErr, kconst_str(name));
      int32_t t = alloc_temp(*tgt);
      return {t, true};  // unreachable
    }
    auto r = compile_rhs_versions(ast, av);
    {
      // Runtime ImmutableError, after the RHS ran — matching the interp/JIT
      // order and keeping a never-executed assignment silent. The RHS temp
      // strands like any value abandoned by a throw (conservative backstop).
      StampGuard pos(*this, ast);
      if (!emit_rebind(*tgt, *b, r)) return {b->slot, false};  // unreachable
    }
    return read_binding(*tgt, *b);
  }

  // `x op= e` / `x ??= e` on a plain identifier, the compile_assign_var
  // order: the RHS evaluates first, then the current value loads, the step
  // runs, and only the rebind checks mutability — a step TypeError beats
  // the ImmutableError. `??=` reverses the front half: the current value's
  // nil test gates whether the RHS (and every later check) runs at all.
  ExprResult compile_compound_assign(const peg::Ast& ast,
                                     const culebra::AssignmentView& av,
                                     const peg::Ast& tgt) {
    StampGuard pos(*this, ast);
    if (av.is_let || av.is_mut) {
      // Compile-time like the JIT (the interp raises the same SyntaxError
      // when the statement runs).
      throw CulebraError("SyntaxError",
                         "compound assignment cannot declare a new variable.",
                         static_cast<int>(ast.line),
                         static_cast<int>(ast.column));
    }
    auto base = av.op_base;
    // Only a name that already holds a value has one to step from: a stdlib
    // global does, and at the REPL so does anything the session declared.
    const Binding* b = lookup_or_declared(tgt, std::string(tgt.token));
    check_use(tgt, b);
    bool global = is_stdlib_global(tgt.token) || is_stdlib_namespace(tgt.token);
    if (!b && repl_ && global) b = &bind_session(tgt, std::string(tgt.token));
    if (!b && !global) {
      // Unlike a bare `x = v`, a compound one never declares — it is a
      // NameError. `op=` raises it with the RHS already run (probed); `??=`
      // reads the target before the RHS, so nothing of it runs.
      if (base != "??") compile_assign_rhs(ast, av);
      emit(Op::RaiseErr, 0, kconst_str("NameError"),
           kconst_str(culebra::format(
               "compound assignment on undefined name '{}'", tgt.token)));
      return {alloc_temp(tgt), true};  // unreachable
    }

    // `v op= e` on a whole-scope-unboxed local (spec §15.3 extension):
    // splice the same dunder `v = v op e` would — the whole-scope walk
    // classified this site or the binding would not be marked — then copy
    // the fresh run back into `v`'s home slots, the same shape
    // compile_assignment's reassignment arm uses. Evaluation order is the
    // compound one (RHS first, then the read); for a non-captured local
    // the difference from the desugared form is unobservable. `??=` never
    // marks (its target can never read nil), so it keeps its own arm.
    if (b && b->unboxed_layout && base != "??") {
      Op cop = compound_op(ast, base);
      auto rhs =
          av.type_annotation.empty()
              ? compile_spliced_operand(splice_dunder_for_token(base),
                                        *b->unboxed_class, *av.rhs)
              : compile_assign_rhs(ast, av);
      assert((av.type_annotation.empty() || !rhs.unboxed_class) &&
             "an annotated compound step's RHS must arrive boxed");
      ExprResult cur{b->slot, /*owned=*/false, -1, b->unboxed_layout,
                     b->unboxed_class};
      auto r = try_inline_operator(ast, cur, dunder_for_op(cop), {rhs});
      assert(r && "the whole-scope walk promised this compound step splices");
      return store_unboxed_home(*b, *r);
    }

    if (!b) {
      if (base == "??") {
        // A builtin global never reads nil, so `??=` keeps it and the RHS
        // never runs (the JIT's builtin-compound arm).
        int32_t t = alloc_temp(tgt);
        emit(Op::NsGet, t, kconst_str(tgt.token));
        return {t, true};
      }
      Op op = compound_op(ast, base);
      auto rhs = compile_assign_rhs(ast, av);
      int32_t cur = alloc_temp(tgt);
      emit(Op::NsGet, cur, kconst_str(tgt.token));
      int32_t t = alloc_temp(ast);
      emit(op, t, cur, rhs.slot, /*inplace=*/1);
      // Runtime ImmutableError after the step ran (builtins are immutable
      // root bindings); the step result strands like any throw-abandoned
      // temp (conservative backstop).
      emit(Op::ImmutErr, kconst_str(tgt.token));
      return {t, false};  // unreachable
    }
    return compile_compound_steps(
        ast, av, [&] { return read_binding(tgt, *b); },
        [&](ExprResult r) { emit_rebind(tgt, *b, r); });
  }

  // The steps of `x op= e` / `x ??= e` on a target that holds a value: `read`
  // loads it, and `rebind` writes a value back under the target's own rules.
  ExprResult compile_compound_steps(const peg::Ast& ast,
                                    const culebra::AssignmentView& av,
                                    auto read, auto rebind) {
    if (av.op_base == "??") {
      auto cur = read();
      size_t skip = emit(Op::JumpIfNotNil, cur.slot);
      rebind(compile_assign_rhs(ast, av));
      patch_to_here(skip);
      return read();
    }
    Op op = compound_op(ast, av.op_base);
    auto rhs = compile_assign_rhs(ast, av);
    auto cur = read();
    int32_t t = alloc_temp(ast);
    emit(op, t, cur.slot, rhs.slot, /*inplace=*/1);
    // A Tensor step mutates its receiver and hands back that same handle, so
    // nothing is rebound and the target's `mut` does not gate it: the interp
    // returns before env->assign, and the JIT branches around its rebind.
    // Only the rebinding arm consumes the step's temp; the other leaves it to
    // the statement sweep (emit_rebind's arms are the same shape).
    size_t in_place = emit(Op::JumpIfSame, cur.slot, 0, t);
    rebind(ExprResult{t, true});
    patch_to_here(in_place);
    return read();
  }

  // The binary-operator token table the fold and compound assignment share,
  // so `x op= y` steps with the same op `x = x op y` does; nullopt for any
  // other token.
  static std::optional<Op> binary_op_for_token(std::string_view t) {
    if (t == "|") return Op::BitOr;
    if (t == "^") return Op::BitXor;
    if (t == "&") return Op::BitAnd;
    if (t == "<<") return Op::Shl;
    if (t == ">>") return Op::Shr;
    if (t == "+") return Op::Add;
    if (t == "-") return Op::Sub;
    if (t == "*") return Op::Mul;
    if (t == "/") return Op::Div;
    if (t == "%") return Op::Mod;
    if (t == "@") return Op::MatMul;
    return std::nullopt;
  }

  // The compound-step op table, shared by the scalar and index forms: the
  // fold's operators plus `**` (a right-associative power, not a fold);
  // an operator the table doesn't know is rejected.
  Op compound_op(const peg::Ast& ast, std::string_view base) {
    if (base == "**") return Op::Pow;
    if (auto op = binary_op_for_token(base)) return *op;
    reject(ast, culebra::format("operator '{}='", base));
  }

  // Complex index lvalue: `a[i] = v`, `a[i] op= v`, `a[i] ??= v`, and
  // chains (`n[i][j] = v` — intermediate INDEX / ARGUMENTS postfixes ride
  // the rvalue fold). A range key compiles like any other and falls into
  // the write ops' Long-key check ("expected Long, got Object") — the
  // probed both-backend behavior for `a[1..2] = v`. Evaluation
  // order is the probed both-backend one: RHS first (plain/compound), then
  // the receiver chain, then the key; `??=` evaluates receiver and key,
  // and the RHS only when the current value is nil. Every op is stamped at
  // the assignment node — the receiver head, where both backends anchor
  // every index error (array_set / object_set_any positions included).
  ExprResult compile_assign_index(const peg::Ast& ast,
                                  const culebra::AssignmentView& av) {
    using namespace peg::udl;
    // A `let` / `mut` prefix on a complex target declares nothing: an
    // element or a property write is the same write with or without it (a
    // dict's own key comes out mutable either way, and an immutable one
    // still refuses — probed on both backends), so the prefix is dropped.
    StampGuard pos(*this, ast);
    size_t end = av.lvaloff + static_cast<size_t>(av.lvalcnt) - 1;
    const auto& fin = *ast.nodes[end];
    if (fin.original_tag == "ARGUMENTS"_) {
      // Lint rejects `f() = v` pre-eval on every backend; mirror the
      // JIT's defensive throw (position backfilled by the wrapper there,
      // explicit here).
      throw CulebraError("SyntaxError",
                         "cannot assign to a function call result.",
                         static_cast<int64_t>(ast.line),
                         static_cast<int64_t>(ast.column));
    }
    auto chain_prefix = [&] {
      return compile_lvalue_prefix(ast, av.lvaloff, end);
    };

    if (fin.original_tag == "DOT"_) {
      // `o.k = v` / `o.k op= v` / `o.k ??= v`. The receiver gate and every
      // object_set throw anchor at the assignment statement; the DOT node
      // is the anchor for the two write-context property errors (the
      // namespace typo and the compound miss), packed into a Long const
      // for the ops that need both positions.
      int32_t dotpos = kconst_long(packed_pos(fin));
      if (av.compound && av.op_base == "??") {
        auto recv = chain_prefix();
        // `self.x ??= v` inside an inlined constructor: the field is a slot
        // of the run, read and written in place.
        if (int32_t ix = inline_field_index(recv, fin.token); ix >= 0) {
          size_t skip = emit(Op::JumpIfNotNil, recv.slot + ix);
          store_inline_field(ast, recv, ix, compile_assign_rhs(ast, av));
          patch_to_here(skip);
          return {recv.slot + ix, /*owned=*/false};
        }
        int32_t cur = alloc_temp(ast);
        emit(Op::PropCo, cur, recv.slot, prop_site(fin.token), dotpos);
        size_t skip = emit(Op::JumpIfNotNil, cur);
        auto rhs = compile_assign_rhs(ast, av);
        emit_prop_set(fin, recv.slot, rhs.slot, /*ns_check=*/false);
        store_into(cur, rhs);
        patch_to_here(skip);
        return {cur, true};
      }
      if (av.compound) {
        Op op = compound_op(ast, av.op_base);
        auto compound = [&]() -> ExprResult {
          auto rhs = compile_assign_rhs(ast, av);
          auto recv = chain_prefix();
          // `self.x op= v` inside an inlined constructor: the step reads and
          // writes the run's own slot, through the store's field check.
          if (int32_t ix = inline_field_index(recv, fin.token); ix >= 0) {
            int32_t t = alloc_temp(ast);
            emit(op, t, recv.slot + ix, rhs.slot, /*inplace=*/1);
            store_inline_field(ast, recv, ix, {t, /*owned=*/true});
            return {recv.slot + ix, /*owned=*/false};
          }
          int32_t cur = alloc_temp(ast);
          // `<name>.<field>` reads what compile_property_read's first postfix
          // would: the declared class's promise about the field's tag.
          int32_t tag =
              end == av.lvaloff + 1
                  ? declared_read_tag(*ast.nodes[av.lvaloff], fin.token)
                  : 0;
          emit(Op::PropWr, cur, recv.slot, prop_site(fin.token),
               Chunk::encode_prop_wr({dotpos, static_cast<int8_t>(tag)}));
          int32_t t = alloc_temp(ast);
          emit(op, t, cur, rhs.slot, /*inplace=*/1);
          // No namespace check on the write-back: a namespace's unknown
          // member already fell out of PropWr, and a known one overwrites
          // into its own (immutable) slot — the interp's order. A Tensor step
          // that mutated the receiver in place writes nothing back at all, so
          // an immutable slot does not refuse it (the plain-variable arm above
          // makes the same test).
          size_t in_place = emit(Op::JumpIfSame, cur, 0, t);
          emit_prop_set(fin, recv.slot, t, /*ns_check=*/false);
          patch_to_here(in_place);
          return {t, true};
        };
        return compile_field_write(ast, av, compound);
      }
      auto plain = [&]() -> ExprResult {
        auto rhs = compile_assign_rhs(ast, av);
        auto recv = chain_prefix();
        // `self.x = v` inside an inlined constructor: the field is a slot of
        // the run being built, so the store is a move into it. No object
        // exists to PropSet, and none needs to — this is the write that puts
        // the value where an unboxed instance keeps it. Only a declared field
        // can appear here: the contract check at the class declaration already
        // refused any other name (value_undeclared_self_write_message).
        if (int32_t ix = inline_field_index(recv, fin.token); ix >= 0) {
          assert(recv.unboxed == value_class_of(*recv.unboxed_class)->layout &&
                 "a run is laid out as its own class");
          store_inline_field(ast, recv, ix, rhs);
          return rhs;
        }
        emit_prop_set(
            fin, recv.slot, rhs.slot,
            /*ns_check=*/!write_recv_is_instance(ast, av.lvaloff, end));
        return rhs;
      };
      return compile_field_write(ast, av, plain);
    }
    if (fin.original_tag != "INDEX"_) reject(fin, "property assignment");

    if (av.compound && av.op_base == "??") {
      auto recv = chain_prefix();
      auto key = compile_expr(fin);
      int32_t cur = alloc_temp(ast);
      emit(Op::IndexCo, cur, recv.slot, key.slot);
      size_t skip = emit(Op::JumpIfNotNil, cur);
      auto rhs = compile_assign_rhs(ast, av);
      emit(Op::IndexSet, recv.slot, key.slot, rhs.slot);
      store_into(cur, rhs);
      patch_to_here(skip);
      return {cur, true};
    }
    if (av.compound) {
      Op op = compound_op(ast, av.op_base);
      auto rhs = compile_assign_rhs(ast, av);
      auto recv = chain_prefix();
      auto key = compile_expr(fin);
      int32_t cur = alloc_temp(ast);
      emit(Op::IndexWr, cur, recv.slot, key.slot);
      int32_t t = alloc_temp(ast);
      emit(op, t, cur, rhs.slot, /*inplace=*/1);
      emit(Op::IndexSet, recv.slot, key.slot, t);
      return {t, true};
    }
    auto rhs = compile_assign_rhs(ast, av);
    auto recv = chain_prefix();
    auto key = compile_expr(fin);
    emit(Op::IndexSet, recv.slot, key.slot, rhs.slot);
    return rhs;
  }

  // The receiver-prefix fold shared by every complex lvalue (`a.b[i].c`'s
  // steps before the final set): each intermediate postfix is a plain
  // rvalue read. `?.` cannot appear — the grammar has no safe-navigating
  // lvalue.
  ExprResult compile_lvalue_prefix(const peg::Ast& at, size_t lvaloff,
                                   size_t end) {
    using namespace peg::udl;
    auto recv = compile_expr(*at.nodes[lvaloff]);
    for (size_t i = lvaloff + 1; i < end; ++i) {
      const auto& post = *at.nodes[i];
      if (post.original_tag == "ARGUMENTS"_)
        recv = compile_call_step(at, post, recv);
      else if (post.original_tag == "INDEX"_)
        recv = compile_index_read(at, post, recv);
      else if (post.original_tag == "DOT"_) {
        if (i + 1 < end && at.nodes[i + 1]->original_tag == "ARGUMENTS"_) {
          recv = compile_method_call(at, post, *at.nodes[i + 1], recv);
          ++i;
        } else {
          recv = compile_property_read(at, post, recv);
        }
      } else
        reject(post, "call chain");
    }
    return recv;
  }

  // Whether a plain `<head>.<name> = v` needs the namespace-typo check at
  // all. The check exists for `Math.foo = 1` — a write to a stdlib namespace
  // object — and a receiver the compiler can name as an instance is not one:
  // `self` inside a member, or a name whose declared class says what it
  // holds. The port writes through both on every substep.
  bool write_recv_is_instance(const peg::Ast& place, size_t off, size_t end) {
    using namespace peg::udl;
    if (end != off + 1) return false;
    const peg::Ast& head = *place.nodes[off];
    if (head.tag != "IDENTIFIER"_) return false;
    if (head.token == "self") return true;
    const Binding* b = lookup_at(head);
    return b && b->decl_fields;
  }

  // The final `.name = value` store, shared by the three DOT assignment
  // forms and a PLACE target: the namespace-typo check at the DOT node
  // (plain writes only — a compound/coalesce write-back's member already
  // resolved), the well-known contract's position publish, then PropSet.
  // The value slot keeps its +1, so callers read it as the expression's
  // value; the statement sweep is its releaser.
  void emit_prop_set(const peg::Ast& dot, int32_t recv, int32_t val,
                     bool ns_check) {
    int32_t dotpos = kconst_long(packed_pos(dot));
    if (ns_check) {
      StampGuard dp(*this, dot);
      emit(Op::NsWrChk, recv, 0, kconst_str(dot.token));
    }
    // The insert path's well-known contract throw is positionless; publish
    // the statement position for those four names (compile_object's rule).
    if (culebra::is_well_known_prop(dot.token)) emit(Op::SetOpPos);
    emit(Op::PropSet, recv, val, prop_site(dot.token), dotpos);
  }

  // `(a, p[0], o.k) = e` — parallel assignment. The RHS evaluates once and
  // its elements snapshot into temps (SeqGet) before any target writes, so
  // a target aliasing the RHS still reads the pre-write values; the writes
  // then run left-to-right, and a mid-list throw leaves earlier targets
  // written (both backends' probed order — unlike DESTRUCTURE_ASSIGN's
  // two-phase all-or-nothing). Shape mismatch is the destructure
  // ValueError at the statement, checked before anything writes. A
  // plain-name target follows bare `x = v`, declare included.
  ExprResult compile_place_assign(const peg::Ast& ast) {
    using namespace peg::udl;
    auto pv = culebra::view_place_assign(ast);
    StampGuard pos(*this, ast);
    int32_t rv = alloc_temp(ast);
    store_into(rv, compile_expr(*pv.rhs), /*dst_is_fresh=*/true);
    std::vector<size_t> fail;
    fail.push_back(
        emit(Op::SeqChk, rv, 0, static_cast<int32_t>(pv.count), 0));
    std::vector<int32_t> elems(pv.count, -1);
    for (size_t i = 0; i < pv.count; ++i) {
      const auto& t = *ast.nodes[i];
      if (t.tag != "PLACE"_ && t.token == "_") continue;  // sink: no read
      elems[i] = alloc_temp(t);
      emit(Op::SeqGet, elems[i], rv, static_cast<int32_t>(i));
    }
    write_place_targets(ast, elems);
    size_t done = emit(Op::Jump);
    for (size_t ix : fail) patch_to_here(ix);
    emit(Op::DestrErr);
    patch_to_here(done);
    return {rv, false};
  }

  // A parallel assignment's writes, left to right: one element temp per
  // target in `targets`, -1 for a `_`, which writes nothing. A `let` / `mut`
  // literal destructure binds through here too, declaring.
  void write_place_targets(const peg::Ast& targets,
                           const std::vector<int32_t>& elems,
                           bool is_mut = false, bool declares = false) {
    using namespace peg::udl;
    for (size_t i = 0; i < elems.size(); ++i) {
      const auto& t = *targets.nodes[i];
      if (elems[i] < 0) continue;
      if (t.tag == "PLACE"_) {
        compile_place_target(t, elems[i]);
        continue;
      }
      // Bare name: `x = v` semantics, declare included. The element temp's
      // +1 moves into the binding; an immutable name throws here, after
      // the earlier targets already wrote (left-to-right).
      bind_pattern_name(t, t, elems[i], /*src_owned=*/true, is_mut, declares);
    }
  }

  // `(a, b) = (b, a)`, `let (x, y) = (y, x)`: a destructuring statement whose
  // value nothing reads, with a literal right side of the targets' own count
  // and a name or a place for every target. The Tuple (or Array) it would
  // build is never seen, so its elements go to the targets directly (CPython's
  // BUILD_TUPLE + UNPACK_SEQUENCE peephole, Ruby's newarray + expandarray).
  // Each element is held as its own +1 in a temp, left to right, before the
  // first write, so a target the right side reads still reads the old value,
  // as TuplePush's retain made it. The temps are taken before any element
  // runs, the first element's highest: what the statement still holds when
  // it unwinds (a throw in the right side, an ImmutableError between the
  // writes) is released highest slot first, so in element order, as the
  // Tuple releases it. Nothing can mismatch and no target tests, so there is
  // no DestrErr edge: a typed or nested target tests, and keeps the general
  // path. So does a `_`, whose element would outlive the writes to the
  // statement's end, where the sweep's order is not the Tuple's. False when
  // the statement does not qualify, having emitted nothing.
  bool compile_literal_destructure(const peg::Ast& ast) {
    using namespace peg::udl;
    bool place = ast.tag == "PLACE_ASSIGN"_;
    const peg::Ast* targets = &ast;
    const peg::Ast* rhs = nullptr;
    size_t count = 0;
    bool is_mut = false;
    bool declares = false;
    if (place) {
      auto pv = culebra::view_place_assign(ast);
      rhs = pv.rhs;
      count = pv.count;
    } else {
      auto dv = culebra::view_destructure(ast);
      if (dv.pattern->tag != "TUPLE_PATTERN"_ &&
          dv.pattern->tag != "ARRAY_PATTERN"_)
        return false;
      targets = dv.pattern;
      rhs = dv.rhs;
      count = dv.pattern->nodes.size();
      is_mut = dv.is_mut;
      declares = dv.declares;
    }
    // The literal's elements: a Tuple's are its children, an Array's its
    // SEQUENCE's (a sized `[v](n)` has more children, and never qualifies).
    const peg::Ast* values = rhs;
    if (rhs->tag == "ARRAY"_ && rhs->nodes.size() == 1)
      values = rhs->nodes[0].get();
    else if (rhs->tag != "TUPLE"_)
      return false;
    if (values->nodes.size() != count) return false;
    for (size_t i = 0; i < count; ++i) {
      const auto& t = *targets->nodes[i];
      bool name = t.tag == "IDENTIFIER"_ && !culebra::is_sink_name(t.token);
      if (values->nodes[i]->tag == "SPREAD_ELEM"_ ||
          !(name || (place && t.tag == "PLACE"_)))
        return false;
    }
    StampGuard pos(*this, ast);
    std::vector<int32_t> elems(count);
    for (size_t i = count; i-- > 0;) elems[i] = alloc_temp(*values->nodes[i]);
    for (size_t i = 0; i < count; ++i)
      store_into(elems[i], compile_expr(*values->nodes[i]),
                 /*dst_is_fresh=*/true);
    write_place_targets(*targets, elems, is_mut, declares);
    return true;
  }

  // One PLACE target's write with an element temp as the value — the
  // plain (non-compound) final-set arms of compile_assign_index. The
  // element keeps its +1 through the store (IndexSet/PropSet both
  // retain-feed); the statement sweep frees it.
  void compile_place_target(const peg::Ast& place, int32_t val) {
    using namespace peg::udl;
    if (place.nodes.size() == 2)
      if (auto v = lowered_target(*place.nodes[0], *place.nodes[1]))
        return store_lowered(place, *v, val);
    size_t end = place.nodes.size() - 1;
    const auto& fin = *place.nodes[end];
    if (fin.original_tag == "ARGUMENTS"_) {
      throw CulebraError("SyntaxError",
                         "cannot assign to a function call result.",
                         static_cast<int64_t>(place.line),
                         static_cast<int64_t>(place.column));
    }
    auto recv = compile_lvalue_prefix(place, 0, end);
    if (fin.original_tag == "DOT"_) {
      emit_prop_set(fin, recv.slot, val,
                    /*ns_check=*/!write_recv_is_instance(place, 0, end));
      return;
    }
    if (fin.original_tag != "INDEX"_) reject(fin, "property assignment");
    auto key = compile_expr(fin);
    emit(Op::IndexSet, recv.slot, key.slot, val);
  }

  void compile_for(const peg::Ast& ast) {
    using namespace peg::udl;
    auto fv = culebra::view_for(ast);
    const auto& id = *fv.binding;
    // The iterable runs on the level around the loop (resolve.h).
    predeclare_conditional_decls(*fv.iter);
    // Fast path: `for <ident> in <a>..<b>` and `for <ident> in range(...)`
    // walk a Long counter — a sink included, which is the same loop binding
    // nothing. Everything else — a pattern binding, an unbounded range, any
    // other iterable — opens the protocol.
    if (id.tag == "IDENTIFIER"_ && id.is_token) {
      if (fv.iter->tag == "RANGE"_) {
        auto lay = culebra::decode_range_layout(*fv.iter);
        if (lay.start && lay.end) {
          compile_for_counted_range(
              ast, fv, {lay.start, lay.end, lay.step, lay.inclusive, false});
          return;
        }
      } else if (auto b = range_call_bounds(*fv.iter)) {
        compile_for_counted_range(ast, fv, *b);
        return;
      }
    }
    compile_for_generic(ast, fv);
  }

  // What a counted loop walks: a `..` range's endpoints, or the arguments of
  // a call to the built-in `range` (`start` null for `range(n)`, which counts
  // from 0).
  struct CountedBounds {
    const peg::Ast* start;
    const peg::Ast* end;
    const peg::Ast* step;
    bool inclusive;
    // A call evaluates every argument before range() checks any, so its
    // ChkLongs follow the last one; a `..` checks each endpoint as it
    // compiles (compile_range's order).
    bool is_call;
  };

  // `range(n)`, `range(a, b)`, either with a trailing `step:` — the shapes
  // whose counting range() and a `..` loop share (RangeBounds), when `range`
  // is the stdlib's (calls_stdlib). Any other shape (another arity, another
  // keyword, a splat) stays a call, so range()'s own diagnostics answer it.
  std::optional<CountedBounds> range_call_bounds(const peg::Ast& iter) {
    using namespace peg::udl;
    if (iter.tag != "CALL"_ || !calls_stdlib(iter, "range")) return std::nullopt;
    const auto& args = iter.nodes[1]->nodes;
    size_t positional = args.size();
    const peg::Ast* step = nullptr;
    if (positional > 0 && is_kwarg(*args.back()) &&
        args.back()->nodes[0]->token == "step") {
      step = args.back()->nodes[1].get();
      --positional;
    }
    if (positional < 1 || positional > 2) return std::nullopt;
    for (size_t i = 0; i < positional; ++i)
      if (is_kwarg(*args[i]) || is_kwarg_splat(*args[i])) return std::nullopt;
    const peg::Ast* start = positional == 2 ? args[0].get() : nullptr;
    return CountedBounds{start, args[positional - 1].get(), step, false, true};
  }

  // Walk anything the iterator protocol reaches: an Array/Tuple or a Set's
  // members by index, a String by scalar, and an Object through `iter()` —
  // its own for a user iterator or a generator, the range iterator for a
  // Range, the built-in key iterator otherwise. One cursor run holds all of
  // it, and the loop's scope owns every `+1` in it (see ForSlot).
  void compile_for_generic(const peg::Ast& ast, const culebra::ForView& fv) {
    using namespace peg::udl;
    const auto& id = *fv.binding;
    bool ident = id.tag == "IDENTIFIER"_ && id.is_token;
    bool sink = ident && culebra::is_sink_name(std::string(id.token));
    bool cell =
        ident && !sink && info_->captured_locals.contains(std::string(id.token));

    int32_t broke = alloc_broke_slot(ast, fv.nobreak);
    ForCursor cur = open_for_cursor(ast, *fv.iter);
    int32_t base = cur.base;
    loops_.push_back({next_slot_, {}, {}, broke,
                      scopes_.size(), enter_loop_label(fv.label)});
    step_for_cursor(ast, cur);
    size_t head_ix = cur.head_ix;

    {
      // One scope per iteration, holding the binding and the body's own
      // locals: the ladder that closes it releases the newest first, so the
      // body's resources die before the element and both die before the
      // iterator (docs §18.5).
      DeferScope ds(*this, *fv.body);
      push_scope(ast);
      if (sink) {
        emit(Op::Release, base + kForElem);  // nothing binds it
      } else if (ident) {
        int32_t var = alloc_slot(id, cell ? "(for.val)" : std::string(id.token));
        int32_t bind = cell ? alloc_cell_slot(id, std::string(id.token)) : var;
        emit(Op::Take, var, base + kForElem);
        if (cell) emit(Op::CellNew, bind, var);
        push_binding(id, {std::string(id.token), bind, false, cell});
      } else {
        // A destructuring binding: the leaves retain their own sub-elements,
        // so the element's own `+1` is released once the shape matched. A
        // mismatch is an error leaving the loop, and the unwind ladder
        // closes the iterator on the way out.
        //
        // The bind gets its own temp scope because this one runs per
        // iteration: a nested pattern's intermediate reads a container into a
        // temp and leaves it to the sweep (compile_pattern_bind's contract),
        // and the enclosing statement's sweep fires once for the whole loop —
        // so every iteration but the last stranded that `+1`
        // (`for k, (a, b) in {...}` leaked one object per extra entry).
        StampGuard pos(*this, id);
        TempScope pts(*this);
        std::vector<size_t> fail;
        compile_pattern_test(id, base + kForElem, fail);
        compile_pattern_bind(id, base + kForElem, /*subj_owned=*/false, fail,
                             /*is_mut=*/false, /*declares=*/true);
        size_t ok = emit(Op::Jump);
        for (size_t ix : fail) patch_to_here(ix);
        emit(Op::DestrErr);
        patch_to_here(ok);
        emit(Op::Release, base + kForElem);
      }
      predeclare_forward_refs(*fv.body);
      if (fv.body->tag == "STATEMENTS"_) {
        for (size_t i = 0; i < fv.body->nodes.size(); i++) {
          precheck_value_bindings_at(fv.body->nodes, i);
          compile_statement(*fv.body->nodes[i]);
        }
      } else {
        compile_statement(*fv.body);
      }
      ds.close();
      pop_scope();
    }

    size_t exit_ix = turn_for_cursor(cur);

    auto& lc = loops_.back();
    for (size_t j : lc.continue_jumps) patch_jump(j, head_ix);
    for (size_t j : lc.break_jumps) patch_jump(j, exit_ix);
    loops_.pop_back();
    close_for_cursor(cur);
    // After the iterator is closed and the iteration's slots are gone: the
    // order the other backends run it in.
    compile_nobreak_tail(fv.nobreak, broke);
  }

  // A generic for-in's cursor, in the four pieces a walk is made of: `for`
  // puts a body between the step and the turn, `yield from` a suspension.
  struct ForCursor {
    int32_t base;         // the slot run (ForSlot), in a scope of its own
    size_t head_ix = 0;   // the step: where a turn comes back to
    size_t next_ix = 0;   // its ForNext, patched to the exit
  };

  ForCursor open_for_cursor(const peg::Ast& ast, const peg::Ast& iter) {
    // The iterable is evaluated once, before the loop, on the level around
    // it (a declaration in it outlives the loop), and both the not-iterable
    // error and a broken protocol report there.
    ExprResult iterable = compile_expr(iter);
    push_scope(ast);
    int32_t base = alloc_slot(ast, "(for.disposed)");
    alloc_slot(ast, "(for.iterable)");
    alloc_slot(ast, "(for.set.arr)");
    alloc_slot(ast, "(for.src)");
    alloc_slot(ast, "(for.iter)");
    alloc_slot(ast, "(for.elem)");
    alloc_slot(ast, "(for.kind)");
    alloc_slot(ast, "(for.pos)");
    alloc_slot(ast, "(for.count)");
    alloc_slot(ast, "(for.ptr)");
    alloc_slot(ast, "(for.has_next)");
    alloc_slot(ast, "(for.next)");
    scopes_.back().dispose_base = base;
    for_bases_.push_back(base);
    store_into(base + kForIterable, iterable, /*dst_is_fresh=*/true);
    stamp(iter);
    emit(Op::ForOpen, base);
    return {base};
  }

  void step_for_cursor(const peg::Ast& ast, ForCursor& cur) {
    cur.head_ix = chunk_.code.size();
    // A step's positionless throws report at the statement, not at the
    // iterable expression the open reports at. The position rides in c/d as
    // immediates: the step runs once per iteration, and a positions-table
    // search there is the loop's hottest constant.
    stamp(ast);
    cur.next_ix = emit(Op::ForNext, cur.base, 0,
                       static_cast<int32_t>(pend_line_),
                       static_cast<int32_t>(pend_col_));
    emit(Op::Safepoint);  // the JIT polls at the top of the body
  }

  // Back to the step; returns where the walk leaves once it is drained.
  size_t turn_for_cursor(const ForCursor& cur) {
    emit(Op::Jump, static_cast<int32_t>(cur.head_ix));
    size_t exit_ix = chunk_.code.size();
    patch_jump(cur.next_ix, exit_ix);
    return exit_ix;
  }

  void close_for_cursor(const ForCursor& cur) {
    // The drain and break paths close the iterator here rather than from
    // pop_scope's ladder: this instruction is still inside the scope's own
    // unwind range, so a throwing dispose runs that scope's releases on its
    // way out (the ladder itself sits past the range's end). A `return` and
    // an unwind reach it through the ladder and the cleanup step instead —
    // both from inside the range already — and the run's latch is what keeps
    // the three from closing it twice.
    emit(Op::ForDispose, cur.base);
    for_bases_.pop_back();
    pop_scope();
  }

  // `yield from e`: each element `e` hands out is this generator's next
  // value, its `+1` going from the cursor straight to whoever resumed the
  // frame. Closing at that suspension closes `e`'s iterator on the way out,
  // as a `return` out of a for-in body does.
  void compile_yield_from(const peg::Ast& ast) {
    if (!chunk_.is_generator) reject(ast, "yield from outside a generator body");
    ForCursor cur = open_for_cursor(ast, *ast.nodes[0]);
    step_for_cursor(ast, cur);
    emit_gen_suspend(ast, Op::Yield, cur.base + kForElem);
    turn_for_cursor(cur);
    close_for_cursor(cur);
  }

  void compile_for_counted_range(const peg::Ast& ast,
                                 const culebra::ForView& fv,
                                 const CountedBounds& bounds) {
    using namespace peg::udl;
    const auto& id = *fv.binding;
    // A sink walks the same counter with nothing bound: ForLoop still writes
    // its hidden slot, and no read of it is ever compiled.
    bool sink = culebra::is_sink_name(id.token);
    // A captured loop variable gets a fresh cell each iteration (the
    // interp's per-iteration scope): ForLoop keeps writing a hidden plain
    // slot, and the body opens with a CellNew from it — so every closure
    // made in iteration N holds iteration N's value.
    bool cell = !sink && info_->captured_locals.contains(std::string(id.token));

    int32_t broke = alloc_broke_slot(ast, fv.nobreak);

    // Endpoints evaluate before the binding exists, on the level around the
    // loop (a declaration in one outlives it), in source order, with errors
    // attributed to the range expression — same as both backends. Each is
    // ChkLong'd (a `..` right after it compiles, a call after its last
    // argument): the counter is a Long, and a Float bound is a TypeError
    // rather than something to truncate (`for i in 1.5..3` ran no iterations
    // here, and `by 0.5` walked a step of its own invention). A variable's
    // value is copied out, as a later endpoint may rebind it.
    stamp(*fv.iter);
    auto endpoint = [&](const peg::Ast* e) {
      if (!e) return ExprResult{-1, false};
      ExprResult r = compile_expr(*e);
      if (!r.owned) {
        int32_t t = alloc_temp(*e);
        emit(Op::MoveRetain, t, r.slot);
        r = {t, true};
      }
      if (!bounds.is_call) emit(Op::ChkLong, r.slot);
      return r;
    };
    ExprResult start = endpoint(bounds.start);
    ExprResult end = endpoint(bounds.end);
    ExprResult step = endpoint(bounds.step);
    if (bounds.is_call) {
      for (const auto& r : {start, end, step})
        if (r.slot >= 0) emit(Op::ChkLong, r.slot);
    }

    push_scope(ast);
    int32_t base = alloc_slot(ast, "(for.cur)");
    alloc_slot(ast, "(for.end)");
    alloc_slot(ast, "(for.step)");
    alloc_slot(ast, "(for.done)");
    int32_t var = alloc_slot(id, cell || sink ? "(for.val)"
                                              : std::string(id.token));
    int32_t bind = var;
    if (cell) bind = alloc_cell_slot(id, std::string(id.token));
    if (bounds.start)
      store_into(base + 0, start, /*dst_is_fresh=*/true);
    else
      emit(Op::LoadConst, base + 0, kconst_long(0));
    store_into(base + 1, end, /*dst_is_fresh=*/true);
    if (bounds.step)
      store_into(base + 2, step, /*dst_is_fresh=*/true);
    else
      emit(Op::LoadConst, base + 2, kconst_long(1));
    size_t prep = emit(Op::ForPrep, base);

    if (!sink) push_binding(id, {std::string(id.token), bind, false, cell});
    loops_.push_back({next_slot_, {}, {}, broke,
                      scopes_.size(), enter_loop_label(fv.label)});
    size_t body_ix = chunk_.code.size();
    if (cell) emit(Op::CellNew, bind, var);
    compile_block(*fv.body);
    size_t safepoint_ix = emit(Op::Safepoint);
    patch_jump(prep, chunk_.code.size());
    emit(Op::ForLoop, base, static_cast<int32_t>(body_ix), var,
         bounds.inclusive ? 1 : 0);
    size_t exit_ix = chunk_.code.size();

    auto& lc = loops_.back();
    for (size_t j : lc.continue_jumps) patch_jump(j, safepoint_ix);
    for (size_t j : lc.break_jumps) patch_jump(j, exit_ix);
    loops_.pop_back();
    pop_scope();
    compile_nobreak_tail(fv.nobreak, broke);
  }

  // A loop's `nobreak { … }` tail: run the block unless a break set the
  // flag. Emitted where the loop's own teardown has already happened (the
  // iterator is closed, the iteration's bindings are gone) — the point both
  // other backends run it from.
  void compile_nobreak_tail(const peg::Ast* nobreak, int32_t broke_slot) {
    if (!nobreak) return;
    size_t skip = emit(Op::JumpIfTrue, broke_slot);
    compile_block(*nobreak);
    patch_to_here(skip);
  }

  // The loop a `break` / `continue` jumps to: the innermost one, or the one
  // its label names. Rejects a label no enclosing loop of this chunk carries
  // — including one that only an enclosing *function* carries, since a loop
  // is not a control-flow target across a call.
  LoopCtx* resolve_loop_target(const peg::Ast& ast) {
    std::string_view label = culebra::break_label_of(ast);
    if (label.empty()) return &loops_.back();
    for (auto it = loops_.rbegin(); it != loops_.rend(); ++it)
      if (it->label == label) return &*it;
    reject(*ast.nodes[0], culebra::no_such_loop_label_msg(label));
  }

  // The label a loop introduces, rejecting one that shadows an enclosing
  // loop's — `outer` would then mean two loops in the same nest, and picking
  // the innermost silently is the kind of ambiguity culebra refuses at parse
  // time rather than resolving by rule.
  std::string_view enter_loop_label(const peg::Ast* label) {
    if (!label) return {};
    for (auto& lc : loops_)
      if (lc.label == label->token)
        reject(*label, culebra::duplicate_loop_label_msg(label->token));
    return label->token;
  }

  // The flag slot a loop with a `nobreak` clause needs, cleared before the
  // loop runs; -1 when the loop has no clause.
  int32_t alloc_broke_slot(const peg::Ast& ast, const peg::Ast* nobreak) {
    if (!nobreak) return -1;
    int32_t s = alloc_slot(ast, "(loop.broke)");
    emit(Op::LoadConst, s, kconst_long(0));
    return s;
  }

  void compile_while(const peg::Ast& ast) {
    auto wv = culebra::view_while(ast);
    // The init bindings are evaluated once, before the first condition, and
    // stay live through the `nobreak` tail — hence the scope around it all.
    InitScope init(*this, ast, wv.init);
    predeclare_conditional_decls(*wv.cond);  // once, outside the loop
    int32_t broke = alloc_broke_slot(ast, wv.nobreak);

    // The condition re-evaluates every iteration, so its temps must be
    // swept inside the iteration — and before the exit branch, or a heap
    // temp materialised by the condition would stay live on the exit path.
    // The Bool result survives the sweep in a dedicated slot.
    int32_t cond_slot = alloc_temp(ast);
    size_t top_ix = chunk_.code.size();
    emit(Op::Safepoint);
    {
      size_t base = stmt_temps_.size();
      int32_t slot_base = next_slot_;
      store_into(cond_slot, compile_expr(*wv.cond));
      sweep_temps(base, slot_base);
    }
    size_t exit_jump = emit_test(Op::JumpIfFalse, cond_slot, *wv.cond);

    loops_.push_back({next_slot_, {}, {}, broke,
                      scopes_.size(), enter_loop_label(wv.label)});
    compile_block(*wv.body);
    emit(Op::Jump, static_cast<int32_t>(top_ix));
    size_t exit_ix = chunk_.code.size();
    patch_jump(exit_jump, exit_ix);

    auto& lc = loops_.back();
    for (size_t j : lc.continue_jumps) patch_jump(j, top_ix);
    for (size_t j : lc.break_jumps) patch_jump(j, exit_ix);
    loops_.pop_back();
    compile_nobreak_tail(wv.nobreak, broke);
  }

  // The stdlib names the slice reaches: kBuiltinFns' bare native globals and
  // the lazy source modules' bare functions (`assert_eq`, the matcher family,
  // `replace`), all resolvable through culebra_runtime_namespace_get. The
  // lazy half works because this lane compiles the preamble now, which is
  // what registers the builder closure the resolver invokes. The effects
  // primitives stay out (their lowered declarations are declined outright).
  static bool is_stdlib_global(std::string_view name) {
    return _is_bare_stdlib_fn(name);
  }

  // The namespace VALUES the slice reaches: the natively built ones, taken
  // straight from the resolver's own predicate (the ns groups / wrap.h classes /
  // constant groups) so the two cannot drift, plus the lazy source modules —
  // built on demand by the builder the compiled preamble registered.
  // Which bare names compile to a resolver lookup instead of a binding: the
  // JIT's own answer (`is_builtin_var` — the same predicate the shared
  // free-var analysis was handed), so the two cannot drift. It covers the
  // natively built namespaces, the internal primitive ones the preamble
  // itself calls (`_Time`, `_Canvas`, ...), and the lazy source modules.
  static bool is_stdlib_namespace(std::string_view name) {
    return is_builtin_var(std::string(name));
  }

  // Direct 1-positional-arg call to the unshadowed global `name` — the
  // dedicated-op peephole, mirroring the JIT's own direct emits
  // (stdlib_rt.h), so both compiled lanes skip the resolver + closure
  // invoke for the common shape. `println` takes it because the call is the
  // whole statement; `to_float` because the conversion is two tag tests and
  // the invoke costs more than the work. Every other shape (bare `f()`,
  // wrong arity, kwargs, the name as a value, a shadowing binding) takes the
  // generic NsGet + Call route and the runtime's own diagnostics.
  bool is_direct_global_call(const peg::Ast& ast, std::string_view name) {
    if (!calls_stdlib(ast, name) || ast.nodes[1]->nodes.size() != 1)
      return false;
    const auto& a0 = *ast.nodes[1]->nodes[0];
    return !is_kwarg(a0) && !is_kwarg_splat(a0);
  }

  // `name(...)`, any argument list, whose callee is the stdlib's `name`.
  bool calls_stdlib(const peg::Ast& ast, std::string_view name) {
    using namespace peg::udl;
    return ast.nodes.size() == 2 && ast.nodes[0]->tag == "IDENTIFIER"_ &&
           ast.nodes[0]->token == name &&
           ast.nodes[1]->original_tag == "ARGUMENTS"_ &&
           names_stdlib(*ast.nodes[0]);
  }

  // Whether the bare name `head` is the stdlib's where it stands, settled at
  // compile time — what every peephole that replaces a stdlib call asks.
  // Nothing in scope may bind it, and no earlier input of the session may
  // have declared it (an unresolved name on a line reads the session's cell
  // first). A body compiled before a later line declares the name keeps the
  // stdlib call it was compiled with.
  bool names_stdlib(const peg::Ast& head) {
    return !lookup_at(head) && !session_declared(head.token);
  }

  // `Ns.f(a, b)` at the head of a chain, `Ns` an unshadowed stdlib namespace
  // and `f` a function nsfn_specs lists whose canonical signature admits
  // this positional count: the direct-call shape Op::NsCall compiles
  // (compile_ns_call). Everything else — a keyword, a count the signature
  // refuses, `Ns?.f`, a local named `Ns`, the function read as a value —
  // takes the generic route and the runtime's own diagnostics, exactly as
  // is_direct_global_call's peepholes do.
  const NsFnSpec* ns_call_head(const peg::Ast& ast) {
    using namespace peg::udl;
    if (ast.nodes.size() < 3) return nullptr;
    const auto& head = *ast.nodes[0];
    const auto& post = *ast.nodes[1];
    const auto& args = *ast.nodes[2];
    if (head.tag != "IDENTIFIER"_ || post.original_tag != "DOT"_ ||
        args.original_tag != "ARGUMENTS"_ || has_kwargs(args))
      return nullptr;
    // The table first: every `x.m(args)` chain passes here, and the scope
    // walk and the resolver's string are only worth paying for a row.
    const NsFnSpec* spec = nsfn_lookup(head.token, post.token);
    if (!spec || !names_stdlib(head) || !is_stdlib_namespace(head.token))
      return nullptr;
    const culebra::CanonSig* sig = nsfn_sig(*spec);
    if (!sig) return nullptr;
    auto argc = static_cast<int>(args.nodes.size());
    bool admits = sig->variadic ||
                  (argc >= sig->min_arity && argc <= sig->max_arity);
    return admits ? spec : nullptr;
  }

  // The arguments left to right into one run, then every declared parameter
  // type checked at its argument — after the whole list ran, which is the
  // trampoline's order — then the op. The helper's own errors report at the
  // chain head, where the closure route's dispatch backfilled them.
  ExprResult compile_ns_call(const peg::Ast& at, const peg::Ast& args,
                             const NsFnSpec& spec) {
    StampGuard pos(*this, at);
    const auto* sig = nsfn_sig(spec);
    int32_t argc = static_cast<int32_t>(args.nodes.size());
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    for (int32_t i = 0; i < argc; i++) alloc_temp(*args.nodes[i]);
    for (int32_t i = 0; i < argc; i++)
      store_into(base + i, compile_expr(*args.nodes[i]),
                 /*dst_is_fresh=*/true);
    for (int32_t i = 0; i < argc && i < sig->n_params; i++) {
      const auto& p = sig->params[i];
      if (p.type.empty()) continue;
      StampGuard arg_pos(*this, *args.nodes[i]);
      emit_param_type_check(p.type, base + i, p.name);
    }
    int32_t t = alloc_temp(at);
    emit(Op::NsCall, t, base, static_cast<int32_t>(spec.id), argc);
    return {t, true};
  }

  // --- Unboxed `@value` inlining -------------------------------------------
  //
  // A construction whose class the compiler named (Binding::Known::ctor) and
  // whose class is flat enough to lay out as N slots is compiled AS those N
  // slots: the constructor's body runs here, in this chunk, writing its
  // fields into them. No object, no frame. A method called on such a value
  // is spliced the same way, and its own tail `C.new(...)` is this rule
  // again, so a chain collapses without a separate pass.
  //
  // Whether this is legal is decided before a single instruction is emitted,
  // and a `no` compiles the ordinary boxed way. That is what keeps the two
  // arms honest: no half-inlined state to unwind, no run-time fallback.

  // The member of a class named `name` (its AST), or nullptr. An overload set
  // answers nullptr: two same-named members are a dispatcher, not one body.
  // Asked through the two below, which keep the constructor and the methods
  // apart.
  static const peg::Ast* value_member_ast(const peg::Ast& class_ast,
                                          std::string_view name) {
    size_t dec_end = culebra::first_non_decorator_index(class_ast);
    const peg::Ast* found = nullptr;
    for (size_t i = dec_end + 1; i < class_ast.nodes.size(); i++) {
      auto mv = culebra::view_method(*class_ast.nodes[i]);
      if (mv.is_field || mv.is_typed_field || mv.is_static) continue;
      if (mv.name != name) continue;
      if (found) return nullptr;  // an overload set
      found = class_ast.nodes[i].get();
    }
    return found;
  }
  // Whether the class declares an instance method `name`, one or an
  // overload set: what value_member_ast cannot tell from an absent one.
  static bool class_declares_method(const peg::Ast& class_ast,
                                    std::string_view name) {
    size_t dec_end = culebra::first_non_decorator_index(class_ast);
    for (size_t i = dec_end + 1; i < class_ast.nodes.size(); i++) {
      auto mv = culebra::view_method(*class_ast.nodes[i]);
      if (!mv.is_field && !mv.is_typed_field && !mv.is_static && mv.name == name)
        return true;
    }
    return false;
  }
  // Whether a type annotation is known to pass every instance of
  // `class_name` whatever its fields hold: the class itself (its type
  // arguments, if written, are not checked), or Any. Only such an annotation
  // may stand over a run, which has no instance for the check a boxed value
  // gets; others that would pass too (`C?`, a union, a trait) keep it boxed.
  static bool annotation_admits_class(std::string_view annotation,
                                      std::string_view class_name) {
    return culebra::parse_generic_head(annotation).outer == class_name ||
           annotation == "Any";
  }
  static const peg::Ast* value_ctor_ast(const peg::Ast& class_ast) {
    return value_member_ast(class_ast, "new");
  }
  // An instance method: `new` is the class's, so `v.new(...)` is no step a
  // run can take (a boxed instance says it is not a method).
  static const peg::Ast* value_method_ast(const peg::Ast& class_ast,
                                          std::string_view name) {
    return name == "new" ? nullptr : value_member_ast(class_ast, name);
  }

  // The plain positional parameters of a member, or nullopt when its
  // signature has a shape an inlined site does not reproduce: a default, a
  // destructuring pattern, `*args`, `**rest`, or a keyword-only run. Each is
  // refused rather than handled because each is machinery whose whole point
  // is the call boundary being removed here.
  // A required field parameter (`new(@x)`) is a plain parameter plus a
  // store into the run, so it splices; `@x?` is an optional one, refused
  // with the defaults.
  // `type` is lowered as the boxed frame's prologue lowers it.
  struct InlineParam {
    const peg::Ast* at;
    std::string name;
    std::string type;
    bool field = false;
  };
  std::optional<std::vector<InlineParam>> inline_params(
      const peg::Ast& member) const {
    std::vector<InlineParam> out;
    const peg::Ast* params = culebra::view_method(member).params;
    if (!params) return out;
    const auto* type_params = analysis_.type_params_in(member);
    for (const auto& pn : params->nodes) {
      auto pv = culebra::view_parameter(*pn);
      if (pv.is_kw_only_sep || pv.is_args_rest || pv.is_kwargs_rest ||
          pv.pattern || pv.default_value || pv.is_optional)
        return std::nullopt;
      out.push_back({pn.get(), std::string(pv.name),
                     lower_annotation(pv.type_annotation, type_params),
                     pv.is_field});
    }
    return out;
  }

  // A splice binds arguments to parameters by position (bind_inline_params),
  // so a keyword argument — which the boxed call resolves by name — sends
  // the call down the boxed path instead.
  static bool positional_args_match(const std::vector<InlineParam>& ps,
                                    const peg::Ast& args) {
    return ps.size() == args.nodes.size() && !has_kwargs(args);
  }

  // What an unboxed value is left as: by a chain of steps over it
  // (chain_end), or by a member's body spliced in (inline_body_end). The two
  // ways of staying unboxed are different answers, not one: a scalar is an
  // ordinary value any consumer takes, and a run is N slots only a consumer
  // that asked for one can take (a write's copy-back, an operator's
  // operand, a member's own tail). There is no reification, so a caller
  // that reads one as the other lays a value out wrong rather than
  // declining.
  enum class ChainEnd {
    Declined,  // something needs an object: the whole thing compiles boxed
    Scalar,    // a field read, or a member whose value is not its class
    Run,       // still holding the instance
  };

  // Whether a member's body may be compiled into this chunk. The hygiene
  // half of the question — the half that makes this a correctness rule
  // rather than a heuristic: the body is compiled by THIS compiler and
  // declares its locals against THIS chunk's analysis, yet every name it
  // reads must mean what it meant where it was written. The answer is the
  // member's alone: nothing the landing site declares enters it, so asking
  // ahead (a whole-scope walk) and asking at the splice cannot disagree.
  //
  // `class_ast`/`class_name`/`layout` are the class this member belongs to:
  // what the body's own name is read as (InMember), and what the
  // receiver-shape check below asks about.
  bool inline_body_ok(const peg::Ast& member, bool is_ctor,
                      const peg::Ast& class_ast, std::string_view class_name,
                      const std::vector<std::string>* layout) {
    return inline_body_end(member, is_ctor, class_ast, class_name, layout) !=
           ChainEnd::Declined;
  }

  // The same question with what the spliced body leaves in the answer: a
  // run when it is a constructor (the instance it filled) or its tail is a
  // construction chain of its own class that ends still holding the
  // instance, which is the shape every `@value` operator has; a scalar for
  // any other tail. The tail naming its class is not enough: `C.new(...).x`
  // builds one and yields a scalar. Everything that sizes a member's result
  // (a run or one slot) reads it here, off the one walk that also decides
  // whether the body splices at all, so they cannot size it differently —
  // and a tail that chains through other members is walked once per member,
  // not once per question.
  ChainEnd inline_body_end(const peg::Ast& member, bool is_ctor,
                           const peg::Ast& class_ast,
                           std::string_view class_name,
                           const std::vector<std::string>* layout) {
    using namespace peg::udl;
    Lookahead ahead(*this);
    auto mv = culebra::view_method(member);
    if (!mv.body) return ChainEnd::Declined;
    const auto& body = **mv.body;
    if (!culebra::is_straightline_body(body)) return ChainEnd::Declined;
    if (culebra::value_body_has_nested_fn(body)) return ChainEnd::Declined;
    // A method's `self.x = v` is the freeze's ImmutableError on a boxed
    // instance; a constructor's is the point.
    if (!is_ctor && culebra::value_body_writes_self(body)) return ChainEnd::Declined;
    auto it = analysis_.func_info.find(&member);
    if (it == analysis_.func_info.end()) return ChainEnd::Declined;
    const FuncInfo& fi = it->second;
    // No local of this body may live in a cell: that decision belongs to the
    // callee's analysis, and the emitters consult `info_`, which stays this
    // chunk's. With no nested closure there is nothing to capture, so the
    // set being empty is the check rather than a swap.
    if (!fi.captured_locals.empty()) return ChainEnd::Declined;
    // Every name the body reads must be one a splice can answer where it
    // lands (MemberFrame). A free variable is the program's, which the
    // landing site may not see at all, or may see another of: a `Math` of
    // the program's own over the stdlib's, a function a UFCS call names.
    // Refused. What is left, with no free variable, the body's identifiers
    // say directly (a stdlib NAMESPACE is not a variable, so no list of
    // variables names it): the receiver, the class's own name, a parameter,
    // a body-local `let`/`mut` declared earlier in the same statement list
    // (walked scope-aware below — `Vector2.length()`'s `let x = self.x` is
    // the shape this exists for), or a stdlib global/namespace.
    if (!fi.free_vars.empty()) return ChainEnd::Declined;
    // `fn` is no namespace, though the predicate below files it with them:
    // it is the frame's own handle, and spliced it would be the landing
    // frame's.
    if (fi.uses_fn) return ChainEnd::Declined;
    auto ps = inline_params(member);
    if (!ps) return ChainEnd::Declined;
    bool ok = true;
    auto check_name = [&](std::string_view n) {
      if (!ok || n == "self" || n == fi.own_name) return;
      for (const auto& p : *ps)
        if (p.name == n) return;
      if (is_stdlib_global(n) || is_stdlib_namespace(n)) return;
      ok = false;
    };
    walk_identifiers_scoped(**mv.body, {}, check_name);
    if (!ok) return ChainEnd::Declined;
    // The name check above only asks WHICH names the body reads — it says
    // nothing about HOW they are used, and `self`
    // (plus the class's own name) is not an ordinary value inside a spliced
    // body: it is the unboxed run's marker. Handed to a consumer this
    // splice machinery never taught to look for `.unboxed` — a bare
    // argument, a print, a comparison, a return, a container element — that
    // marker's slot is read as if it held a tagged Value, when it actually
    // holds a raw field scalar. Found by spiking Stage 3 (project memory,
    // `project_value_type_spec`): `show() { println(self) }` passed
    // hygiene and inlined, and printed just `self.x`. So every occurrence
    // of `self` or the class's own name must be checked structurally too,
    // not just by name.
    if (!checking_inline_body_.insert(&member).second) return ChainEnd::Declined;
    struct Guard {
      std::set<const peg::Ast*>& s;
      const peg::Ast* m;
      ~Guard() { s.erase(m); }
    } guard{checking_inline_body_, &member};
    InMember env(*this, member, class_ast);
    auto refs_ok = [&](const peg::Ast& n) {
      return receiver_refs_stay_unboxed(n, fi.own_name, class_ast, class_name,
                                        layout);
    };
    if (is_ctor)
      return refs_ok(body) ? ChainEnd::Run : ChainEnd::Declined;
    const peg::Ast* tail = &body;
    if (body.tag == "STATEMENTS"_) {
      if (body.nodes.empty()) return ChainEnd::Scalar;
      for (size_t i = 0; i + 1 < body.nodes.size(); i++)
        if (!refs_ok(*body.nodes[i])) return ChainEnd::Declined;
      tail = body.nodes.back().get();
    }
    if (!is_own_construction(*tail, fi.own_name))
      return refs_ok(*tail) ? ChainEnd::Scalar : ChainEnd::Declined;
    ChainEnd end = own_construction_end(*tail, fi.own_name, class_ast,
                                        class_name, layout);
    // A run leaves no value for the return type's check (emit_inline_body
    // makes it on a scalar), so it may stand only under one every instance
    // passes.
    auto rt = member_return_type(member);
    if (end == ChainEnd::Run && !rt.empty() &&
        !annotation_admits_class(rt, class_name))
      return ChainEnd::Declined;
    return end;
  }

  // A member's declared return type as its boxed frame checks it, lowered
  // against the Generic parameters in its scope (compile_fn_chunk_impl), or
  // empty.
  std::string member_return_type(const peg::Ast& member) const {
    auto rt = culebra::view_method(member).return_type;
    if (rt.empty()) return {};
    return lower_annotation(rt, analysis_.type_params_in(member));
  }

  // A flat `@value` class's identity: the outer name off its declaration
  // head, and the layout its declaration was given
  // (FnAnalysis::value_layouts). nullopt when the class is not a flat one —
  // the common answer, and the decline every caller makes. `name` points
  // into the class AST's own token, so it outlives any caller here.
  struct ValueClass {
    std::string_view name;
    const std::vector<std::string>* layout;
  };
  std::optional<ValueClass> value_class_of(const peg::Ast& cls) const {
    auto it = analysis_.value_layouts.find(&cls);
    if (it == analysis_.value_layouts.end()) return std::nullopt;
    size_t dec_end = culebra::first_non_decorator_index(cls);
    auto name = culebra::parse_generic_head(cls.nodes[dec_end]->token).outer;
    return ValueClass{name, &it->second.fields};
  }

  // Whether `dunder` on `cls` can be spliced as an operator: the member
  // exists, takes `arity` arguments, is eligible to inline AND leaves a run
  // of its own class (inline_body_end). That last clause is
  // what makes every consumer's shape assumption true by construction —
  // the fold's accumulator, a write's copy-back, and a trailing chain's
  // field read all treat the result as an N-slot run, and a dunder
  // returning a scalar would hand them one slot with N assumed (found
  // live: a scalar `__add__` under `(a + b).x` read the slot BEFORE the
  // result, and as a write RHS would have copied N slots out of one).
  bool dunder_splice_ok(std::string_view dunder, size_t arity,
                        const peg::Ast& cls, std::string_view class_name,
                        const std::vector<std::string>* layout) {
    const peg::Ast* m =
        dunder.empty() ? nullptr : value_method_ast(cls, dunder);
    if (!m) return false;
    auto ps = inline_params(*m);
    return ps && ps->size() == arity &&
           inline_body_end(*m, /*is_ctor=*/false, cls, class_name, layout) ==
               ChainEnd::Run;
  }

  // One operator token's worth of the question, shared between a fold's
  // per-operator scan and the compound-assignment classification (`v += e`
  // splices the same dunder `v = v + e` would).
  //
  // While a round decides, a question asked outside any member body is
  // answered through the round's cache (round_splices_, SpliceCache's
  // comment); one asked from inside a member body asks for real, holding
  // whatever recursion guards it holds.
  bool dunder_splices(std::string_view dunder, const peg::Ast& cls,
                      std::string_view class_name,
                      const std::vector<std::string>* layout) {
    auto ask = [&] {
      return dunder_splice_ok(dunder, 1, cls, class_name, layout);
    };
    if (!round_splices_ || !member_frames_.empty()) return ask();
    auto key = std::pair{&cls, dunder};
    if (auto it = round_splices_->find(key); it != round_splices_->end())
      return it->second;
    bool ok = ask();
    round_splices_->emplace(key, ok);
    return ok;
  }

  // The splice-able operator tokens, and the dunder each one reaches; empty
  // for every other token, which `dunder_splice_ok` then declines. The one
  // place this whitelist is written — an operand's own eligibility
  // (`compile_spliced_operand`) and a walk's (`consumer_operand_ok`) ask
  // the same question, and the three answering it from their own copy of
  // the token set is how they would come to disagree.
  static std::string_view splice_dunder_for_token(std::string_view t) {
    if (t == "+") return dunder_for_op(Op::Add);
    if (t == "-") return dunder_for_op(Op::Sub);
    if (t == "*") return dunder_for_op(Op::Mul);
    if (t == "/") return dunder_for_op(Op::Div);
    if (t == "%") return dunder_for_op(Op::Mod);
    if (t == "@") return dunder_for_op(Op::MatMul);
    return {};
  }

  // An ADDITIVE/MULTIPLICATIVE fold as the splices read it: the operand
  // whose class answers first (`head`), then each operator as the dunder
  // it reaches and the operand it hands that dunder. The one place a fold
  // is read so: every lookahead, walk and emitter of a fold takes its head
  // and steps from here, never from the nodes.
  //
  // Written left to right, that is operand[0], then each token's dunder.
  // `k op v ...` with `k` a number (static_number) and `v` a run is
  // answered by `v` instead: a number has no operator methods, so of the
  // methods the boxed dispatch asks (arith_asks), the first `v` has answers
  // (`k * v` is `v.__rmul__(k)`, or `v.__mul__(k)` with no `__rmul__`).
  // The head is `v`, the first step that dunder with `k`, and `k` is
  // evaluated after `v`. That is not observable only because `v` is a bare
  // name: reading one has no effect, while `k` may throw (`1 / 0`) before
  // anything else of the fold runs.
  struct FoldStep {
    std::string_view dunder;  // empty for a token nothing splices
    const peg::Ast* operand;
  };
  struct FoldSteps {
    const peg::Ast* head;
    std::vector<FoldStep> steps;
  };
  FoldSteps fold_steps(const peg::Ast& fold) {
    assert(fold.nodes.size() >= 3 && "a fold has an operator");
    FoldSteps f{fold.nodes[0].get(), {}};
    size_t from = 1;
    if (auto r = reflected_first(fold)) {
      f.head = fold.nodes[2].get();
      f.steps.push_back({*r, fold.nodes[0].get()});
      from = 3;
    }
    for (size_t i = from; i + 1 < fold.nodes.size(); i += 2)
      f.steps.push_back({splice_dunder_for_token(fold.nodes[i]->token),
                         fold.nodes[i + 1].get()});
    return f;
  }
  // fold_steps' reflected head: the dunder `v` answers `k op v` with, when
  // `k` is a number and `v` a run outside any member body (whose `self`
  // the receiver rules govern). nullopt for a fold read left to right.
  //
  // Of arith_asks' asks the first on the right operand is its reflected
  // method, and the class answers it if it declares it, an overload set
  // included (dunder_splices then declines that). A class that does not
  // declare it may still answer it with a trait's default, which only the
  // run time knows, so a later ask is never taken for the one that answers.
  std::optional<std::string_view> reflected_first(const peg::Ast& fold) {
    using namespace peg::udl;
    const peg::Ast& v = *fold.nodes[2];
    if (!member_frames_.empty() || v.tag != "IDENTIFIER"_ || v.token == "self")
      return std::nullopt;
    const peg::Ast* cls = run_class_named(v);
    if (!cls || !static_number(*fold.nodes[0])) return std::nullopt;
    auto op = binary_op_for_token(fold.nodes[1]->token);
    auto s = op ? special_for_op(*op) : std::nullopt;
    if (!s) return std::nullopt;
    for (auto [right, m] : arith_asks(*s)) {
      if (!right) continue;  // a number has no methods of its own
      std::string_view name = special_name(m);
      return class_declares_method(*cls, name) ? std::optional(name) : std::nullopt;
    }
    return std::nullopt;
  }

  // Whether every step of a fold reaches a splice-able dunder on `cls`.
  // `cls` is already settled by the caller (the head proven to BE `cls`),
  // so this only asks the dunders.
  bool fold_steps_splice_ok(const FoldSteps& f, const peg::Ast& cls,
                            std::string_view class_name,
                            const std::vector<std::string>* layout) {
    for (const auto& s : f.steps)
      if (!dunder_splices(s.dunder, cls, class_name, layout)) return false;
    return true;
  }

  // The same question for UNARY_MINUS's own `__neg__`: exists, is eligible,
  // takes no argument. `fold_steps_splice_ok`'s one-operator cousin.
  bool neg_operator_splice_ok(const peg::Ast& cls, std::string_view class_name,
                              const std::vector<std::string>* layout) {
    return dunder_splice_ok("__neg__", 0, cls, class_name, layout);
  }

  // `Own.new(args)` and the chain after it, inside a member body: how it
  // ends, with a run meaning one of the member's own class.
  // construction_chain only proves the CHAIN's own shape (the ctor and any
  // trailing field/method steps) — the arguments are a separate subtree it
  // never looks inside, so a receiver reference nested in them
  // (`Self.new(self.x + o.x, ...)`, the exact shape every landed operator
  // body uses) is checked here.
  ChainEnd own_construction_end(const peg::Ast& node,
                                std::string_view own_name,
                                const peg::Ast& class_ast,
                                std::string_view class_name,
                                const std::vector<std::string>* layout) {
    using namespace peg::udl;
    auto chain = construction_chain(node);
    if (!chain) return ChainEnd::Declined;
    for (size_t i = chain->args; i < node.nodes.size(); i++)
      if (node.nodes[i]->original_tag == "ARGUMENTS"_)
        for (const auto& a : node.nodes[i]->nodes)
          if (!receiver_refs_stay_unboxed(*a, own_name, class_ast, class_name,
                                          layout))
            return ChainEnd::Declined;
    return chain->cls == &class_ast ? chain->end : ChainEnd::Scalar;
  }

  // Whether every occurrence of `self`, or of the class's own name
  // (`own_name` — empty when the body has none, e.g. a ctor never needs it),
  // is consumed only by a shape this splice mechanism already knows how to
  // keep unboxed. The two names are NOT interchangeable here even though
  // `inline_body_ok`'s hygiene check treats them alike: `self.field` /
  // `self.method(...)` is a chain over the RECEIVER's own run (scanned from
  // index 1, chain_end's rule), while `OwnName.new(args)` is a
  // fresh CONSTRUCTION using the class's name as a callee — the exact shape
  // `construction_chain` already validates end to end, so it is asked
  // directly rather than re-walked here (an earlier version of this
  // function conflated the two: scanning `OwnName.new(...)` from index 1
  // reads its DOT step as "call method literally named `new`" and asks
  // `inline_body_ok` about the constructor with `is_ctor=false`, which
  // declines on sight — every construction inside every operator body was
  // silently un-inlining before this split). Beyond those two chain heads,
  // the only other eligible shape is the first operand of a fold whose
  // operators all resolve to a splice-able dunder. Anywhere else — a bare
  // argument, a return value, a print, a comparison, a container element —
  // this returns false, and the whole member declines to inline.
  // `checking_inline_body_` (set by the caller, `inline_body_ok`) is what
  // keeps a self-referential operator (`__add__(o) { self + o }`, whose
  // fold-operand check below asks `inline_body_ok` about `__add__` again)
  // from recursing this analysis without bound.
  bool receiver_refs_stay_unboxed(const peg::Ast& node,
                                  std::string_view own_name,
                                  const peg::Ast& class_ast,
                                  std::string_view class_name,
                                  const std::vector<std::string>* layout) {
    using namespace peg::udl;
    auto is_self_or_own = [&](std::string_view n) {
      return n == "self" || (!own_name.empty() && n == own_name);
    };
    if (declares_own_names(node))
      return true;  // inline_body_ok already declines a body with one of
                     // these at all (value_body_has_nested_fn); kept only
                     // for parity with walk_identifiers' own stop condition
    if (node.original_tag == "DOT"_ || node.original_tag == "SAFE_DOT"_)
      return true;  // a member name, not a value reference
    if (node.tag == "CALL"_ && !node.nodes.empty() &&
        node.nodes[0]->tag == "IDENTIFIER"_) {
      // Either ending is one this body can compile: a scalar anywhere, a
      // run as the member's own tail (inline_body_end) and boxed anywhere
      // else.
      if (is_own_construction(node, own_name))
        return own_construction_end(node, own_name, class_ast, class_name,
                                    layout) != ChainEnd::Declined;
      if (node.nodes[0]->token == "self") {
        if (chain_end(node, 1, class_ast, class_name, layout) !=
            ChainEnd::Scalar)
          return false;
        for (size_t i = 1; i < node.nodes.size(); i++)
          if (node.nodes[i]->original_tag == "ARGUMENTS"_)
            for (const auto& a : node.nodes[i]->nodes)
              if (!receiver_refs_stay_unboxed(*a, own_name, class_ast,
                                              class_name, layout))
                return false;
        return true;
      }
    }
    // A fold or negation with bare `self`/the class's own name as its
    // operand is NOT classified here, deliberately: inside a body there is
    // no consumer for the run it would produce. A member's out slot is a
    // run only for a `C.new(...)` tail (inline_body_end), a body-internal
    // fold-headed chain has no lookahead to consume it
    // (try_inline_run_headed_chain resolves operand[0] through a Binding, which
    // `self` never has), and anything else — an argument, a print, a field
    // store — expects a tagged Value. So a bare `self + o` / `-self` falls
    // through to the identifier check below and declines the member, which
    // compiles every consumer of it on the ordinary boxed path (found
    // live: `addp(o) { self + o }` returned its own first FIELD, `-self`
    // reached `Op::Neg` on one, `println(self + o)` printed one, and
    // `(self + o).len()` raised a TypeError — all four while these shapes
    // still classified context-free).
    // `self.<declared field> = rhs`: the point of a constructor (a non-ctor
    // body writing self already declined earlier, in inline_body_ok's
    // value_body_writes_self check, so reaching this shape here always
    // means a ctor). The lvalue chain is NOT a CALL node — the grammar
    // flattens it straight into the ASSIGNMENT's own children (see
    // find_value_self_writes, which this mirrors) — so without this case
    // the generic fallback below would walk into the bare `self` here and
    // wrongly flag it as an unclassified occurrence, declining every
    // constructor's own field-store lines.
    if (node.tag == "ASSIGNMENT"_) {
      auto av = culebra::view_assignment(node);
      if (av.lvalcnt == 2) {
        const auto& head = *node.nodes[av.lvaloff];
        const auto& post = *node.nodes[av.lvaloff + 1];
        if (head.tag == "IDENTIFIER"_ && head.token == "self" &&
            post.original_tag == "DOT"_ &&
            std::find(layout->begin(), layout->end(), post.token) !=
                layout->end())
          return !av.rhs || receiver_refs_stay_unboxed(*av.rhs, own_name,
                                                        class_ast, class_name,
                                                        layout);
      }
    } else if (node.tag == "PLACE_ASSIGN"_) {
      bool ok = true;
      culebra::for_each_place_target(
          node,
          [&](const peg::Ast& t) {
            if (!ok) return;
            auto pav = culebra::view_place_as_assignment(t);
            if (pav.lvalcnt == 2) {
              const auto& head = *t.nodes[0];
              const auto& post = *t.nodes[1];
              if (head.tag == "IDENTIFIER"_ && head.token == "self" &&
                  post.original_tag == "DOT"_ &&
                  std::find(layout->begin(), layout->end(), post.token) !=
                      layout->end())
                return;  // a declared-field write target: the point
            }
            if (!receiver_refs_stay_unboxed(t, own_name, class_ast,
                                            class_name, layout))
              ok = false;
          },
          [](const peg::Ast&) {});
      if (!ok) return false;
      return node.nodes.empty() ||
             receiver_refs_stay_unboxed(*node.nodes.back(), own_name,
                                        class_ast, class_name, layout);
    }
    // A bare, unclassified occurrence: not a shape this mechanism can keep
    // unboxed, so it cannot be handed to whatever this is.
    if (node.tag == "IDENTIFIER"_ && is_self_or_own(node.token)) return false;
    for (const auto& n : node.nodes)
      if (!receiver_refs_stay_unboxed(*n, own_name, class_ast, class_name,
                                      layout))
        return false;
    return true;
  }

  // What one whole-scope walk is about: the binding's name, the flat
  // `@value` class it would hold, and whether writes to it may classify
  // (a plain `let`'s cannot — see `precheck_value_bindings_at`).
  //
  // `live` is the other bindings of the same statement list this walk may
  // ASSUME will also end up unboxed. It is what lets `p = p + v * DT`
  // classify `v`'s occurrence: whether that operand may be a run depends on
  // whether `p` is a run, and `p`'s own eligibility can depend on `v`'s the
  // same way. The two are settled together, by iterating every candidate to
  // a fixed point with all of them assumed eligible and dropping any whose
  // walk then fails (`precheck_value_bindings_at`) — so an assumption that does
  // not hold takes its dependents down with it before anything compiles.
  // nullptr when there is no such set to consult (a spliced dunder's
  // parameter, whose body is not a statement list).
  //
  // A round's SpliceCache memoises "does this token splice on this class",
  // which a round asks over and over: once per operator of every statement,
  // for every candidate, on every pass. The answer cannot change while a
  // round runs — nothing compiles in between, and `inline_body_ok` asks the
  // member alone — but it is NOT a property of
  // `(class, token)` in general: a re-entrant ask returns false from
  // `inline_body_ok`'s recursion guard. The cache is therefore owned by
  // the round (round_splices_) and consulted only for a question asked
  // outside any member body; a nested question (a spliced dunder's
  // parameter, a member's own body) asks for real, holding whatever guards
  // it holds.
  using SpliceCache = std::map<std::pair<const peg::Ast*, std::string_view>,
                               bool>;
  // A round's candidates still assumed eligible, by name, with the
  // declaration that binds each: an occurrence after that declaration
  // means the candidate (run_class_named). The walks (ValueWalk::live) and
  // the lookahead (assumed_runs_) read this one map.
  struct AssumedRun {
    const peg::Ast* cls;
    const peg::Ast* decl;
  };
  using AssumedRuns = std::map<std::string, AssumedRun, std::less<>>;
  struct ValueWalk {
    std::string_view name;
    const peg::Ast* cls;
    std::string_view class_name;
    const std::vector<std::string>* layout;
    bool writes_ok;
    const AssumedRuns* live = nullptr;
  };

  // `dunder_splices` for one walk's class.
  bool operator_splices(std::string_view dunder, const ValueWalk& w) {
    return dunder_splices(dunder, *w.cls, w.class_name, w.layout);
  }

  // A fold's steps for one walk: each dunder splices, and each operand is
  // one its dunder's parameter takes (consumer_operand_ok).
  bool fold_steps_ok(const FoldSteps& f, const ValueWalk& w) {
    return fold_steps_splice_ok(f, *w.cls, w.class_name, w.layout) &&
           std::ranges::all_of(f.steps, [&](const FoldStep& s) {
             return consumer_operand_ok(s.dunder, *s.operand, w);
           });
  }

  // Whether `node` — a fold/negation rooted at `name` (run_rooted_at_name),
  // or a chain on `name` that ends in a run — would compile
  // (`allow_trailing_class=true`) to an unboxed run of `cls`: every operator
  // splices, and every OTHER operand is one its dunder's parameter takes
  // (fold_steps_ok). This answers only "is the run itself sound";
  // whether the run's CONSUMER understands it is the caller's question, and
  // only these callers have one that does — a write back into the same
  // binding (`value_write_ok`: the copy-back consumes it), a postfix chain
  // ending in a scalar (`value_ref_ok`'s head_is_run case:
  // try_inline_run_headed_chain consumes it), and a spliced parameter — an
  // operator's operand inside another binding's step (`consumer_operand_ok`)
  // or a method's argument (`chain_args_ok`), both through is_run_of_name.
  // Classifying a fold anywhere ELSE it appears is the
  // §15.4 escape bug one level up — found live: `println(v + g)` printed
  // a raw field, `-v` reached `Op::Neg` on one, and a fold nested as
  // another splice's operand bound a raw scalar where the dunder body
  // expected an instance — so no generic-walk case calls this.
  bool value_run_ok(const peg::Ast& node, const ValueWalk& w) {
    return run_at_name(node, w).value_or(false);
  }

  // value_run_ok's two answers kept apart: nullopt when `node` is not one of
  // its shapes at all, else whether that shape is sound. value_write_ok
  // tells the two apart; everything else asks value_run_ok.
  std::optional<bool> run_at_name(const peg::Ast& node, const ValueWalk& w) {
    using namespace peg::udl;
    if (name_chain_run_ok(node, w)) return true;
    if ((node.tag == "ADDITIVE"_ || node.tag == "MULTIPLICATIVE"_) &&
        node.nodes.size() >= 3)
      if (auto f = fold_steps(node); run_rooted_at_name(*f.head, w))
        return fold_steps_ok(f, w);
    if (node.tag == "UNARY_MINUS"_ && node.nodes.size() >= 2 &&
        run_rooted_at_name(*node.nodes[1], w))
      return neg_operator_splice_ok(*w.cls, w.class_name, w.layout);
    return std::nullopt;
  }

  // An expression a spliced parameter (an operator's operand, a method's
  // argument) may be bound to as a run, with every occurrence of `name` in
  // it consumed: `name` itself, one value_run_ok roots at it, or an
  // operator over ANOTHER run of the same class whose operands take `name`
  // the same way (`w2 / k @ name`) — compile_spliced_operand binds each of
  // those operands by the same test when it compiles the fold.
  bool is_run_of_name(const peg::Ast& e, const ValueWalk& w) {
    using namespace peg::udl;
    if ((e.tag == "IDENTIFIER"_ && e.token == w.name) ||
        name_chain_run_ok(e, w))
      return true;
    // The head rooted at `name` itself (run_at_name's fold), or another run
    // of the class that consumes `name` where it holds one. The first is
    // asked by name because a spliced parameter has no binding for the
    // lookahead to find.
    auto head_ok = [&](const peg::Ast& h) {
      return run_rooted_at_name(h, w) || run_of_class_ok(h, w);
    };
    if ((e.tag == "ADDITIVE"_ || e.tag == "MULTIPLICATIVE"_) &&
        e.nodes.size() >= 3) {
      auto f = fold_steps(e);
      return head_ok(*f.head) && fold_steps_ok(f, w);
    }
    if (e.tag == "UNARY_MINUS"_ && e.nodes.size() >= 2)
      return head_ok(*e.nodes[1]) &&
             neg_operator_splice_ok(*w.cls, w.class_name, w.layout);
    return false;
  }

  // A run of `name`'s class, per the lookahead, in which `name` is either
  // absent or consumed (is_run_of_name): what may head an operator whose
  // operands take `name`, and what may head another binding's step.
  bool run_of_class_ok(const peg::Ast& x, const ValueWalk& w) {
    return unboxed_value_expr_class(x) == w.cls &&
           (value_ref_ok(x, w) || is_run_of_name(x, w));
  }

  // `name` itself, a chain rooted at it that ends in a run, or an operator
  // rooted at it in turn (`name * 0.5` heading `name * 0.5 + v`).
  bool run_rooted_at_name(const peg::Ast& node, const ValueWalk& w) {
    using namespace peg::udl;
    return (node.tag == "IDENTIFIER"_ && node.token == w.name) ||
           value_run_ok(node, w);
  }

  // `name.m(...)…` ending in a run of `name`'s own class, with every
  // argument bound as chain_args_ok says. try_inline_value_chain compiles
  // it for a consumer that takes a run (name_chain is its lookahead).
  bool name_chain_run_ok(const peg::Ast& node, const ValueWalk& w) {
    using namespace peg::udl;
    return node.tag == "CALL"_ && node.nodes.size() >= 2 &&
           node.nodes[0]->tag == "IDENTIFIER"_ &&
           node.nodes[0]->token == w.name &&
           chain_end(node, 1, *w.cls, w.class_name, w.layout) ==
               ChainEnd::Run &&
           chain_args_ok(node, *w.cls, w);
  }

  // Stage 3 (spec §15.3/§15.4, `project_value_type_spec` memory): whole-
  // scope eligibility for a `let [mut] v = <unboxed rhs>` local. Whether
  // `rhs`
  // — a write's right-hand side — resolves unboxed to `cls`, asking the
  // identical question `compile_unboxed_value_expr` re-derives when it
  // actually compiles. No emission.
  //
  // `v` itself as the fold/negation's own first operand — `v = v + g*DT` —
  // is asked through `value_run_ok` directly, NAME-based (`name`, not a
  // live Binding), rather than through `chain_resolves_to_class`'s own
  // IDENTIFIER case: this whole check is what DECIDES whether `v`'s
  // binding is ever marked unboxed at all, so at the point it runs there is
  // no Binding yet for `chain_resolves_to_class`'s `lookup(ast.token)` to
  // find. Anything else — a fresh construction of the SAME class, or an
  // expression rooted somewhere `v` is not — is asked through the
  // lookahead (unboxed_value_expr_class): another candidate of the same
  // round answers from the round's assumption (run_class_named), and every
  // other identifier already has a binding by the time this runs.
  //
  // That answers for the RHS's own shape, not for `v` below the top of it:
  // an argument of the construction or of a step is an ordinary position,
  // and a fold's later operand is the spliced dunder's parameter
  // (fold_steps_ok).
  bool value_write_ok(const peg::Ast& rhs, const ValueWalk& w) {
    using namespace peg::udl;
    bool fold = rhs.tag == "ADDITIVE"_ || rhs.tag == "MULTIPLICATIVE"_;
    if (auto rooted = run_at_name(rhs, w)) return *rooted;
    if (unboxed_value_expr_class(rhs) != w.cls) return false;
    if (!fold) return value_ref_ok(rhs, w);
    // The class was settled just above; the head and the operands are each
    // asked how they hold `name`.
    auto f = fold_steps(rhs);
    return (value_ref_ok(*f.head, w) || is_run_of_name(*f.head, w)) &&
           fold_steps_ok(f, w);
  }

  // The generalised `receiver_refs_stay_unboxed`, for a `let [mut]` local
  // instead of `self`/a class's own name: whether every occurrence of
  // `name` in `node` is a shape this splice mechanism already knows how to
  // keep unboxed — a `name.<field>` / `name.<method>(...)` read chain
  // (try_inline_name_chain compiles it), a run-headed postfix chain ending
  // in a scalar (`(name + g).len()`, `(name.rot(o)).x`:
  // try_inline_run_headed_chain compiles it), a write `name = <eligible rhs>`
  // (value_write_ok, above), or a compound step `name op= e` (the
  // same dunder the desugared write splices). Anywhere else — an
  // argument, a print, a comparison, a container element, and in
  // particular a BARE fold/negation whose result would escape to a
  // consumer that expects a tagged Value — declines, exactly as
  // `receiver_refs_stay_unboxed` does on its own first unclassified
  // occurrence. The bare-fold decline is load-bearing, not conservatism:
  // there is no reification anywhere in this feature, so a run that would
  // escape an unaware consumer must never be created, which means the
  // binding that would create it must never be marked (found live —
  // `println(v + g)` printed a raw field while this case still classified
  // context-free).
  //
  // Unlike `self`, `name` is an ordinary Binding, so a nested closure could
  // in principle read or capture it — but info_->captured_locals already
  // rules that out before this walk starts (precheck_value_bindings_at), so a
  // nested FUNCTION/CLASS_DECL/ENUM_DECL/MULTIFN_DECL literal is skipped
  // here exactly as `receiver_refs_stay_unboxed` skips one for `self`: any
  // occurrence of `name` inside one is provably not a live reference to
  // THIS binding (either the literal shadows it, or it does not free-
  // reference it at all — captured_locals would have said otherwise).
  bool value_ref_ok(const peg::Ast& node, const ValueWalk& w) {
    using namespace peg::udl;
    if (declares_own_names(node))
      return true;
    if (node.original_tag == "DOT"_ || node.original_tag == "SAFE_DOT"_)
      return true;  // a member name, not a value reference
    // A postfix chain whose head is already an unboxed run — `name` itself
    // (`name.x`, `name.len()`, try_inline_name_chain's consumer), or an
    // expression is_run_of_name consumes `name` in (`(name + g).len()`,
    // `(-name).x`, `(name.rot(o)).x`, `(w2 + name).len()`:
    // try_inline_run_headed_chain's). Either way chain_end answering Scalar
    // is the same condition the lookahead checks before committing, so the
    // run ends consumed, never escaping the splice. A head that consumes no
    // `name` that way falls through to the generic walk below (where a bare
    // occurrence of `name` inside it declines as usual).
    if (node.tag == "CALL"_ && !node.nodes.empty()) {
      bool head_is_run =
          (node.nodes[0]->tag == "IDENTIFIER"_ &&
           node.nodes[0]->token == w.name) ||
          (node.nodes.size() >= 2 && node.nodes[0]->tag != "IDENTIFIER"_ &&
           is_run_of_name(*node.nodes[0], w));
      if (head_is_run) {
        if (chain_end(node, 1, *w.cls, w.class_name, w.layout) !=
            ChainEnd::Scalar)
          return false;
        return chain_args_ok(node, *w.cls, w);
      }
      // A chain rooted at ANOTHER run splices too (try_inline_name_chain),
      // and binds its arguments the way `chain_args_ok` says. Whether the
      // chain's own result is consumed is that run's walk to answer.
      if (const peg::Ast* rc = spliced_name_chain_class(node, w))
        return chain_args_ok(node, *rc, w);
      // An ordinary call/postfix chain not rooted at `name` (`println(v)`,
      // `arr.push(v)`, an isolate `send(v)`, a plain user function): still
      // walk the head normally (rare, but `name` could appear inside a
      // computed receiver), then every step. An ARGUMENTS list gets one
      // extra chance per entry, ahead of the ordinary walk — a whole
      // argument that resolves unboxed to `name`'s own class is a
      // materialization site (spec §15.8/item 5, "reboxing at
      // boundaries"): reboxed right there, so the callee never has to
      // understand a run at all, exactly like every existing consumer that
      // was never taught to.
      if (!value_ref_ok(*node.nodes[0], w)) return false;
      for (size_t i = 1; i < node.nodes.size(); i++) {
        const auto& step = *node.nodes[i];
        if (step.original_tag != "ARGUMENTS"_) {
          if (!value_ref_ok(step, w)) return false;
          continue;
        }
        for (const auto& a : step.nodes)
          if (!value_boundary_ok(*a, w) && !value_ref_ok(*a, w)) return false;
      }
      return true;
    }
    if (node.tag == "ARRAY"_) {
      // The sized-array count/default (nodes[1..2]) are not element
      // positions — walked ordinarily, same as compile_expr treats them.
      if (node.nodes.size() > 1 && !value_ref_ok(*node.nodes[1], w))
        return false;
      if (node.nodes.size() > 2 && !value_ref_ok(*node.nodes[2], w))
        return false;
      for (const auto& e : node.nodes[0]->nodes) {
        const peg::Ast& elem =
            e->tag == "SPREAD_ELEM"_ ? *e->nodes[0] : *e;
        if (!value_boundary_ok(elem, w) && !value_ref_ok(elem, w))
          return false;
      }
      return true;
    }
    if (node.tag == "TUPLE"_) {
      for (const auto& n : node.nodes)
        if (!value_boundary_ok(*n, w) && !value_ref_ok(*n, w)) return false;
      return true;
    }
    if (node.tag == "OBJECT"_) {
      for (const auto& prop : node.nodes) {
        if (prop->tag == "SPREAD_ELEM"_) {
          if (!value_ref_ok(*prop->nodes[0], w)) return false;
          continue;
        }
        auto pv = culebra::view_object_property(*prop);
        // A computed key (a TUPLE literal, per the grammar) can reference
        // `name`; shorthand's key IS `value`, so walking both would be
        // redundant, not unsound — value_ref_ok is a pure query.
        if (!pv.is_shorthand && !value_ref_ok(*pv.key, w)) return false;
        if (!value_boundary_ok(*pv.value, w) && !value_ref_ok(*pv.value, w))
          return false;
      }
      return true;
    }
    if (node.tag == "ASSIGNMENT"_) {
      auto av = culebra::view_assignment(node);
      const auto* target = culebra::assign_name_target(node, av);
      // A statement compiled in two versions over field runs (§5.3.6) takes
      // `name` wherever its right-hand side reads it, if not declared or
      // written there.
      if ((!target || target->token != w.name) &&
          versioned_rhs_takes(node, av, w.name))
        return true;
      if (target && target->token == w.name) {
        // A redeclaration shadows rather than writes — spec §15.5's rule
        // is that a shadow of the name anywhere in the walked region
        // declines the whole binding, so the walk never has to tell the
        // two bindings' occurrences apart.
        if (av.is_let || av.is_mut) return false;
        // A write to a non-`mut` binding is an ImmutableError today;
        // declining compiles the ordinary path with the identical error.
        if (!w.writes_ok) return false;
        if (!av.compound) return av.rhs && value_write_ok(*av.rhs, w);
        // `name op= e` splices the same dunder `name = name op e` would, and
        // binds `e` to its parameter the same way (compile_spliced_operand):
        // a run rooted at `name` there is consumed when the parameter takes
        // one.
        auto dunder = splice_dunder_for_token(av.op_base);
        return operator_splices(dunder, w) && av.rhs &&
               consumer_operand_ok(dunder, *av.rhs, w);
      }
      // A step on ANOTHER binding that is itself kept as a run: its
      // operands are consumed by the spliced dunder's parameter, so `name`
      // rooted at one of them is consumed by a run too.
      if (target && av.rhs && consumer_step_ok(av, *target, w))
        return true;
      // A complex lvalue (`arr[i] = v`, `obj.prop = v`, `dict[k] = v`): not
      // a copy-back into any binding this walk tracks, but its RHS reaching
      // a container slot is exactly a boundary consumer too — the same
      // materialize-or-decline question a call argument asks, asked of a
      // store instead. The lvalue chain itself is walked ordinarily (a
      // computed index referencing `name`, `arr[name.idx()] = v`, is rare
      // and conservatively declines, unchanged).
      if (!target) {
        for (int i = 0; i < av.lvalcnt; i++)
          if (!value_ref_ok(*node.nodes[av.lvaloff + static_cast<size_t>(i)],
                            w))
            return false;
        if (!av.rhs) return true;
        return value_boundary_ok(*av.rhs, w) || value_ref_ok(*av.rhs, w);
      }
    }
    // A bare, unclassified occurrence of `name` — not a shape this
    // mechanism can keep unboxed, so `name` is boxed for its whole scope.
    if (node.tag == "IDENTIFIER"_ && node.token == w.name) return false;
    for (const auto& n : node.nodes)
      if (!value_ref_ok(*n, w)) return false;
    return true;
  }

  // Whether `expr`, in a position that reboxes rather than natively
  // consumes a run (a call argument, a container-literal element, a
  // container store's RHS), may become a materialization site: a BARE
  // occurrence of a binding already proven unboxed.
  // Deliberately narrower than `unboxed_value_expr_class`'s full three
  // shapes: a fold, negation or fresh construction reaching this position
  // already compiles to an ordinary boxed value on its own (compile_expr's
  // dispatch never asks for a run: a fold or negation passes
  // allow_trailing_class=false, the universal-caller guard their own
  // comments document, and a construction's chain is asked for the scalar
  // ending only) — only the plain-identifier chokepoint
  // (compile_expr's IDENTIFIER case) can leak a run to a consumer that
  // never learned to check for one, so only that shape needs marking here.
  // Marks the specific AST node so that chokepoint reboxes exactly this
  // occurrence instead of forcing the whole binding boxed; returning false
  // leaves `expr` for the ordinary walk to classify (declining only if IT
  // finds an unclassified `name` inside).
  bool value_boundary_ok(const peg::Ast& expr, const ValueWalk& w) {
    using namespace peg::udl;
    if (expr.tag != "IDENTIFIER"_) return false;
    if (name_run_class(expr.token, w) != w.cls) return false;
    materialize_at_.insert(&expr);
    return true;
  }

  // Whether the assignment `node`, whose right-hand side reads `name`, a
  // candidate here, compiles in two versions over field runs under the
  // round's assumptions (§5.3.6). If so the first version, pure, consumes
  // every run it reads, and each read of `name` is marked to be reboxed
  // where the version as written meets it in compile_expr
  // (materialize_at_). compile_assignment asks the same question once the
  // round has decided; were the answers to differ, the marks still leave the
  // run unescaped.
  bool versioned_rhs_takes(const peg::Ast& node,
                           const culebra::AssignmentView& av,
                           std::string_view name) {
    if (!av.rhs) return false;
    std::vector<const peg::Ast*> reads;
    walk_identifiers(*av.rhs, [&](const peg::Ast& id) {
      if (id.token == name) reads.push_back(&id);
    });
    if (reads.empty() || !statement_versioned(node, av)) return false;
    materialize_at_.insert(reads.begin(), reads.end());
    return true;
  }
  // Whether compile_assignment compiles the assignment `node` in two
  // versions (rhs_plan, field_write_plan), asked once per statement while a
  // round's assumptions stand (round_versioned_).
  bool statement_versioned(const peg::Ast& node,
                           const culebra::AssignmentView& av) {
    if (round_versioned_)
      if (auto it = round_versioned_->find(&node);
          it != round_versioned_->end())
        return it->second;
    bool versioned =
        culebra::assign_name_target(node, av)
            ? !av.compound &&
                  rhs_plan(*av.rhs, unboxed_value_expr_class(*av.rhs))
            : field_write_plan(node, av).has_value();
    if (round_versioned_) round_versioned_->emplace(&node, versioned);
    return versioned;
  }

  // The class of a chain rooted at a name OTHER than `w.name` that is a run
  // (name_run_class) and whose steps all splice, else nullptr.
  const peg::Ast* spliced_name_chain_class(const peg::Ast& node,
                                           const ValueWalk& w) {
    using namespace peg::udl;
    if (node.nodes.size() < 2 || node.nodes[0]->tag != "IDENTIFIER"_ ||
        node.nodes[0]->token == w.name)
      return nullptr;
    const peg::Ast* rc = name_run_class(node.nodes[0]->token, w);
    if (!rc) return nullptr;
    auto vc = value_class_of(*rc);
    if (!vc || chain_end(node, 1, *rc, vc->name, vc->layout) ==
                   ChainEnd::Declined)
      return nullptr;
    return rc;
  }

  // The arguments of a chain spliced onto a run of `rc`, each as the
  // spliced member's parameter takes it: an ordinary position, a reboxing
  // boundary, or — when the parameter can hold one (member_param_takes_run)
  // — a run consumed by the splice. splice_trailing_chain binds each
  // argument by the same test (splice_member_arg).
  bool chain_args_ok(const peg::Ast& node, const peg::Ast& rc,
                     const ValueWalk& w) {
    using namespace peg::udl;
    for (size_t i = 2; i < node.nodes.size(); i++) {
      if (node.nodes[i]->original_tag != "ARGUMENTS"_) continue;
      const peg::Ast* m = value_method_ast(rc, node.nodes[i - 1]->token);
      // Built on the first argument that needs it: most pass value_ref_ok.
      std::optional<std::vector<InlineParam>> ps;
      const auto& args = node.nodes[i]->nodes;
      for (size_t j = 0; j < args.size(); j++) {
        const peg::Ast& a = *args[j];
        if (value_ref_ok(a, w)) continue;
        if (m && !ps) ps = inline_params(*m);
        if (ps && j < ps->size() && is_run_of_name(a, w) &&
            member_param_takes_run(rc, *m, (*ps)[j], *w.cls, w.class_name,
                                   w.layout))
          continue;
        if (!value_boundary_ok(a, w)) return false;
      }
    }
    return true;
  }

  // Which flat `@value` class a bare name would hold as a run: the binding
  // under decision itself, one the current fixed-point round is assuming
  // eligible, or one already marked in an enclosing round. nullptr for
  // every ordinary binding, which is the common answer.
  const peg::Ast* name_run_class(std::string_view n, const ValueWalk& w) {
    if (n == w.name) return w.cls;
    if (w.live) {
      auto it = w.live->find(n);
      if (it != w.live->end()) return it->second.cls;
    }
    const Binding* b = lookup_name(n);
    return b ? b->unboxed_class : nullptr;
  }

  // The third context that may create a run, after a write's copy-back and
  // a scalar-tailed postfix chain (`value_run_ok`'s comment): an
  // operator's own OPERAND, inside a step that keeps another binding of the
  // same class unboxed. `let d = v + g`, `p = p + v * DT`, `p += v * DT` —
  // all three hand the operand to the spliced dunder's parameter, which
  // `dunder_takes_run_param` is what proves can take one.
  //
  // Restricted to a receiver of the SAME class as `name`: the operand rule
  // is about one class's own arithmetic, and letting the two differ would
  // mean carrying a second class through this walk for no shape anyone
  // writes.
  bool consumer_step_ok(const culebra::AssignmentView& av,
                        const peg::Ast& target, const ValueWalk& w) {
    using namespace peg::udl;
    if (name_run_class(target.token, w) != w.cls) return false;
    // A declaration also binds the name, so a shadow of `name` here is the
    // decline the walk's own ASSIGNMENT case makes; `target != name` is
    // already established by the caller.
    if (av.compound) {
      auto dunder = splice_dunder_for_token(av.op_base);
      return operator_splices(dunder, w) &&
             consumer_operand_ok(dunder, *av.rhs, w);
    }
    const peg::Ast& rhs = *av.rhs;
    if (rhs.tag != "ADDITIVE"_ && rhs.tag != "MULTIPLICATIVE"_) return false;
    if (rhs.nodes.size() < 3) return false;
    // The fold's own operand[0] is its accumulator's seed, and the target's
    // copy-back is what consumes the result — so `name` may be that seed
    // (`let d = v + g`) as well as any later operand.
    // A head that is a chain mentions `name` only in its arguments, which
    // are ordinary positions.
    auto f = fold_steps(rhs);
    const peg::Ast& head = *f.head;
    bool head_ok = head.tag == "IDENTIFIER"_
                       ? name_run_class(head.token, w) == w.cls
                       : run_of_class_ok(head, w);
    return head_ok && fold_steps_ok(f, w);
  }

  // One operand of such a step. An operand `name` does not appear in is the
  // ordinary walk's business; one it is rooted at needs the dunder's
  // parameter to be able to hold a run.
  bool consumer_operand_ok(std::string_view dunder, const peg::Ast& operand,
                           const ValueWalk& w) {
    using namespace peg::udl;
    if (value_ref_ok(operand, w)) return true;
    if (dunder.empty() ||
        !dunder_takes_run_param(*w.cls, dunder, *w.cls, w.class_name, w.layout))
      return false;
    return is_run_of_name(operand, w);
  }

  // Reboxes a run into an ordinary, owned instance — spec §15.8's
  // "reboxing at boundaries", emitted at the occurrences
  // `value_boundary_ok` marked (materialize_at_) and for an assignment
  // that ends a body whose value is read (compile_value_into). The run's
  // own slots are a snapshot READ (Op::ValueBox's own contract): copied
  // out, not consumed, so the binding they belong to keeps running
  // afterward exactly as before this call.
  //
  // Any run can be reboxed, wherever it is: the instance is built by its
  // class object, and a run's class is always within reach of the code
  // that holds one (value_class_object).
  ExprResult materialize_run(const peg::Ast& at, const ExprResult& run) {
    assert(run.unboxed && run.unboxed_class &&
           "materialize_run needs a proven run, not an ordinary result");
    Chunk::ValueBoxSpec spec;
    for (const auto& f : *run.unboxed)
      spec.keys.push_back(
          reinterpret_cast<const char*>(chunk_.consts[kconst_str(f)].data));
    int32_t spec_idx = static_cast<int32_t>(chunk_.value_box_specs.size());
    chunk_.value_box_specs.push_back(std::move(spec));
    auto cls = value_class_object(at, *run.unboxed_class);
    int32_t dst = alloc_temp(at);
    emit(Op::ValueBox, dst, run.slot, spec_idx, cls.slot);
    return {dst, /*owned=*/true};
  }

  // The class object of a flat `@value` class, read where a run of it is:
  // from the binding its declaration gave it to, which the construction
  // that made the run already found bound, or from the namespace of its
  // name for a stdlib module's class, which no binding carries.
  ExprResult value_class_object(const peg::Ast& at, const peg::Ast& cls) {
    if (const Binding* b = value_class_binding(cls))
      return read_binding(at, *b, /*unbound_guard=*/false);
    auto vc = value_class_of(cls);
    assert(vc && "a run's class must still be flat-eligible");
    int32_t t = alloc_temp(at);
    emit(Op::NsGet, t, kconst_str(vc->name));
    return {t, true};
  }

  // The declaration's id slot in this program (VmProgram::class_decls):
  // the one its ClassMeta stamps every meta it builds with, and the one
  // Op::DeclMatch checks a value against. Whichever asks first takes it, so
  // a site may be compiled before the declaration it assumes.
  int32_t class_decl_index(const peg::Ast& cls) {
    auto [it, fresh] = analysis_.class_decls.try_emplace(
        &cls, static_cast<int32_t>(prog_.class_decls.size()));
    if (fresh) prog_.class_decls.push_back(0);
    return it->second;
  }

  // An expression proven to be a run, compiled as whichever of the three
  // top-level shapes it is (fold / negation / chain). Its callers ask the
  // same question about different expressions: a write's RHS (whose
  // eligibility `value_ref_ok` or the declaration's own check already
  // settled), a spliced parameter's argument (splice_member_arg), and a
  // fold's or negation's own operand[0] (compile_fold, compile_unary_minus).
  // All decided before calling, so this only dispatches — the `assert` pins
  // that promise the way every other stage of this feature does at its own
  // emitting half.
  ExprResult compile_unboxed_value_expr(const peg::Ast& rhs) {
    using namespace peg::udl;
    if (rhs.tag == "ADDITIVE"_ || rhs.tag == "MULTIPLICATIVE"_)
      return compile_fold(rhs, /*allow_trailing_class=*/true);
    if (rhs.tag == "UNARY_MINUS"_)
      return compile_unary_minus(rhs, /*allow_trailing_class=*/true);
    auto r = try_inline_value_chain(rhs, ChainEnd::Run);
    assert(r && "value_ref_ok's scan promised this RHS inlines");
    return *r;
  }

  // The lookahead half of `compile_unboxed_value_expr`: which class this
  // expression resolves to unboxed, dispatched on the same three top-level
  // shapes the emitter handles (fold / negation / construction chain).
  // Asked by a write's classification, by a declaration's own up-front
  // check, and by an operator operand's (`operand_stays_unboxed`).
  const peg::Ast* unboxed_value_expr_class(const peg::Ast& rhs) {
    using namespace peg::udl;
    if (rhs.tag == "ADDITIVE"_ || rhs.tag == "MULTIPLICATIVE"_)
      return fold_resolves_to_class(rhs);
    if (rhs.tag == "UNARY_MINUS"_) return unary_minus_resolves_to_class(rhs);
    return chain_resolves_to_class(rhs);
  }

  // Whether a spliced operator's own operand may arrive as a RUN rather
  // than as a boxed instance — the second allocation a `v = v + C.new(…)`
  // step still pays once the accumulator itself stops allocating. Two
  // things have to hold, and both are cheap to ask:
  //
  //   1. the operand resolves unboxed on its own (`C.new(…)`, `g * DT`,
  //      `-g`, a chain over an already-marked binding), and
  //   2. the dunder's parameter is used only in ways a run can serve.
  //
  // (2) is not a new rule: a parameter bound to a run is an ordinary
  // unboxed binding for the length of the splice, so the question is the
  // one `value_ref_ok` already answers for a `let` local, asked about
  // the dunder's body instead of a statement list. `writes_ok=false`
  // because a parameter is never `mut`.
  //
  // Declining is a REFINEMENT, never a veto: the caller has already proven
  // the dunder splices with a boxed parameter (`dunder_splices`),
  // so falling through here means only "compile this operand the way it
  // always was". That is what keeps the fold's up-front scan and its
  // emitting half from being able to disagree — the scan's promise holds
  // either way, and nothing about it needs to know which binding form the
  // operand ends up taking. Shared by the fold and by a compound
  // assignment, which splices the same dunder.
  ExprResult compile_spliced_operand(std::string_view dunder,
                                     const peg::Ast& recv_cls,
                                     const peg::Ast& operand) {
    const peg::Ast* m =
        dunder.empty() ? nullptr : value_method_ast(recv_cls, dunder);
    auto ps = m ? inline_params(*m) : std::nullopt;
    return splice_member_arg(recv_cls, m, ps && ps->size() == 1
                                              ? &(*ps)[0]
                                              : nullptr,
                             operand);
  }

  // A spliced member's argument, compiled as its parameter `p` takes it: a
  // run when the argument resolves to one and the parameter can hold it
  // (member_param_takes_run), the ordinary value otherwise. The emitting
  // half of consumer_operand_ok (an operator's operand) and chain_args_ok (a
  // method's argument), asking the same two questions. No parameter (`m`
  // or `p` null) is the ordinary value.
  ExprResult splice_member_arg(const peg::Ast& cls, const peg::Ast* m,
                               const InlineParam* p, const peg::Ast& arg) {
    if (m && p)
      if (const peg::Ast* acls = unboxed_value_expr_class(arg);
          acls && param_takes_run(cls, *m, *p, *acls))
        return compile_unboxed_value_expr(arg);
    auto r = compile_expr(arg);
    assert(!r.unboxed_class &&
           "a spliced parameter's argument must arrive boxed unless the run "
           "rule above let it stay one");
    return r;
  }

  // Whether a spliced member's parameter `p` takes an argument that is a run
  // of `acls` as one (member_param_takes_run), rather than as its value.
  bool param_takes_run(const peg::Ast& cls, const peg::Ast& m,
                       const InlineParam& p, const peg::Ast& acls) {
    auto ac = value_class_of(acls);
    return ac && member_param_takes_run(cls, m, p, acls, ac->name, ac->layout);
  }

  // The receiver-dependent half of that question: given the dunder about to
  // be spliced, is its one parameter safe to bind to a run of `ocls`?
  bool dunder_takes_run_param(const peg::Ast& cls, std::string_view dunder,
                              const peg::Ast& ocls, std::string_view oname,
                              const std::vector<std::string>* olayout) {
    const peg::Ast* m = value_method_ast(cls, dunder);
    auto ps = m ? inline_params(*m) : std::nullopt;
    return ps && ps->size() == 1 &&
           member_param_takes_run(cls, *m, (*ps)[0], ocls, oname, olayout);
  }

  // The same question for any spliced member's parameter `p`: a
  // method call's argument (`v.rot(w)`) binds to its parameter exactly as an
  // operator's operand binds to its dunder's, so it may stay a run under the
  // same rule. An annotation is no obstacle when it admits the run's class:
  // a run of a known class passes it by construction, so there is nothing
  // left to check at run time (the same test a run-returning member's
  // return type is held to, inline_body_end).
  bool member_param_takes_run(const peg::Ast& cls, const peg::Ast& m,
                              const InlineParam& p, const peg::Ast& ocls,
                              std::string_view oname,
                              const std::vector<std::string>* olayout) {
    Lookahead ahead(*this);
    auto mv = culebra::view_method(m);
    if (!mv.body) return false;
    // A field parameter (`@x`) stores into the receiver, which is a slot of
    // the receiver's run, not a run of its own.
    if (p.field) return false;
    if (!p.type.empty() && !annotation_admits_class(p.type, oname)) return false;
    // The same guard `inline_body_ok` uses for its own recursion: this walk
    // can ask about other members, which can ask back.
    if (!checking_run_param_.insert(&m).second) return false;
    struct Guard {
      std::set<const peg::Ast*>& s;
      const peg::Ast* m;
      ~Guard() { s.erase(m); }
    } guard{checking_run_param_, &m};
    InMember env(*this, m, cls);
    return value_ref_ok(**mv.body, ValueWalk{p.name, &ocls, oname, olayout,
                                             /*writes_ok=*/false});
  }
  std::set<const peg::Ast*> checking_run_param_;

  // An N-slot run copied slot for slot — the one shape `store_into` cannot
  // serve in a single call, since it would collapse the run into slot 0.
  // Every leaf slot of ANY flat `@value` run is provably Long/Float/Bool
  // (the decorator's declaration-time checks forbid anything else, at
  // every nesting level), so this never needs the retain/release
  // ceremony `store_into` pays a generic slot for.
  void copy_run(int32_t dst, int32_t src, size_t n, bool dst_is_fresh) {
    for (size_t i = 0; i < n; i++)
      store_into(dst + static_cast<int32_t>(i),
                 ExprResult{src + static_cast<int32_t>(i), false},
                 dst_is_fresh, /*no_refcount=*/true);
  }

  // The one copy this mechanism pays: a freshly built run into `b`'s
  // permanent home slots. Shared by compile_assignment's reassignment arm
  // and compile_compound_assign's compound-step arm.
  ExprResult store_unboxed_home(const Binding& b, const ExprResult& src) {
    copy_run(b.slot, src.slot, b.unboxed_layout->size(),
             /*dst_is_fresh=*/false);
    return {b.slot, /*owned=*/false, -1, b.unboxed_layout, b.unboxed_class};
  }

  // What a `let [mut] v = <unboxed rhs>` declaration site precomputed:
  // eligible to stay unboxed for its whole scope, and the class/layout
  // that decided.
  struct UnboxedBinding {
    const std::vector<std::string>* layout;
    const peg::Ast* cls;
  };
  // Keyed by the declaration's own ASSIGNMENT node — compile_assignment
  // consults this when it actually reaches the statement. Never queried for
  // a node absent here, which always means "compile the ordinary way".
  std::map<const peg::Ast*, UnboxedBinding> value_unboxed_;

  // Everything about one declaration a round needs, or nullopt when
  // `stmts[i]` is not a candidate at all.
  using StatementList = std::vector<std::shared_ptr<peg::Ast>>;
  struct ValueCandidate {
    const peg::Ast* decl;
    size_t index;
    std::string name;
    const peg::Ast* cls;
    std::string class_name;
    const std::vector<std::string>* layout;
    bool writes_ok;
    // The statement list it is declared in, which its own walk covers from
    // `index` on: the round's own, or one nested in it (a loop body).
    const StatementList* list = nullptr;
  };

  std::optional<ValueCandidate> value_candidate_at(
      const std::vector<std::shared_ptr<peg::Ast>>& stmts, size_t i) {
    using namespace peg::udl;
    const auto& stmt = *stmts[i];
    if (stmt.tag != "ASSIGNMENT"_) return std::nullopt;
    auto av = culebra::view_assignment(stmt);
    if (av.compound || !(av.is_let || av.is_mut) || !av.rhs)
      return std::nullopt;
    const auto* target = culebra::assign_name_target(stmt, av);
    if (!target) return std::nullopt;
    auto name = std::string(target->token);
    if (info_->captured_locals.contains(name)) return std::nullopt;
    const peg::Ast* cls = unboxed_value_expr_class(*av.rhs);
    if (!cls) return std::nullopt;
    auto vc = value_class_of(*cls);
    if (!vc) return std::nullopt;
    // The boxed declaration checks its annotation against the instance; a run
    // has none to check, so only an annotation every instance passes holds it.
    if (!av.type_annotation.empty() &&
        !annotation_admits_class(lower_annotation(av.type_annotation),
                                 vc->name))
      return std::nullopt;
    auto class_name = vc->name;
    const auto* layout = vc->layout;
    return ValueCandidate{&stmt,   i,      name, cls,
                          std::string(class_name), layout, av.is_mut, &stmts};
  }

  // The whole-scope pre-pass itself (spec §15.3), for ONE statement —
  // called right before `stmts[i]` compiles, not as one upfront pass over
  // the whole block the way `predeclare_forward_refs` reads its list:
  // `chain_resolves_to_class`'s eligibility check depends on the class's
  // layout (FnAnalysis::value_layouts), which an `@value class` only gets
  // as a SIDE EFFECT of compiling ITS OWN declaration
  // (`register_value_class_layout`, `compile_class_decl`) — a fact 2a/2b/2c
  // never had to account for, since they ask the same question lazily,
  // inside `compile_expr`, by which point every textually earlier
  // statement has already compiled. A single pass run before ANY of the
  // block's statements would ask this before the class it is about ever
  // registered (found live: an `@value class` declared earlier in the same
  // block as its own `let mut v = C.new(...)` always declined). Interleaving
  // the check with the compile loop, one statement at a time, keeps the
  // same ordering guarantee 2a/2b/2c already rely on.
  //
  // For a `let [mut] v = <unboxed rhs>` at `stmts[i]`, walk every LATER
  // statement in `stmts` (value_ref_ok recurses through nested
  // if/while/for bodies on its own, since they are just child nodes — a
  // loop body is compiled once and iterates at run time, so covering it
  // here covers every iteration) and decide once, before compiling a
  // single one of them, whether `v` stays unboxed for good. Anything else
  // `stmts[i]` might be returns having asked nothing.
  //
  // A plain `let` is the degenerate single-assignment case of the same
  // mechanism (spec §15.3's own framing): the walk simply refuses to
  // classify any write to it (`writes_ok=false`), so a later `v = …` —
  // an ImmutableError today — declines the binding and compiles the
  // ordinary path with the identical error, and only read shapes remain.
  //
  // The declaration's RHS accepts the same three shapes a write's RHS
  // does (fold / negation / construction chain, all lookup-based — any
  // binding an RHS here could name already exists and is already marked
  // or not): `let d = v + g` chains one unboxed local into the next.
  //
  // Bindings of one list are decided TOGETHER, not one at a time, because
  // their eligibility is mutually recursive: whether `v` may be an operand
  // of `p = p + v * DT` depends on `p` being a run, and `p`'s own walk can
  // depend on `v` the same way. The answer is the greatest fixed point —
  // start with every candidate assumed eligible, drop any whose walk then
  // fails, and repeat until nothing changes. That terminates (the live set
  // only shrinks, over a finite candidate list) and it is sound in the
  // direction that matters: an assumption that does not survive takes
  // every occurrence that leaned on it down in the next round, before a
  // single one of these statements has compiled. Deciding them in
  // declaration order instead would answer "no" to every pair that points
  // forwards, which is the ordinary way to write a physics step.
  //
  // Cost: one pass is O(candidates x statements), and a pass that drops
  // nothing ends the round, which is the ordinary case. A scope with many
  // `@value` bindings therefore pays quadratically in their number — fine
  // for the handful a real scope declares, and the reason the round shares
  // one `SpliceCache` rather than re-deriving each operator's answer at
  // every visit.
  void precheck_value_bindings_at(
      const std::vector<std::shared_ptr<peg::Ast>>& stmts, size_t i) {
    Lookahead ahead(*this);
    // A round answers for every candidate at or after its own start, so the
    // rest of this list's loop has nothing left to ask about them.
    // Re-asking would be worse than redundant: a round starting later sees
    // fewer candidates, could answer one of them differently, and by then
    // the bindings that leaned on the first answer have compiled.
    const void* list = stmts.data();
    // A round starting at or before this index again means the list is
    // being compiled afresh, in a scope whose outer bindings may differ.
    // The old answers are dropped rather than reused: everything here is
    // decided from scratch, as it was the first time.
    // Everything inside it compiles afresh too, so the answers of the lists
    // nested in it go with its own, whichever round made them.
    if (auto prev = round_starts_.find(list);
        prev != round_starts_.end() && prev->second.start >= i) {
      const peg::Ast& first = *stmts.front();
      const peg::Ast& last = *stmts.back();
      std::erase_if(decided_, [&](const peg::Ast* d) {
        if (!within(*d, first, last)) return false;
        value_unboxed_.erase(d);
        return true;
      });
      std::erase_if(round_starts_, [&](const auto& r) {
        return within(*r.second.first, first, last);
      });
    }
    // Answered by an earlier round, of this list or of one it is nested in.
    // Not answered: its class was not registered when that round ran, so it
    // opens one of its own below.
    if (decided_.contains(stmts[i].get())) return;
    if (!value_candidate_at(stmts, i)) return;
    // Every LATER candidate joins the round — but only those whose class is
    // registered by now, which is exactly what the per-statement schedule
    // above guarantees for a class declared before `stmts[i]`. One declared
    // in between is simply not a candidate here; it gets its own round when
    // its declaration is reached, and until then no occurrence may assume
    // it.
    std::vector<ValueCandidate> cands;
    // The candidates still assumed eligible, each from its own declaration
    // on — what the walks (ValueWalk::live) and the lookahead
    // (assumed_runs_) both read. A later candidate's declaration may lean on
    // an earlier one (`let w2 = w + g`), so it is filled as the list is read.
    AssumedRuns live;
    SpliceCache splices;
    std::unordered_map<const peg::Ast*, bool> versioned;
    struct RoundGuard {
      Compiler& c;
      const AssumedRuns* runs;
      SpliceCache* splices;
      std::unordered_map<const peg::Ast*, bool>* versioned;
      ~RoundGuard() {
        c.assumed_runs_ = runs;
        c.round_splices_ = splices;
        c.round_versioned_ = versioned;
      }
    } round_guard{*this, std::exchange(assumed_runs_, &live),
                  std::exchange(round_splices_, &splices),
                  std::exchange(round_versioned_, &versioned)};
    // The candidates of the lists nested in this one's later statements (a
    // loop body's `let d = v * DT`) join the round too, so a run consumed
    // there is decided together with what consumes it; the nested list's
    // own compile finds the answer in decided_.
    std::set<std::string> seen;
    std::vector<const peg::Ast*> nested;
    // Where each name occurs in what the round walks, first and last, read
    // once and only if a nested list has a candidate to ask about.
    std::optional<std::map<std::string_view, std::pair<size_t, size_t>>> spans;
    // Whether the nested list `body`'s candidate `c` is the only binding its
    // name means in what the round walks: the name occurs nowhere but in
    // `body`, after the declaration. An assumption is made by name, so one
    // that also meant another binding would reach that one too.
    auto only_in = [&](const ValueCandidate& c, const peg::Ast& body) {
      if (!spans) {
        spans.emplace();
        for (size_t k = i; k < stmts.size(); k++)
          walk_identifiers(*stmts[k], [&](const peg::Ast& id) {
            auto [it, fresh] = spans->try_emplace(id.token, id.position, id.position);
            if (!fresh) {
              it->second.first = std::min(it->second.first, id.position);
              it->second.second = std::max(it->second.second, id.position);
            }
          });
      }
      const auto& [first, last] = spans->at(c.name);
      return first >= c.decl->position && last < body.position + body.length;
    };
    auto join = [&](const StatementList& l, size_t from, const peg::Ast* in) {
      for (size_t k = from; k < l.size(); k++) {
        each_nested_list(*l[k], [&](const peg::Ast& body) { nested.push_back(&body); });
        auto c = value_candidate_at(l, k);
        if (!c) continue;
        // Two candidates sharing a name are two bindings this walk cannot
        // tell apart — the same reason a shadow declines. Neither is
        // assumed, and neither is decided here.
        if (in && !only_in(*c, *in)) continue;
        if (!seen.insert(c->name).second) {
          live.erase(c->name);
          continue;
        }
        // One an earlier round of this same pass already answered keeps that
        // answer: it is what the bindings compiled since were classified
        // against.
        if (decided_.contains(c->decl)) {
          if (value_unboxed_.contains(c->decl)) live[c->name] = {c->cls, c->decl};
          continue;
        }
        live[c->name] = {c->cls, c->decl};
        cands.push_back(*c);
      }
    };
    join(stmts, i, nullptr);
    for (size_t n = 0; n < nested.size(); n++)
      join(nested[n]->nodes, 0, nested[n]);
    // An unboxed local is read in place from its home slots, so one that an
    // expression rebinds while an operand still holds it stays boxed. Each
    // list's statements are read once, for where each name is last written.
    std::map<const StatementList*, std::unordered_map<std::string_view, size_t>> last_write;
    for (const auto& c : cands) {
      auto [lw, fresh] = last_write.try_emplace(c.list);
      if (fresh) {
        std::vector<Rebind> w;
        for (size_t j = 0; j < c.list->size(); j++) {
          w.clear();
          statement_writes(*(*c.list)[j], w, /*deep=*/true);
          for (const auto& r : w) lw->second[r.name] = j;
        }
      }
      if (auto it = lw->second.find(c.name); it != lw->second.end() && it->second > c.index)
        live.erase(c.name);
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto& c : cands) {
        if (!live.contains(c.name)) continue;
        ValueWalk w{c.name, c.cls, c.class_name, c.layout, c.writes_ok, &live};
        // Its own declaration first: one that leaned on a candidate dropped
        // since no longer resolves to a run.
        const StatementList& l = *c.list;
        auto again = value_candidate_at(l, c.index);
        bool ok = again && again->cls == c.cls;
        for (size_t j = c.index + 1; j < l.size() && ok; j++)
          if (!value_ref_ok(*l[j], w)) ok = false;
        if (!ok) {
          live.erase(c.name);
          versioned.clear();
          changed = true;
        }
      }
    }
    for (const auto& c : cands) {
      decided_.insert(c.decl);
      if (live.contains(c.name)) value_unboxed_[c.decl] = {c.layout, c.cls};
    }
    round_starts_[list] = {i, stmts.front().get()};
  }

  // A `fn`, a multi-fn, a class or an enum literal: its names are its own,
  // and it compiles into a chunk of its own (or none), so what is asked of
  // a scope's statements stops there.
  static bool declares_own_names(const peg::Ast& node) {
    using namespace peg::udl;
    return node.tag == "FUNCTION"_ || node.tag == "MULTIFN_DECL"_ ||
           node.tag == "CLASS_DECL"_ || node.tag == "ENUM_DECL"_;
  }

  // The statement lists `node` holds that compile into the same chunk: a
  // loop's, an `if` arm's, a block's, not a nested `fn`'s or a class's.
  template <class F>
  static void each_nested_list(const peg::Ast& node, F&& f) {
    using namespace peg::udl;
    if (declares_own_names(node))
      return;
    if (node.tag == "STATEMENTS"_) {
      f(node);
      return;
    }
    for (const auto& n : node.nodes) each_nested_list(*n, f);
  }

  // Per statement list: where its current round started, and its first
  // statement, which places it.
  struct RoundStart {
    size_t start;
    const peg::Ast* first;
  };
  std::map<const void*, RoundStart> round_starts_;
  // Every declaration a round has answered, a nested list's by an enclosing
  // round among them.
  std::set<const peg::Ast*> decided_;
  // Whether `n` is written among the statements from `first` to `last`.
  static bool within(const peg::Ast& n, const peg::Ast& first,
                     const peg::Ast& last) {
    return n.path == first.path && n.position >= first.position &&
           n.position < last.position + last.length;
  }

  // Every IDENTIFIER node the body reads, stopping at a nested declaration
  // (whose names are its own). A property name rides its DOT node rather
  // than an IDENTIFIER, so `v.x` contributes `v` and not `x` — which is what
  // makes this a question about bindings rather than about fields.
  template <class F>
  static void walk_identifiers(const peg::Ast& node, F&& f) {
    using namespace peg::udl;
    if (declares_own_names(node))
      return;
    // A postfix step carries its member name as a token on a node the
    // optimizer may have collapsed to IDENTIFIER, so `original_tag` is what
    // tells `v.x`'s `x` (a field name, not a binding) from `v` (a binding).
    // The same distinction every other postfix reader in this file makes.
    if (node.original_tag == "DOT"_ || node.original_tag == "SAFE_DOT"_)
      return;
    if (node.tag == "IDENTIFIER"_ && node.is_token) f(node);
    for (const auto& n : node.nodes) walk_identifiers(*n, f);
  }

  // Same walk, but a straight-line body's own `let`/`mut` declaration
  // shadows an outer name for every read lexically after it in the same
  // statement list — this is what lets inline_body_ok stop declining a body
  // just because it caches `self.x` in a local (`let x = self.x`). `locals`
  // is threaded and grown by value on purpose: a nested block's (an `if`
  // arm's, say) own declarations must not leak back out to its siblings,
  // the same as real lexical scoping. Only an explicit `let`/`mut` counts —
  // a bare `x = v` may be reassigning an OUTER name (culebra's implicit-
  // declare rule), so it still falls through to an ordinary read/write
  // check via `f`, same as before this existed.
  template <class F>
  static void walk_identifiers_scoped(
      const peg::Ast& node, std::set<std::string, std::less<>> locals, F&& f) {
    using namespace peg::udl;
    if (declares_own_names(node))
      return;
    if (node.original_tag == "DOT"_ || node.original_tag == "SAFE_DOT"_)
      return;
    if (node.tag == "IDENTIFIER"_ && node.is_token) {
      if (!locals.contains(node.token)) f(node.token);
      return;
    }
    if (node.tag == "STATEMENTS"_) {
      for (const auto& n : node.nodes) {
        if (n->tag == "ASSIGNMENT"_) {
          auto av = culebra::view_assignment(*n);
          if (!av.compound && (av.is_let || av.is_mut)) {
            if (const auto* target = culebra::assign_name_target(*n, av)) {
              walk_identifiers_scoped(*av.rhs, locals, f);
              if (!culebra::is_sink_name(target->token))
                locals.insert(std::string(target->token));
              continue;
            }
          }
        }
        walk_identifiers_scoped(*n, locals, f);
      }
      return;
    }
    for (const auto& n : node.nodes) walk_identifiers_scoped(*n, locals, f);
  }

  // The parameter binding an inlined call owes: one slot per parameter
  // holding the already-compiled argument, checked exactly as the real
  // prologue checks it. The check is ChkTypeAt, not ChkArg: ChkArg resolves
  // its report position from thread-locals the CALLER publishes at a real
  // call (culebra_runtime_param_pos), and an inlined site publishes none, so
  // it would report some earlier call's position. Here the position is
  // static, `check_at[i]`: a call's own argument (constructor or method), or
  // the whole operator expression for an operator. The two runtime helpers
  // share one format string, so the message is identical.
  void bind_inline_params(const std::vector<InlineParam>& ps,
                          const std::vector<ExprResult>& args,
                          const std::vector<const peg::Ast*>& check_at) {
    for (size_t i = 0; i < ps.size(); i++) {
      // An argument that stayed a run (`operand_stays_unboxed` proved the
      // body only reads it as one) binds to N slots instead of one, and
      // the parameter becomes an ordinary unboxed binding for the length
      // of the splice — so `o.x` inside the body compiles through the very
      // machinery a marked local's own chain does, with no instance to
      // read a property from.
      if (args[i].unboxed) {
        int32_t base = alloc_run_slots(*ps[i].at, ps[i].name, *args[i].unboxed);
        copy_run(base, args[i].slot, args[i].unboxed->size(),
                 /*dst_is_fresh=*/true);
        Binding b{ps[i].name, base, /*is_mut=*/false};
        b.unboxed_layout = args[i].unboxed;
        b.unboxed_class = args[i].unboxed_class;
        push_binding(culebra::param_name_node(*ps[i].at), std::move(b));
        continue;
      }
      int32_t slot = alloc_slot(*ps[i].at, ps[i].name);
      store_into(slot, args[i], /*dst_is_fresh=*/true);
      if (!ps[i].type.empty()) {
        StampGuard pos(*this, *check_at[i]);
        emit_param_type_check(ps[i].type, slot, ps[i].name);
      }
      push_binding(culebra::param_name_node(*ps[i].at),
                   {ps[i].name, slot, /*is_mut=*/false});
    }
  }

  // The declared type of a flat `@value` field. The flat layout admits only
  // Long / Float / Bool fields (is_flat_value_field_type), so a run's field
  // always has one, and the class's own declaration says which. `ix` is the
  // field's place in the run.
  culebra::FieldType flat_field_type(const peg::Ast& cls, size_t ix) const {
    return static_cast<culebra::FieldType>(
        analysis_.value_layouts.at(&cls).types[ix]);
  }

  // `self.x = v` inside a spliced constructor: the store a boxed instance
  // would make goes through the field's declared type (object_set_declared),
  // so the run's slot gets the same check, worded the same way, at the
  // assignment's own position.
  void emit_inline_field_check(const peg::Ast& cls, size_t ix, int32_t slot) {
    const auto& field = analysis_.value_layouts.at(&cls).fields[ix];
    emit_type_check(culebra::field_type_name(flat_field_type(cls, ix)), slot,
                    culebra::format("field '{}'", field));
  }

  // How every write form on a field of the run a spliced constructor is
  // building ends (`=`, `op=`, `??=`): that check, at the assignment, then
  // the move into the run's slot.
  void store_inline_field(const peg::Ast& at, const ExprResult& recv,
                          int32_t ix, ExprResult v) {
    StampGuard pos(*this, at);
    emit_inline_field_check(*recv.unboxed_class, static_cast<size_t>(ix),
                            v.slot);
    store_into(recv.slot + ix, v);
  }

  // N contiguous slots named after a run's fields. `prefix` is only the
  // debug name: the class for a fresh run, the parameter for a bound one.
  int32_t alloc_run_slots(const peg::Ast& at, std::string_view prefix,
                          const std::vector<std::string>& layout) {
    int32_t base = next_slot_;
    for (const auto& field : layout)
      alloc_slot(at, culebra::format("({}.{})", prefix, field));
    return base;
  }

  // A fresh run of N slots for an unboxed instance's fields: allocated AND
  // initialized to each field's typed zero — what a boxed instance's
  // FieldsInit starts the field at, so a constructor that leaves a field
  // alone reads the same `0.0` either way. A slot `alloc_slot` reserves
  // mid-compile does not otherwise get any init for free, and
  // `emit_inline_body` storing into it (`dst_is_fresh=false`, so it
  // releases whatever was there first) needs it to hold something safe to
  // release.
  int32_t alloc_zeroed_run(const peg::Ast& at, const peg::Ast& cls,
                           std::string_view class_name,
                           const std::vector<std::string>& layout) {
    int32_t base = alloc_run_slots(at, class_name, layout);
    for (size_t k = 0; k < layout.size(); k++) {
      int32_t z = alloc_temp(at);
      emit(Op::LoadConst, z,
           zero_const(culebra::field_type_name(flat_field_type(cls, k))));
      store_into(base + static_cast<int32_t>(k), ExprResult{z, true},
                /*dst_is_fresh=*/false);
    }
    return base;
  }

  // Compile one `@value` member body into this chunk, with `self` pointing at
  // `self_base` and the parameters bound to `args`. Eligibility is the
  // caller's; this is the splice itself.
  //
  // The body's own scope is pushed and popped here, so its locals go through
  // the ordinary release ladder. Neither `self_base` nor `out_base` is in
  // that scope — the caller allocated both — which is what lets the result
  // outlive the splice instead of being released by the pop.
  //
  // A constructor's result IS the run it filled (`new`'s value is the
  // instance, whatever its body's last expression was); a method's is its
  // tail expression, copied out to `out_base` before the pop. `site` is the
  // call the splice stands for.
  ExprResult emit_inline_body(const peg::Ast& site, const peg::Ast& member,
                              const peg::Ast& cls_ast, int32_t self_base,
                              const std::vector<std::string>* layout,
                              const std::vector<InlineParam>& ps,
                              const std::vector<ExprResult>& args,
                              const std::vector<const peg::Ast*>& check_at,
                              bool is_ctor, int32_t out_base,
                              const std::vector<std::string>* out_layout) {
    using namespace peg::udl;
    auto mv = culebra::view_method(member);
    const peg::Ast& body = **mv.body;
    // The frame first: its floor is the scope about to open.
    InMember env(*this, member, cls_ast, self_base, layout);
    push_scope(member, /*owned_mark=*/false);
    bind_inline_params(ps, args, check_at);
    // The body's temps end with the body (compile_scoped_expr_into's order),
    // as a boxed call's end with its frame, not at the end of the caller's
    // statement. Marked after the parameters are bound, since binding takes
    // the caller's argument temps off that list.
    const size_t temp_base = stmt_temps_.size();
    const int32_t temp_slot_base = next_slot_;
    // A constructor's field parameters store into the run before the body,
    // as the boxed `new` stores them before its own statements — through
    // the same field type check, reported at the `new` as the boxed
    // prologue's stores are.
    if (is_ctor) {
      StampGuard pos(*this, member);
      for (size_t i = 0; i < ps.size(); i++) {
        if (!ps[i].field) continue;
        const Binding* b = lookup_name(ps[i].name);
        auto at = std::find(layout->begin(), layout->end(), ps[i].name);
        assert(b && at != layout->end() && "a field parameter names a field");
        auto ix = static_cast<size_t>(at - layout->begin());
        // An annotated parameter was just checked against the same scalar
        // type (check_field_params holds the two identical), so only an
        // unannotated `@x` on a typed field has the field's check to make.
        if (ps[i].type.empty()) emit_inline_field_check(cls_ast, ix, b->slot);
        store_into(self_base + static_cast<int32_t>(ix),
                   ExprResult{b->slot, /*owned=*/false});
      }
    }
    // A member the caller proved leaves a run of its own class
    // (inline_body_end, asked before out_base was allocated as a run) has
    // its tail compiled through the SAME splice machinery as any other
    // chain, not the ordinary compile_expr descent — compile_expr's own
    // postfix entry point (compile_call) never allows a chain to end holding
    // the class itself, so it would come back boxed and leave out_base's
    // slots past the first one whatever alloc_zeroed_run nil-initialized
    // them to (Bug 3, session postmortem). The caller having already
    // proven eligibility is what makes the dereference below safe.
    auto compile_tail = [&](const peg::Ast& t) {
      if (is_ctor || !out_layout) return compile_expr(t);
      auto r = try_inline_value_chain(t, ChainEnd::Run);
      assert(r && "inline_body_end already proved this tail is a run");
      return *r;
    };
    ExprResult tail{-1, false};
    if (body.tag == "STATEMENTS"_) {
      for (size_t i = 0; i + 1 < body.nodes.size(); i++)
        compile_statement(*body.nodes[i]);
      if (!body.nodes.empty()) tail = compile_tail(*body.nodes.back());
    } else {
      tail = compile_tail(body);
    }
    // Copy the method's result out of the scope about to pop. A tail that is
    // itself an unboxed run copies slot for slot — this is the case
    // compile_body_into could not serve, since it stores one value into one
    // slot and would collapse the run.
    if (!is_ctor && tail.slot >= 0) {
      if (tail.unboxed && out_layout) {
        copy_run(out_base, tail.slot, out_layout->size(),
                 /*dst_is_fresh=*/false);
      } else {
        store_into(out_base, tail, /*dst_is_fresh=*/false);
      }
    }
    // The return type's check the boxed frame makes at its exit
    // (emit_return_type_check), reported where it reports it: at the call.
    // A run needs none: inline_body_end only splices one under an annotation
    // every instance passes.
    if (!is_ctor && !out_layout) {
      if (auto rt = member_return_type(member); !rt.empty()) {
        StampGuard pos(*this, site);
        emit_type_check(rt, out_base, "return value");
      }
    }
    sweep_temps(temp_base, temp_slot_base);
    pop_scope();
    if (is_ctor) return {self_base, /*owned=*/false, -1, layout, &cls_ast};
    return {out_base, /*owned=*/false, -1, out_layout,
           out_layout ? &cls_ast : nullptr};
  }

  StaticCallee head_callee(const peg::Ast& head, const ExprResult& res) {
    using namespace peg::udl;
    if (res.chunk >= 0) return {res.chunk};
    if (head.tag != "IDENTIFIER"_) return {};
    const Binding* b = lookup_at(head);
    if (!b) return {};
    return {b->known.chunk, b->known.cell,
            b->known.via_mono && b->known.chunk >= 0
                ? mono_reach(b->known.chunk)
                : Chunk::Reach::Direct};
  }

  // What `Name.new(...)` reaches. A constructor arrives through the class
  // object rather than by being the head, so it is the one step down a
  // postfix chain that resolves — and only that step: `f().new(...)` is
  // whatever the call returned, and `a.b.new(...)` is whatever `a.b` is.
  // Asked at the property call itself, which is where the shape is still
  // visible and where the CallM it answers for is emitted.
  StaticCallee postfix_ctor_callee(const peg::Ast& at, const peg::Ast& post) {
    const peg::Ast* head = culebra::new_call_head(at);
    if (!head || at.nodes[1].get() != &post) return {};
    const Binding* b = lookup_at(*head);
    if (!b) return {};
    // `lazy` is exactly "the value of this name is still a run-time
    // question": a member's own class name is read off the receiver, and a
    // forward reference holds a sentinel until its declaration runs. Both
    // keep the chunk and check it at the site.
    return {b->known.ctor, b->known.cell,
            b->lazy ? Chunk::Reach::Guarded : Chunk::Reach::Direct};
  }

  // The `@value` class a construction's head names (`Name.new(...)` or
  // `Name(...)`, culebra::construction_call), when its layout is flat enough
  // to unbox — the same binding-and-shape question postfix_ctor_callee asks,
  // answered with the declaration instead of the chunk. A `Name(...)` whose
  // name holds no such class (a function, an ordinary class) answers nullptr
  // here like any other name.
  const peg::Ast* postfix_value_class(const peg::Ast& head) {
    // Only a class declaration grants this, to its own name, and only where
    // it is the one writer of that name in its scope (sole_class_decls):
    // the name holds this class or nothing yet. A lazy binding (the
    // declaration is still running: a static value, or a function made in
    // one) leaves "nothing yet" to run time, and the emitting caller asks
    // it (guard_lazy) before it lays an instance out. A member's own name,
    // read off the receiver, is a question about WHICH class and is never
    // granted one; in a body being spliced in it is the class being
    // spliced, found by its declaration's binding where one is in scope.
    const Binding* b = lookup_at(head);
    // The body's own name with no binding of the class open: a body a field
    // run reached (field_runs_), whose class is the frame's all the same.
    const MemberFrame* in =
        member_frames_.empty() ? nullptr : &member_frames_.back();
    bool own = !b && in && !in->own_name.empty() && head.token == in->own_name;
    const peg::Ast* cls = b     ? b->known.value_class
                          : own ? in->class_ast
                                : stdlib_value_class(head.token);
    // Which class the name means is resolve.h's answer where it is written;
    // the scope, asked from wherever this runs, only says whether it unboxes.
    auto named = analysis_.constructed_names.find(&head);
    if (named == analysis_.constructed_names.end())
      return b || own ? nullptr : cls;
    return cls && class_name_node(*cls) == named->second ? cls : nullptr;
  }

  // A stdlib module's flat `@value` class (`Vector2`, ...), by its unshadowed
  // namespace name. No binding carries one: every stdlib lazy module
  // resolves at run time through the namespace registry
  // (`_lazy_ns_register`, `stdlib_preamble.h`), so `stdlib_value_classes` is
  // the declaration under its NAME (register_value_class_layout).
  const peg::Ast* stdlib_value_class(std::string_view name) const {
    if (!is_stdlib_namespace(name)) return nullptr;
    auto it = analysis_.stdlib_value_classes.find(name);
    return it == analysis_.stdlib_value_classes.end() ? nullptr : it->second;
  }

  static const peg::Ast* class_name_node(const peg::Ast& cls) {
    return cls.nodes[culebra::first_non_decorator_index(cls)].get();
  }

  // `Own.new(args)` or `Own(args)`, with or without a chain after it: a
  // construction of a member's class under the name its body calls it by
  // (`own`, empty when the body has none).
  static bool is_own_construction(const peg::Ast& n, std::string_view own) {
    auto cc = culebra::construction_call(n);
    return !own.empty() && cc && cc->name->token == own;
  }

  // How the chain from `i` on ends: whether it only asks an unboxed value
  // things it can answer without an object, and what is left when it has.
  // A member step leaves what its body leaves (inline_body_end), the same
  // answer the emitter sizes the step's result by. Decided before anything
  // is emitted.
  ChainEnd chain_end(const peg::Ast& at, size_t i, const peg::Ast& class_ast,
                     std::string_view class_name,
                     const std::vector<std::string>* layout) {
    using namespace peg::udl;
    while (i < at.nodes.size()) {
      const auto& post = *at.nodes[i];
      if (post.original_tag != "DOT"_) return ChainEnd::Declined;
      bool call = i + 1 < at.nodes.size() &&
                  at.nodes[i + 1]->original_tag == "ARGUMENTS"_;
      if (!call) {
        // A declared field read is the scalar leaf a chain may end on.
        bool leaf = i + 1 == at.nodes.size() &&
                    std::find(layout->begin(), layout->end(), post.token) !=
                        layout->end();
        return leaf ? ChainEnd::Scalar : ChainEnd::Declined;
      }
      const peg::Ast* m = value_method_ast(class_ast, post.token);
      if (!m) return ChainEnd::Declined;
      auto ps = inline_params(*m);
      if (!ps || !positional_args_match(*ps, *at.nodes[i + 1]))
        return ChainEnd::Declined;
      ChainEnd step = inline_body_end(*m, /*is_ctor=*/false, class_ast,
                                      class_name, layout);
      if (step == ChainEnd::Declined) return step;
      i += 2;
      // A scalar result must end the chain.
      if (step == ChainEnd::Scalar)
        return i == at.nodes.size() ? ChainEnd::Scalar : ChainEnd::Declined;
    }
    return ChainEnd::Run;
  }

  // `C.new(args)` or `C(args)` and the steps after it, for a flat `@value`
  // class whose constructor splices with these arguments and whose every
  // later step stays unboxed: what the lookahead and the emitter both need,
  // derived once. `end` is Scalar or Run; `args` is the index of the
  // constructor's ARGUMENTS (culebra::construction_call).
  struct ConstructionChain {
    const peg::Ast* cls;
    std::string_view class_name;
    const std::vector<std::string>* layout;
    const peg::Ast* ctor;
    std::vector<InlineParam> params;
    ChainEnd end;
    size_t args;
  };
  std::optional<ConstructionChain> construction_chain(const peg::Ast& ast) {
    auto cc = culebra::construction_call(ast);
    if (!cc) return std::nullopt;
    const peg::Ast* cls = postfix_value_class(*cc->name);
    if (!cls) return std::nullopt;
    auto vc = value_class_of(*cls);
    if (!vc) return std::nullopt;
    const peg::Ast* ctor = value_ctor_ast(*cls);
    if (!ctor ||
        !inline_body_ok(*ctor, /*is_ctor=*/true, *cls, vc->name, vc->layout))
      return std::nullopt;
    auto cps = inline_params(*ctor);
    if (!cps || !positional_args_match(*cps, *ast.nodes[cc->args]))
      return std::nullopt;
    ChainEnd end = chain_end(ast, cc->args + 1, *cls, vc->name, vc->layout);
    if (end == ChainEnd::Declined) return std::nullopt;
    return ConstructionChain{cls,  vc->name,        vc->layout, ctor,
                             std::move(*cps), end, cc->args};
  }

  // The lookahead for a consumer that takes a run: does `ast` resolve,
  // staying unboxed, to an instance of a flat `@value` class, and which? A
  // chain that ends in a scalar is not one, whatever it constructed on the
  // way. No emission — every answer here is cheap to ask and cheap to throw
  // away, which is what lets a fold decide whether an operator applies
  // BEFORE it commits to compiling either operand.
  const peg::Ast* chain_resolves_to_class(const peg::Ast& ast) {
    using namespace peg::udl;
    // A bare read of a local the whole-scope walk already proved unboxed
    // (Binding::unboxed_class) is a run as it stands — what lets
    // `v = v + g * DT` fold the same way a literal `C.new(...) + C.new(...)`
    // does, `v` playing operand[0]'s role (spec §15.3).
    if (ast.tag == "IDENTIFIER"_) return run_class_named(ast);
    // A field run (`b.vel`) and a chain on one that ends holding its class.
    if (auto fc = field_chain(ast))
      return fc->end == ChainEnd::Run ? fc->head.unboxed_class : nullptr;
    // A chain on such a local that ends still holding its class
    // (`v.rot(w)`): the steps splice onto the local's run.
    if (ast.tag == "CALL"_ && ast.nodes.size() >= 2 &&
        ast.nodes[0]->tag == "IDENTIFIER"_ && ast.nodes[0]->token != "self")
      if (const peg::Ast* cls = run_class_named(*ast.nodes[0])) {
        auto vc = value_class_of(*cls);
        return vc && chain_end(ast, 1, *cls, vc->name, vc->layout) ==
                         ChainEnd::Run
                   ? cls
                   : nullptr;
      }
    auto chain = construction_chain(ast);
    return chain && chain->end == ChainEnd::Run ? chain->cls : nullptr;
  }

  // The flat `@value` class a bare name holds as a run, for the lookahead:
  // a binding already proven unboxed (Binding::unboxed_class), or — while a
  // whole-scope round is deciding — a candidate of that round the name
  // means where it is written (assumed_runs_). A candidate's own walk
  // (ValueWalk::live) asks the same of the occurrences it classifies; this
  // is the same assumption for everything those walks and the candidates'
  // own declarations ask through unboxed_value_expr_class, so a `let w2 =
  // w + g` and a `w2 = w + g` can lean on a `w` decided in the same round.
  // A member body being asked about (member_frames_) has names of its own
  // and may come from another source, where a position means nothing here.
  const peg::Ast* run_class_named(const peg::Ast& name) {
    if (assumed_runs_ && member_frames_.empty())
      if (auto it = assumed_runs_->find(name.token);
          it != assumed_runs_->end() &&
          name.position >= it->second.decl->position + it->second.decl->length)
        return it->second.cls;
    const Binding* b = lookup_at(name);
    return b ? b->unboxed_class : nullptr;
  }
  // The round deciding now (precheck_value_bindings_at), for the lookahead
  // and dunder_splices; null outside one.
  const AssumedRuns* assumed_runs_ = nullptr;
  SpliceCache* round_splices_ = nullptr;
  // Whether each assignment the round has asked about compiles in two
  // versions (statement_versioned), until an assumption drops.
  std::unordered_map<const peg::Ast*, bool>* round_versioned_ = nullptr;

  // A postfix chain rooted at a run — a local already proven unboxed
  // (Binding::unboxed_class), or a field run (`b.vel.x`, §5.3.6) — and how
  // its steps, from `from` on, end: the lookahead the Run case of
  // try_inline_value_chain commits on. `self` is not one: a member's
  // receiver ends a run only as its own tail, which receiver_refs_stay_unboxed
  // governs.
  struct NameChain {
    ExprResult head;
    std::string_view class_name;
    ChainEnd end;
    size_t from = 1;
  };
  std::optional<NameChain> name_chain(const peg::Ast& ast) {
    using namespace peg::udl;
    if (auto fc = field_chain(ast)) return fc;
    if (ast.tag != "CALL"_ || ast.nodes.size() < 2 ||
        ast.nodes[0]->tag != "IDENTIFIER"_ || ast.nodes[0]->token == "self")
      return std::nullopt;
    auto head = name_run(*ast.nodes[0]);
    if (!head) return std::nullopt;
    auto vc = value_class_of(*head->unboxed_class);
    if (!vc) return std::nullopt;
    ChainEnd end = chain_end(ast, 1, *head->unboxed_class, vc->name,
                             head->unboxed);
    if (end == ChainEnd::Declined) return std::nullopt;
    return NameChain{*head, vc->name, end};
  }
  // The chain's steps spliced onto its head.
  ExprResult splice_name_chain(const NameChain& nc, const peg::Ast& ast) {
    return splice_trailing_chain(nc.head, ast, nc.from, *nc.head.unboxed_class,
                                 nc.class_name, nc.head.unboxed);
  }

  // A statement's read of a field holding a flat `@value` instance (`b.vel`,
  // `@q`, §5.3.6): the receiver's binding and the field, and the run of the
  // declaration the field's annotation names where the statement is
  // (field_run_class) — its slots once the statement's guard has unboxed the
  // field's instance, held +1 in `box`.
  struct FieldRun {
    const Binding* recv;
    const peg::Ast* recv_node;  // one occurrence of the receiver's name
    std::string_view field;
    ExprResult run;
    int32_t recv_slot = -1;  // the receiver, as the guard read it
    int32_t box = -1;
  };
  // What the version of a statement compiling now, or asked about, reads as
  // field runs; null everywhere else.
  const std::vector<FieldRun>* field_runs_ = nullptr;
  struct FieldRunsOn {
    Compiler& c;
    const std::vector<FieldRun>* saved;
    FieldRunsOn(Compiler& comp, const std::vector<FieldRun>& runs)
        : c(comp), saved(comp.field_runs_) {
      c.field_runs_ = &runs;
    }
    ~FieldRunsOn() { c.field_runs_ = saved; }
    FieldRunsOn(const FieldRunsOn&) = delete;
    FieldRunsOn& operator=(const FieldRunsOn&) = delete;
  };

  // `name.field` heading a postfix chain, where it reads the field rather
  // than calls it.
  static bool field_read_head(const peg::Ast& ast) {
    using namespace peg::udl;
    return ast.tag == "CALL"_ && ast.nodes.size() >= 2 &&
           ast.nodes[0]->tag == "IDENTIFIER"_ &&
           ast.nodes[1]->original_tag == "DOT"_ &&
           !(ast.nodes.size() > 2 &&
             ast.nodes[2]->original_tag == "ARGUMENTS"_);
  }

  // The field run a postfix chain starts with (`b.vel`, `b.vel.x`,
  // `b.q.spin(w)`). In a body being spliced in the receiver's name is the
  // body's own, which binds nothing of the statement's, so nothing matches
  // there.
  const FieldRun* field_run_of(const peg::Ast& ast) {
    if (!field_runs_ || !field_read_head(ast)) return nullptr;
    const Binding* b = lookup_at(*ast.nodes[0]);
    if (!b) return nullptr;
    for (const auto& r : *field_runs_)
      if (r.recv == b && r.field == ast.nodes[1]->token) return &r;
    return nullptr;
  }

  // A postfix chain on a field run, its steps starting after the field.
  std::optional<NameChain> field_chain(const peg::Ast& ast) {
    const FieldRun* r = field_run_of(ast);
    if (!r) return std::nullopt;
    const peg::Ast& cls = *r->run.unboxed_class;
    auto class_name = value_class_of(cls)->name;
    ChainEnd end = chain_end(ast, 2, cls, class_name, r->run.unboxed);
    if (end == ChainEnd::Declined) return std::nullopt;
    return NameChain{r->run, class_name, end, 2};
  }

  // --- A statement over field runs, in two versions (§5.3.6) ---------------
  //
  // A field's value is a box, and every read of one is a property read
  // compiled for whatever the field may hold. A statement whose reads of a
  // field holding a flat `@value` instance could be the run machinery's own
  // (`b.vel = b.vel + g * k`) is compiled twice: a guard reads each such
  // field with no effect (PropPeek), checks that its instance is the one
  // declaration the statement was compiled against (DeclMatch) and unboxes
  // it (ValueUnbox); the version after the guard reads the fields as those
  // runs, and the version a failed check jumps to is the statement as
  // written. The field may hold nil, another class of the name, or an
  // instance a second compile of the declaration built: the statement then
  // runs as written.
  //
  // The guard reads every field before the statement starts, where the
  // statement itself reads each one at its turn. The two agree only while
  // nothing between could write the field, so the first version is taken
  // only for a statement that runs none of the program's code at all: the
  // run machinery's splices and arithmetic on numbers (pure_scalar,
  // pure_run), each argument bound the way the splice binds it.

  // The flat `@value` class the annotation of `recv`'s field `field` names,
  // resolved where `recv` is written, or — when nothing of the program's
  // declares the name there — a stdlib module's; null for anything else.
  const peg::Ast* field_run_class(const peg::Ast& recv,
                                  std::string_view field) {
    auto name = field_class_name(recv, field);
    if (name.empty()) return nullptr;
    const peg::Ast* cls = nullptr;
    if (const peg::Ast* at = analysis_.class_declared_at(recv, name))
      cls = at->parent.lock().get();
    else if (!lookup_name(name))
      cls = stdlib_value_class(name);
    return cls && value_class_of(*cls) ? cls : nullptr;
  }

  // The field runs `e` reads, one per receiver and field however often it
  // names them: each `name.field` (or `@field`) whose receiver's class says
  // what its annotation names (field_run_class), read through a binding that
  // holds one value for the whole statement. Not inside a nested function,
  // which the statement does not run.
  void collect_field_runs(const peg::Ast& e, std::vector<FieldRun>& out) {
    if (declares_own_names(e)) return;
    if (field_read_head(e)) add_field_run(*e.nodes[0], e.nodes[1]->token, out);
    for (const auto& n : e.nodes) collect_field_runs(*n, out);
  }
  void add_field_run(const peg::Ast& head, std::string_view field,
                     std::vector<FieldRun>& out) {
    const Binding* b = lookup_at(head);
    if (!b || b->lazy || b->conditional || b->awaits_implicit ||
        b->mut_slot >= 0 || b->unboxed_class)
      return;
    for (const auto& r : out)
      if (r.recv == b && r.field == field) return;
    const peg::Ast* cls = field_run_class(head, field);
    if (!cls) return;
    out.push_back({b, &head, field,
                   ExprResult{-1, /*owned=*/false, -1,
                              value_class_of(*cls)->layout, cls}});
  }

  // The runs a statement part reads when its version reading them is pure
  // (`pure()`, asked with them on), else nullopt. Never inside a body being
  // spliced in or a version already reading runs.
  template <class Pure>
  std::optional<std::vector<FieldRun>> field_run_plan(
      const peg::Ast& part, Pure&& pure, const FieldRun* target = nullptr) {
    if (analysis_.value_layouts.empty() || !member_frames_.empty() ||
        field_runs_)
      return std::nullopt;
    Lookahead ahead(*this);
    std::vector<FieldRun> runs;
    if (target) runs.push_back(*target);
    collect_field_runs(part, runs);
    if (runs.empty()) return std::nullopt;
    FieldRunsOn on(*this, runs);
    if (!pure()) return std::nullopt;
    return runs;
  }

  // Emits the guard, then `fast` with the runs on, then `slow`, where every
  // failed check lands. Each version leaves its result where the caller
  // merges them, in slots taken before; its temps end with it, and it starts
  // from the position the statement had, as the statement compiled once
  // would. The runs the guard and the versions lay out are the statement's
  // own: the scope around them gives their slots back where it ends, so a
  // statement leaves the frame no larger than it found it.
  template <class Fast, class Slow>
  void compile_versions(const peg::Ast& at, std::vector<FieldRun>& runs,
                        Fast&& fast, Slow&& slow) {
    const uint32_t line = pend_line_, col = pend_col_;
    push_scope(at, /*owned_mark=*/false);
    // The guard's temps first, held to the statement's end, so every run
    // laid out after them goes back with the scope.
    std::vector<size_t> misses;
    for (auto& r : runs) {
      auto recv = read_binding(*r.recv_node, *r.recv);
      r.recv_slot = recv.slot;
      r.box = alloc_temp(*r.recv_node);
      misses.push_back(emit(Op::PropPeek, r.box, 0, prop_site(r.field),
                            recv.slot));
      misses.push_back(emit(Op::DeclMatch, r.box, 0,
                            class_decl_index(*r.run.unboxed_class),
                            static_cast<int32_t>(r.run.unboxed->size())));
    }
    for (auto& r : runs) {
      r.run.slot = alloc_run_slots(
          *r.recv_node, value_class_of(*r.run.unboxed_class)->name,
          *r.run.unboxed);
      emit(Op::ValueUnbox, r.run.slot, r.box,
           static_cast<int32_t>(r.run.unboxed->size()));
    }
    [[maybe_unused]] const size_t fast_from = chunk_.code.size();
    {
      FieldRunsOn on(*this, runs);
      TempScope ts(*this);
      fast();
    }
    assert(calls_nothing_since(fast_from) &&
           "a version over field runs called code a program wrote");
    size_t done = emit(Op::Jump, 0);
    for (size_t m : misses) patch_to_here(m);
    pend_line_ = line;
    pend_col_ = col;
    {
      TempScope ts(*this);
      slow();
    }
    patch_to_here(done);
    pop_scope();
  }

  // Whether the code from `from` on holds no kRunsCode instruction, one that
  // can run code a program wrote whatever its operands are: a call, a
  // property read or write (a getter, a setter), a subscript (`__index__`),
  // a string made of a value (`__str__`), a run reboxed for a consumer. An
  // operator can too, on an object; that its operands are numbers and runs
  // is pure_scalar's and pure_run's to promise, which no instruction says.
  bool calls_nothing_since(size_t from) const {
    for (size_t pc = from; pc < chunk_.code.size(); ++pc)
      if (op_effect(chunk_.code[pc].op).flags & kRunsCode) return false;
    return true;
  }

  // The names a member body being walked binds (pure_body): the class of
  // the run a name holds, or null for a scalar. Its `self` is the frame's.
  using PureEnv = std::map<std::string_view, const peg::Ast*, std::less<>>;

  // Whether compile_expr makes a scalar of `e` in a statement's version over
  // field runs, running nothing of the program's on the way. `env` holds a
  // member body's names; null at the statement, whose names are the scope's.
  bool pure_scalar(const peg::Ast& e, const PureEnv* env) {
    using namespace peg::udl;
    if (literal_scalar(e)) return true;
    switch (e.tag) {
      case "IDENTIFIER"_: {
        if (!env) return static_number(e);
        auto it = env->find(e.token);
        return it != env->end() && !it->second;
      }
      case "UNARY_MINUS"_:
        return e.nodes.size() >= 2 && pure_scalar(*e.nodes[1], env);
      case "ADDITIVE"_:
      case "MULTIPLICATIVE"_:
        // compile_fold's boxed form, over scalars only: each op one dispatch
        // that no class can answer for.
        for (size_t i = 0; i < e.nodes.size(); i++)
          if (i % 2 ? !binary_op_for_token(e.nodes[i]->token)
                    : !pure_scalar(*e.nodes[i], env))
            return false;
        return e.nodes.size() >= 3;
      case "CALL"_:
        return pure_math_call(e, env) ||
               pure_chain(e, ChainEnd::Scalar, env) != nullptr;
      default:
        return false;
    }
  }

  // `Math.f(args)` over scalars, the direct call Op::NsCall makes
  // (ns_call_head): a stdlib function, which runs nothing of the program's.
  bool pure_math_call(const peg::Ast& e, const PureEnv* env) {
    return e.nodes.size() == 3 && e.nodes[0]->token == "Math" &&
           ns_call_head(e) &&
           std::ranges::all_of(e.nodes[2]->nodes, [&](const auto& a) {
             return pure_scalar(*a, env);
           });
  }

  // A postfix chain the run machinery splices, ending as `want`: on a field
  // run, a run a name holds, a construction, or (for a scalar) a run-headed
  // expression — the heads try_inline_value_chain, try_inline_name_chain and
  // try_inline_run_headed_chain take. The class its head is a run of, whose
  // run a chain ending in one still holds; null when it is not pure so.
  const peg::Ast* pure_chain(const peg::Ast& e, ChainEnd want,
                             const PureEnv* env) {
    using namespace peg::udl;
    if (e.tag != "CALL"_ || e.nodes.empty()) return nullptr;
    const peg::Ast& head = *e.nodes[0];
    const peg::Ast* cls = nullptr;
    size_t from = 1;
    if (const FieldRun* r = env ? nullptr : field_run_of(e)) {
      cls = r->run.unboxed_class;
      from = 2;
    } else if (head.tag == "IDENTIFIER"_ && head.token == "self") {
      if (env) cls = member_frames_.back().class_ast;
    } else if (head.tag == "IDENTIFIER"_) {
      if (!env) {
        cls = run_class_named(head);
      } else if (auto it = env->find(head.token); it != env->end()) {
        cls = it->second;
      }
    }
    auto ends = [&](const peg::Ast& c, size_t i) {
      auto vc = value_class_of(c);
      return vc && chain_end(e, i, c, vc->name, vc->layout) == want &&
             pure_steps(e, i, c, env);
    };
    if (cls) return ends(*cls, from) ? cls : nullptr;
    if (auto chain = construction_chain(e)) {
      // The constructor's arguments compile as values (compile_args).
      std::vector<const peg::Ast*> kinds;
      for (const auto& a : e.nodes[chain->args]->nodes) {
        if (!pure_scalar(*a, env)) return nullptr;
        kinds.push_back(nullptr);
      }
      return chain->end == want &&
                     pure_body(*chain->ctor, /*is_ctor=*/true, *chain->cls,
                               chain->params, kinds) &&
                     pure_steps(e, chain->args + 1, *chain->cls, env)
                 ? chain->cls
                 : nullptr;
    }
    if (want != ChainEnd::Scalar || head.tag == "IDENTIFIER"_ ||
        e.nodes.size() < 2)
      return nullptr;
    const peg::Ast* hc = unboxed_value_expr_class(head);
    return hc && pure_run(head, *hc, env) && ends(*hc, 1) ? hc : nullptr;
  }

  // Each step of a chain on a run of `cls` from `from` on: a field read, or
  // a member spliced pure (pure_member).
  bool pure_steps(const peg::Ast& e, size_t from, const peg::Ast& cls,
                  const PureEnv* env) {
    using namespace peg::udl;
    for (size_t i = from; i + 1 < e.nodes.size(); i += 2) {
      const auto& args = *e.nodes[i + 1];
      if (args.original_tag != "ARGUMENTS"_) break;  // a field read ends it
      std::vector<const peg::Ast*> as;
      for (const auto& a : args.nodes) as.push_back(a.get());
      if (!pure_member(cls, value_method_ast(cls, e.nodes[i]->token), as, env))
        return false;
    }
    return true;
  }

  // A member `m` of `cls`, spliced with `args` bound to its parameters as
  // splice_member_arg binds them, its body pure for them: a method step, an
  // operator (one operand) or a negation (none).
  bool pure_member(const peg::Ast& cls, const peg::Ast* m,
                   const std::vector<const peg::Ast*>& args,
                   const PureEnv* env) {
    auto ps = m ? inline_params(*m) : std::nullopt;
    if (!ps || ps->size() != args.size()) return false;
    std::vector<const peg::Ast*> kinds;
    for (size_t j = 0; j < args.size(); j++) {
      auto k = pure_arg(cls, *m, (*ps)[j], *args[j], env);
      if (!k) return false;
      kinds.push_back(*k);
    }
    return pure_body(*m, /*is_ctor=*/false, cls, *ps, kinds);
  }

  // How a spliced member's parameter `p` takes `arg` (splice_member_arg): a
  // run of the argument's class when the parameter takes it as one, the
  // argument's value otherwise — the class, or null for a scalar, when the
  // argument is pure that way; nullopt when not. A body's own names hold no
  // binding while it is only asked about, so a bare one answers from `env`.
  std::optional<const peg::Ast*> pure_arg(const peg::Ast& cls,
                                          const peg::Ast& m,
                                          const InlineParam& p,
                                          const peg::Ast& arg,
                                          const PureEnv* env) {
    using namespace peg::udl;
    const peg::Ast* acls = nullptr;
    if (env && arg.tag == "IDENTIFIER"_) {
      if (auto it = env->find(arg.token); it != env->end()) acls = it->second;
    } else {
      acls = unboxed_value_expr_class(arg);
    }
    if (acls && param_takes_run(cls, m, p, *acls)) {
      if (!pure_run(arg, *acls, env)) return std::nullopt;
      return acls;
    }
    if (!pure_scalar(arg, env)) return std::nullopt;
    return nullptr;
  }

  // Whether compile_unboxed_value_expr makes a run of `cls` of `e`, running
  // nothing of the program's on the way.
  bool pure_run(const peg::Ast& e, const peg::Ast& cls, const PureEnv* env) {
    using namespace peg::udl;
    if ((e.tag == "ADDITIVE"_ || e.tag == "MULTIPLICATIVE"_) &&
        e.nodes.size() >= 3) {
      if (fold_resolves_to_class(e) != &cls) return false;
      auto f = fold_steps(e);
      if (!pure_run(*f.head, cls, env)) return false;
      return std::ranges::all_of(f.steps, [&](const FoldStep& s) {
        return pure_member(
            cls, s.dunder.empty() ? nullptr : value_method_ast(cls, s.dunder),
            {s.operand}, env);
      });
    }
    if (e.tag == "UNARY_MINUS"_ && e.nodes.size() >= 2)
      return unary_minus_resolves_to_class(e) == &cls &&
             pure_run(*e.nodes[1], cls, env) &&
             pure_member(cls, value_method_ast(cls, "__neg__"), {}, env);
    if (e.tag == "IDENTIFIER"_) {
      if (!env) return e.token != "self" && run_class_named(e) == &cls;
      auto it = env->find(e.token);
      return it != env->end() && it->second == &cls;
    }
    return pure_chain(e, ChainEnd::Run, env) == &cls;
  }

  // A member's body, spliced with `self` a run of `cls` and its parameters
  // bound as `kinds` says: its `let`s and a constructor's field stores over
  // scalars, its tail what the member leaves (inline_body_end).
  bool pure_body(const peg::Ast& m, bool is_ctor, const peg::Ast& cls,
                 const std::vector<InlineParam>& ps,
                 const std::vector<const peg::Ast*>& kinds) {
    using namespace peg::udl;
    auto vc = value_class_of(cls);
    if (!vc) return false;
    ChainEnd end = inline_body_end(m, is_ctor, cls, vc->name, vc->layout);
    if (end == ChainEnd::Declined) return false;
    InMember frame(*this, m, cls);
    PureEnv env;
    for (size_t i = 0; i < ps.size(); i++)
      env[ps[i].name] = ps[i].field ? nullptr : kinds[i];
    auto statement_ok = [&](const peg::Ast& s) {
      if (s.tag != "ASSIGNMENT"_) return false;
      auto av = culebra::view_assignment(s);
      if (av.compound || !av.rhs || !pure_scalar(*av.rhs, &env)) return false;
      if (const auto* name = culebra::assign_name_target(s, av)) {
        if (!av.is_let && !av.is_mut) return false;
        env[name->token] = nullptr;
        return true;
      }
      return is_ctor;  // `@x = v`: the run's own field
    };
    auto stmts = culebra::body_stmts(**culebra::view_method(m).body);
    if (is_ctor)
      return std::ranges::all_of(stmts, [&](auto* s) {
        return statement_ok(*s);
      });
    if (stmts.empty()) return true;
    for (size_t i = 0; i + 1 < stmts.size(); i++)
      if (!statement_ok(*stmts[i])) return false;
    return end == ChainEnd::Run ? pure_run(*stmts.back(), cls, &env)
                                : pure_scalar(*stmts.back(), &env);
  }

  // The field run a run expression's instance descends from: the receiver
  // whose own member made it — a fold's head, a negation's operand, a
  // chain's head — so its class is that field's instance's. Null for a run
  // made by a construction or held by a local.
  const FieldRun* run_lineage(const peg::Ast& e) {
    using namespace peg::udl;
    if ((e.tag == "ADDITIVE"_ || e.tag == "MULTIPLICATIVE"_) &&
        e.nodes.size() >= 3)
      return run_lineage(*fold_steps(e).head);
    if (e.tag == "UNARY_MINUS"_ && e.nodes.size() >= 2)
      return run_lineage(*e.nodes[1]);
    return field_run_of(e);
  }

  // The runs a right-hand side compile_unboxed_value_expr makes a run of
  // `cls` of — compile_assign_rhs a scalar of, `cls` null — is compiled in
  // two versions over, or nullopt.
  std::optional<std::vector<FieldRun>> rhs_plan(const peg::Ast& rhs,
                                                const peg::Ast* cls) {
    return field_run_plan(rhs, [&] {
      return cls ? pure_run(rhs, *cls, nullptr) : pure_scalar(rhs, nullptr);
    });
  }

  // The runs a write of a field, the assignment `node` (`name.field = rhs`,
  // `name.field op= rhs`), is compiled in two versions over, the field's own
  // first, or nullopt: the field's new value must be its own instance's
  // arithmetic (`b.vel = b.vel + g * k`, `@q *= s`), whose class is the
  // field's instance's (run_lineage), so the store keeps it.
  std::optional<std::vector<FieldRun>> field_write_plan(
      const peg::Ast& node, const culebra::AssignmentView& av) {
    using namespace peg::udl;
    if (av.lvalcnt != 2 || !av.rhs || !av.type_annotation.empty() ||
        (av.compound && av.op_base == "??"))
      return std::nullopt;
    const peg::Ast& head = *node.nodes[av.lvaloff];
    const peg::Ast& fin = *node.nodes[av.lvaloff + 1];
    // A well-known name's store checks its contract, which ValueStore leaves
    // to PropSet.
    if (head.tag != "IDENTIFIER"_ || fin.original_tag != "DOT"_ ||
        culebra::is_well_known_prop(fin.token))
      return std::nullopt;
    std::vector<FieldRun> target;
    {
      Lookahead ahead(*this);
      add_field_run(head, fin.token, target);
    }
    if (target.empty()) return std::nullopt;
    const peg::Ast& cls = *target[0].run.unboxed_class;
    auto vc = value_class_of(cls);
    return field_run_plan(
        *av.rhs,
        [&] {
          if (!av.compound)
            return run_lineage(*av.rhs) == &(*field_runs_)[0] &&
                   pure_run(*av.rhs, cls, nullptr);
          auto dunder = splice_dunder_for_token(av.op_base);
          return dunder_splices(dunder, cls, vc->name, vc->layout) &&
                 pure_member(cls, value_method_ast(cls, dunder), {av.rhs},
                             nullptr);
        },
        &target[0]);
  }

  // compile_unboxed_value_expr for a `let`'s right-hand side, or with its run
  // copied into the home of `into`, a binding it writes: in two versions
  // when `rhs` reads field runs, each copying its run into one home taken
  // before them — `into`'s, or a fresh one the `let` keeps.
  ExprResult compile_run_versions(const peg::Ast& rhs,
                                  const Binding* into = nullptr) {
    const peg::Ast* cls = unboxed_value_expr_class(rhs);
    auto plan = cls ? rhs_plan(rhs, cls) : std::nullopt;
    if (!plan) {
      auto r = compile_unboxed_value_expr(rhs);
      return into ? store_unboxed_home(*into, r) : r;
    }
    auto vc = value_class_of(*cls);
    ExprResult home =
        into ? ExprResult{into->slot, /*owned=*/false, -1,
                          into->unboxed_layout, into->unboxed_class}
             : ExprResult{alloc_run_slots(rhs, vc->name, *vc->layout),
                          /*owned=*/false, -1, vc->layout, cls};
    auto into_home = [&] {
      auto r = compile_unboxed_value_expr(rhs);
      copy_run(home.slot, r.slot, home.unboxed->size(),
               /*dst_is_fresh=*/false);
    };
    compile_versions(rhs, *plan, into_home, into_home);
    return home;
  }

  // compile_assign_rhs, in two versions when the right-hand side reads field
  // runs and comes out a scalar: both leave their value in one temp.
  ExprResult compile_rhs_versions(const peg::Ast& ast,
                                  const culebra::AssignmentView& av) {
    auto plan = av.rhs ? rhs_plan(*av.rhs, nullptr) : std::nullopt;
    if (!plan) return compile_assign_rhs(ast, av);
    int32_t dst = alloc_temp(ast);
    auto into_dst = [&] {
      store_into(dst, compile_assign_rhs(ast, av), /*dst_is_fresh=*/true);
    };
    compile_versions(*av.rhs, *plan, into_dst, into_dst);
    return {dst, /*owned=*/true};
  }

  // A field write: in two versions when field_write_plan has one — the
  // first a run, stored as an instance of the field's own class
  // (Op::ValueStore), the second `slow`, the write as written, both leaving
  // the assignment's value in one temp — else `slow` alone.
  template <class Slow>
  ExprResult compile_field_write(const peg::Ast& ast,
                                 const culebra::AssignmentView& av,
                                 Slow&& slow) {
    auto plan = field_write_plan(ast, av);
    if (!plan) return slow();
    const peg::Ast& fin = *ast.nodes[av.lvaloff + 1];
    int32_t dst = alloc_temp(ast);
    compile_versions(
        ast, *plan,
        [&] {
          const FieldRun& t = (*plan)[0];
          ExprResult run = t.run;
          if (av.compound) {
            auto dunder = splice_dunder_for_token(av.op_base);
            auto rhs =
                compile_spliced_operand(dunder, *t.run.unboxed_class, *av.rhs);
            auto r = try_inline_operator(ast, t.run, dunder, {rhs});
            assert(r && "field_write_plan promised the compound step splices");
            run = *r;
          } else {
            run = compile_unboxed_value_expr(*av.rhs);
          }
          chunk_.value_store_specs.push_back(
              {t.recv_slot, t.box, static_cast<int32_t>(t.run.unboxed->size()),
               packed_pos(fin)});
          // PropSet's position: the assignment.
          StampGuard pos(*this, ast);
          emit(Op::ValueStore, dst, run.slot, prop_site(fin.token),
               static_cast<int32_t>(chunk_.value_store_specs.size() - 1));
        },
        [&] { store_into(dst, slow(), /*dst_is_fresh=*/true); });
    return {dst, /*owned=*/true};
  }

  // `C.new(args)` or `C(args)` and everything after it — or, for a Run, a
  // chain on a local that ends in one (name_chain) — compiled as slots, for
  // a consumer that takes what `want` names (Scalar or Run). Returns nullopt
  // — before emitting anything — whenever any part of the chain fails to
  // qualify or it ends the other way, and the caller then compiles the
  // whole thing the ordinary boxed way. compile_call (any postfix chain in
  // the program) wants a scalar; a run is only for a caller whose own
  // lookahead (chain_resolves_to_class) already proved one is coming: an
  // operator's operand, a write's RHS, a member's own tail.
  std::optional<ExprResult> try_inline_value_chain(const peg::Ast& ast,
                                                   ChainEnd want) {
    using namespace peg::udl;
    // The emitting half of chain_resolves_to_class's IDENTIFIER case: a
    // proven-unboxed local is already sitting in its own home slots, so
    // "compiling" a bare read of it is just handing those back — no run to
    // allocate, nothing to splice.
    if (ast.tag == "IDENTIFIER"_) {
      if (want != ChainEnd::Run) return std::nullopt;
      const Binding* b = lookup_at(ast);
      if (!b || !b->unboxed_class) return std::nullopt;
      return ExprResult{b->slot, /*owned=*/false, -1, b->unboxed_layout,
                        b->unboxed_class};
    }
    // A chain on a local or a field run ending in a run (`v.rot(w)`,
    // `b.vel`). One ending in a scalar is try_inline_name_chain's, which
    // compile_call asks next.
    if (want == ChainEnd::Run)
      if (auto nc = name_chain(ast)) {
        if (nc->end != ChainEnd::Run) return std::nullopt;
        return splice_name_chain(*nc, ast);
      }
    auto chain = construction_chain(ast);
    if (!chain || chain->end != want) return std::nullopt;
    const peg::Ast* cls = chain->cls;
    auto class_name = chain->class_name;
    const auto* layout = chain->layout;

    // Committed. A name read while its declaration is still running owes the
    // guard its boxed read would have run, and here, ahead of the arguments,
    // is where that read sits.
    // A body of this class being spliced in asks nothing: it runs on an
    // instance, and none is built before the name is bound (the enclosing
    // construction, if that is what is being spliced, asked just above).
    bool own_body = !member_frames_.empty() &&
                    member_frames_.back().class_ast == cls;
    if (const Binding* named = own_body ? nullptr : lookup_at(*ast.nodes[0]))
      guard_lazy(*ast.nodes[0], *named);
    // The run and every later step's run belong to the caller's scope, so
    // they outlive each splice's own scope.
    auto fresh_run = [&] {
      return alloc_zeroed_run(ast, *cls, class_name, *layout);
    };
    auto compile_args = [&](const peg::Ast& args,
                            std::vector<ExprResult>& out,
                            std::vector<const peg::Ast*>& asts) {
      for (const auto& a : args.nodes) {
        out.push_back(compile_expr(*a));
        asts.push_back(a.get());
      }
    };
    int32_t base = fresh_run();
    std::vector<ExprResult> args;
    std::vector<const peg::Ast*> arg_asts;
    compile_args(*ast.nodes[chain->args], args, arg_asts);
    ExprResult cur = emit_inline_body(ast, *chain->ctor, *cls, base, layout,
                                      chain->params, args, arg_asts,
                                      /*is_ctor=*/true, /*out_base=*/-1,
                                      layout);
    return splice_trailing_chain(cur, ast, chain->args + 1, *cls, class_name,
                                 layout);
  }

  // `at.nodes[from..]`: a field read or an eligible same-class method call,
  // spliced onto an already-unboxed `cur` (the run a constructor produced,
  // or a fold's own accumulator) the same way regardless of which one
  // handed it here. Eligibility for all of it was already proven by
  // chain_end at the SAME `from` index before the caller committed to
  // anything — this is the emitting half, trusting that.
  ExprResult splice_trailing_chain(ExprResult cur, const peg::Ast& at,
                                   size_t from, const peg::Ast& cls,
                                   std::string_view class_name,
                                   const std::vector<std::string>* layout) {
    using namespace peg::udl;
    auto fresh_run = [&] {
      return alloc_zeroed_run(at, cls, class_name, *layout);
    };
    for (size_t i = from; i < at.nodes.size();) {
      const auto& post = *at.nodes[i];
      if (i + 1 >= at.nodes.size() ||
          at.nodes[i + 1]->original_tag != "ARGUMENTS"_) {
        int32_t ix = inline_field_index(cur, post.token);
        assert(ix >= 0 &&
               "a field read on a non-run result -- chain_end promised "
               "every step before this one leaves a run");
        return ExprResult{cur.slot + ix, /*owned=*/false};
      }
      const peg::Ast* m = value_method_ast(cls, post.token);
      auto ps = inline_params(*m);
      std::vector<ExprResult> margs;
      std::vector<const peg::Ast*> masts;
      const auto& args = at.nodes[i + 1]->nodes;
      for (size_t j = 0; j < args.size(); j++) {
        margs.push_back(splice_member_arg(cls, m, &(*ps)[j], *args[j]));
        masts.push_back(args[j].get());
      }
      bool run = inline_body_end(*m, /*is_ctor=*/false, cls, class_name,
                                 layout) == ChainEnd::Run;
      int32_t out_base = run ? fresh_run() : alloc_slot(at, "(value.ret)");
      cur = emit_inline_body(at, *m, cls, cur.slot, layout, *ps,
                             margs, masts, /*is_ctor=*/false, out_base,
                             run ? layout : nullptr);
      i += 2;
    }
    return cur;
  }
  // The runtime's Special an arithmetic opcode dispatches through on the
  // boxed path (`_dispatch_arith_special`/`CUL_NUM_BINOP`), for the subset
  // this inlines; its methods and the order they are asked in are the
  // runtime's (arith_asks).
  static std::optional<Special> special_for_op(Op op) {
    switch (op) {
      case Op::Add: return Special::Add;
      case Op::Sub: return Special::Sub;
      case Op::Mul: return Special::Mul;
      case Op::Div: return Special::Div;
      case Op::Mod: return Special::Mod;
      case Op::MatMul: return Special::Matmul;
      default: return std::nullopt;
    }
  }
  // The left operand's own method for an arithmetic opcode: what answers
  // first, so an LHS the compiler has proven a run reaches exactly it.
  static std::string_view dunder_for_op(Op op) {
    auto s = special_for_op(op);
    return s ? std::string_view(special_name(*s)) : std::string_view{};
  }

  // `lhs OP rhs`, where `lhs` is already an unboxed run: splice the class's
  // operator method the same way a `.method(...)` step in a chain does.
  // `args` are already-compiled — an operator's RHS is compiled
  // exactly once, by the caller, whether or not this succeeds, so a decline
  // here never throws work away. A parameter's type is checked at `at`, the
  // operator expression, where the boxed dispatch reports it (a method
  // call's argument reports at itself). Returns nullopt (having emitted nothing
  // beyond what the caller already compiled for the arguments) when the
  // class has no matching operator, or it is not splice-able — the caller's
  // fallback is the ordinary `emit(op, ...)` on `lhs.slot`, which is why
  // `lhs` must never be handed here unless the FOLD already confirmed the
  // operator exists (see `chain_resolves_to_class`'s use at the call site):
  // this function does not reify a declined `lhs` back to an object.
  std::optional<ExprResult> try_inline_operator(
      const peg::Ast& at, const ExprResult& lhs, std::string_view dunder,
      std::vector<ExprResult> args) {
    if (!lhs.unboxed_class) return std::nullopt;
    const peg::Ast& cls = *lhs.unboxed_class;
    size_t dec_end = culebra::first_non_decorator_index(cls);
    auto class_name =
        culebra::parse_generic_head(cls.nodes[dec_end]->token).outer;
    const peg::Ast* m = value_method_ast(cls, dunder);
    if (!m) return std::nullopt;
    auto ps = inline_params(*m);
    if (!ps || ps->size() != args.size()) return std::nullopt;
    ChainEnd end = inline_body_end(*m, /*is_ctor=*/false, cls, class_name,
                                   lhs.unboxed);
    if (end == ChainEnd::Declined) return std::nullopt;
    bool run = end == ChainEnd::Run;
    int32_t out_base = run ? alloc_zeroed_run(at, cls, class_name, *lhs.unboxed)
                           : alloc_slot(at, "(value.ret)");
    std::vector<const peg::Ast*> check_at(args.size(), &at);
    return emit_inline_body(at, *m, cls, lhs.slot, lhs.unboxed, *ps,
                            args, check_at, /*is_ctor=*/false, out_base,
                            run ? lhs.unboxed : nullptr);
  }

  // Pure lookahead for an ADDITIVE/MULTIPLICATIVE fold, mirroring
  // chain_resolves_to_class's role for a fold-shaped node instead of a
  // CALL-shaped one: does its head (fold_steps) start unboxed, and does
  // every step's dunder splice on that class? The scan checks the SAME
  // three things try_inline_operator checks when it actually splices — the
  // member exists, is eligible, and its arity matches one argument — not
  // just that the operator has a dunder at all; a syntactic-only check would let compile_fold's accumulator
  // become unboxed for an operator that then declines, with no way back
  // short of reifying mid-fold. No emission — cheap to ask, cheap to throw
  // away.
  const peg::Ast* fold_resolves_to_class(const peg::Ast& ast) {
    if (ast.nodes.size() < 3) return nullptr;
    // The head may itself be an operator (`p * 0.5 + v`): any of the three
    // run shapes, compiled by compile_unboxed_value_expr.
    auto f = fold_steps(ast);
    const peg::Ast* cls = unboxed_value_expr_class(*f.head);
    if (!cls) return nullptr;
    auto vc = value_class_of(*cls);
    if (!vc) return nullptr;
    if (!fold_steps_splice_ok(f, *cls, vc->name, vc->layout)) return nullptr;
    return cls;
  }

  // Pure lookahead for UNARY_MINUS, mirroring fold_resolves_to_class: does
  // the operand resolve unboxed, and does its class have a splice-able,
  // no-argument `__neg__`?
  const peg::Ast* unary_minus_resolves_to_class(const peg::Ast& ast) {
    using namespace peg::udl;
    if (ast.nodes.size() < 2) return nullptr;
    const peg::Ast* cls = unboxed_value_expr_class(*ast.nodes[1]);
    if (!cls) return nullptr;
    auto vc = value_class_of(*cls);
    if (!vc) return nullptr;
    auto class_name = vc->name;
    const auto* layout = vc->layout;
    return neg_operator_splice_ok(*cls, class_name, layout) ? cls : nullptr;
  }

  // One left fold for every [operand, op-token]* chain the ADDITIVE/
  // MULTIPLICATIVE(/BIT_*/SHIFT) grammar levels share; the eleven tokens
  // are disjoint across the levels, so one function serves all of them.
  //
  // `allow_trailing_class` gates whether operand[0] may even ATTEMPT to
  // start unboxed (fold_resolves_to_class is only asked when it is true) —
  // not just whether the final accumulator may end that way. Reached
  // through the ordinary, universal compile_expr dispatch (the ADDITIVE/
  // MULTIPLICATIVE case below) this is always false: compile_expr's caller
  // could be anything — an argument, a print, a return, a comparison —
  // that was never taught to check `.unboxed`, and hands the marker's slot
  // to code expecting a tagged Value if it ever escapes that way (found
  // live: `(a + b).len()` at top level raised a TypeError instead of
  // computing anything, because compile_method_call had no idea what an
  // unboxed receiver was — self escaping a SPLICE was the bug the earlier
  // commit on this branch fixed; this is the same failure one level up,
  // for a fold's OWN result escaping an ordinary expression). When
  // `allow_trailing_class` is false the fold compiles boxed from operand[0]
  // on, so nothing this function returns through the ordinary path is ever
  // unboxed — no reification needed, because the marker never escapes in
  // the first place. Only try_inline_run_headed_chain (compile_call's own
  // upfront lookahead, which has separately proven a trailing chain this
  // result feeds into) passes true.
  ExprResult compile_fold(const peg::Ast& ast, bool allow_trailing_class) {
    if (allow_trailing_class && fold_resolves_to_class(ast))
      return compile_spliced_fold(ast);
    auto acc = compile_expr(*ast.nodes[0]);
    // An unboxed operand[0] with no scan behind it means an unboxed value
    // (`self` inside a splice, or a marked local) leaked through the
    // ordinary dispatch — a context one of the two walks
    // (receiver_refs_stay_unboxed / value_ref_ok) was supposed to have
    // declined.
    assert(!acc.unboxed_class &&
           "an unboxed operand[0] reached a fold whose up-front scan "
           "never ran or declined -- a walk let an unboxed value into "
           "an unclassified context");
    for (size_t i = 1; i + 1 < ast.nodes.size(); i += 2) {
      auto op_tok = ast.nodes[i]->token;
      auto found = binary_op_for_token(op_tok);
      if (!found)
        reject(*ast.nodes[i], culebra::format("operator '{}'", op_tok));
      Op op = *found;
      auto rhs = compile_expr(*ast.nodes[i + 1]);
      assert(!rhs.unboxed_class &&
             "a fold operand other than [0] must arrive boxed");
      int32_t t = alloc_temp(ast);
      emit(op, t, acc.slot, rhs.slot);
      acc = {t, true};
    }
    return acc;
  }

  // A fold fold_resolves_to_class proved splices, step by step as
  // fold_steps reads it: the head as a run, then each step's dunder spliced
  // in place of the runtime dispatch, the run carried from one to the next.
  ExprResult compile_spliced_fold(const peg::Ast& ast) {
    auto f = fold_steps(ast);
    auto acc = compile_unboxed_value_expr(*f.head);
    for (const auto& s : f.steps) {
      assert(acc.unboxed_class && "a spliced step leaves a run");
      auto rhs = compile_spliced_operand(s.dunder, *acc.unboxed_class,
                                         *s.operand);
      auto r = try_inline_operator(ast, acc, s.dunder, {rhs});
      assert(r && "fold_resolves_to_class's scan promised this inlines");
      acc = *r;
    }
    return acc;
  }

  // UNARY_MINUS's own one-operand, no-operator-scan version of the same
  // gate compile_fold uses — see its comment for why `allow_trailing_class`
  // defaults to false everywhere except try_inline_run_headed_chain.
  ExprResult compile_unary_minus(const peg::Ast& ast,
                                 bool allow_trailing_class) {
    if (allow_trailing_class && unary_minus_resolves_to_class(ast)) {
      auto r = compile_unboxed_value_expr(*ast.nodes[1]);
      auto out = try_inline_operator(ast, r, "__neg__", {});
      assert(out && "unary_minus_resolves_to_class's scan promised this");
      return *out;
    }
    auto r = compile_expr(*ast.nodes[1]);
    assert(!r.unboxed_class &&
           "Op::Neg on an unboxed run's first slot -- the whole-scope walk "
           "let a marked local into an unclassified negation");
    int32_t t = alloc_temp(ast);
    emit(Op::Neg, t, r.slot);
    return {t, true};
  }

  // compile_call's upfront lookahead for a postfix chain whose head is an
  // expression that ends in a run — `(a + b).len()`, `(-v).x`,
  // `(v.rot(w)).x` — mirroring try_inline_value_chain's role for a
  // `C.new(...)` head. The head is asked and compiled through the same pair
  // a write's RHS is (unboxed_value_expr_class / compile_unboxed_value_expr),
  // which is what the walk (value_ref_ok's head_is_run, through
  // is_run_of_name) assumed: a fold/negation is only ever allowed to end its
  // own compile still holding the class (`allow_trailing_class=true`) when
  // this function has ALSO proven, before compiling anything, that whatever
  // postfix steps follow it can actually consume that. A bare name is
  // try_inline_name_chain's case.
  std::optional<ExprResult> try_inline_run_headed_chain(const peg::Ast& ast) {
    using namespace peg::udl;
    if (ast.nodes.empty()) return std::nullopt;
    const peg::Ast& head = *ast.nodes[0];
    if (head.tag == "IDENTIFIER"_) return std::nullopt;
    const peg::Ast* cls = unboxed_value_expr_class(head);
    if (!cls) return std::nullopt;
    // No trailing postfix at all is not this function's case to handle —
    // compile_expr's ordinary ADDITIVE/MULTIPLICATIVE/UNARY_MINUS dispatch
    // already declines to end unboxed on its own (allow_trailing_class is
    // hardcoded false there), so a bare fold with nothing after it is
    // correctly boxed by the caller falling through to compile_expr, not
    // by this function committing to an unboxed result NOTHING here would
    // then consume.
    if (ast.nodes.size() <= 1) return std::nullopt;
    auto vc = value_class_of(*cls);
    if (!vc) return std::nullopt;
    auto class_name = vc->name;
    const auto* layout = vc->layout;
    if (chain_end(ast, 1, *cls, class_name, layout) != ChainEnd::Scalar)
      return std::nullopt;
    ExprResult cur = compile_unboxed_value_expr(head);
    return splice_trailing_chain(cur, ast, 1, *cls, class_name, layout);
  }

  // The run a name already is, in its own slots: `self` in a body being
  // spliced in, or a binding that holds one (Binding::unboxed_class: a
  // local the whole-scope walk proved unboxed, a spliced parameter bound to
  // a run). nullopt for every other name.
  std::optional<ExprResult> name_run(const peg::Ast& name) {
    if (name.token == "self" && !member_frames_.empty()) {
      const auto& f = member_frames_.back();
      assert(lookahead_ == 0 && f.base >= 0 &&
             "a frame pushed only to ask about a body has no run to hand out");
      return ExprResult{f.base, /*owned=*/false, -1, f.layout, f.class_ast};
    }
    const Binding* b = lookup_at(name);
    if (!b || !b->unboxed_class) return std::nullopt;
    return ExprResult{b->slot, /*owned=*/false, -1, b->unboxed_layout,
                      b->unboxed_class};
  }

  // compile_call's upfront lookahead for a chain rooted at a name that is
  // already a run (name_run) — `v.x`, `v.len()`, and inside a member
  // `self.len()` — mirroring try_inline_value_chain's role for a
  // `C.new(...)` head: there is nothing to construct, only steps to splice
  // onto it. The two walks that let such a chain through
  // (receiver_refs_stay_unboxed for `self`, value_ref_ok for a local) asked
  // chain_end the same question from the same index.
  std::optional<ExprResult> try_inline_name_chain(const peg::Ast& ast) {
    using namespace peg::udl;
    // The same on a field run (`b.q.x`, `b.q.norm()`).
    if (auto fc = field_chain(ast)) {
      if (fc->end != ChainEnd::Scalar) return std::nullopt;
      return splice_name_chain(*fc, ast);
    }
    if (ast.nodes.size() < 2 || ast.nodes[0]->tag != "IDENTIFIER"_)
      return std::nullopt;
    auto head = name_run(*ast.nodes[0]);
    if (!head) return std::nullopt;
    const peg::Ast& cls = *head->unboxed_class;
    size_t dec_end = culebra::first_non_decorator_index(cls);
    auto class_name = culebra::parse_generic_head(cls.nodes[dec_end]->token).outer;
    if (chain_end(ast, 1, cls, class_name, head->unboxed) != ChainEnd::Scalar)
      return std::nullopt;
    return splice_trailing_chain(*head, ast, 1, cls, class_name,
                                 head->unboxed);
  }

  // Postfix chain: `f(x)`, `a[i]`, `a?[i]`, `x.p`, `x.m(...)`, `x?.m(...)`,
  // `x!!`, and their compositions (`n[i][j]`, `f()[k]`, `Math.abs(-3).nope`),
  // folded left to right over one rolling result — the same walk
  // compile_assign_index runs over a receiver prefix. A `?[` / `?.` chain
  // routes every exit through one merge temp (begin_safe_nav's diamond,
  // compile_if's nil-fresh result discipline): each guard's JumpIfNil
  // targets the merge point past the store, so a nil receiver skips the
  // rest of the chain — key expressions, arguments and `!!` checks
  // included — and leaves the merge temp nil.
  ExprResult compile_call(const peg::Ast& ast) {
    using namespace peg::udl;
    bool has_safe = false;
    for (size_t i = 1; i < ast.nodes.size(); ++i) {
      auto t = ast.nodes[i]->original_tag;
      if (t == "SAFE_INDEX"_ || t == "SAFE_DOT"_) has_safe = true;
    }
    int32_t out = has_safe ? alloc_temp(ast) : -1;
    std::vector<size_t> nil_jumps;
    // Direct `fn(...)` recursion in a receiver frame re-passes the frame's
    // own receiver, so the callee sees the same one — the JIT's
    // fn_direct_call, which reads the raw slot rather than minting the
    // wrapper compile_expr would.
    bool fn_direct = ast.nodes[0]->tag == "IDENTIFIER"_ &&
                     ast.nodes[0]->token == "fn" &&
                     chunk_.fn_bound_slot >= 0 && ast.nodes.size() > 1 &&
                     ast.nodes[1]->original_tag == "ARGUMENTS"_;
    if (auto r = compile_lazy_ns_register(ast)) return *r;
    if (auto r = compile_lowering_intrinsic(ast)) return *r;
    // A `@value` construction whose whole chain stays unboxed compiles as
    // slots instead of an object — head included, which is why the attempt
    // comes before the head is compiled at all. Any part failing to qualify
    // answers nullopt having emitted nothing, and the ordinary walk below
    // then compiles the boxed form it always did.
    if (auto r = try_inline_value_chain(ast, ChainEnd::Scalar)) return *r;
    // An expression ending in a run whose result feeds a postfix chain this
    // splice machinery can consume — `(a + b).len()`, `(-v).x`,
    // `(v.rot(w)).x` — same
    // reasoning as the construction case above, and it is the ONLY place
    // a fold/negation is allowed to end its own compile still unboxed; see
    // try_inline_run_headed_chain's own comment.
    if (auto r = try_inline_run_headed_chain(ast)) return *r;
    // A chain rooted at a name that is already a run (name_run): `v.x`,
    // `v.len()`, a member's own `self.len()`. Same reasoning again, this
    // time for a head that is neither a fresh construction nor a fold but
    // a run already sitting in its own slots.
    if (auto r = try_inline_name_chain(ast)) return *r;
    // A head the call can read out of its cell when it runs, rather than
    // copying into a register first (borrowed_call_head). `res.slot` is then
    // the CELL's slot, which only the Call the next loop turn emits knows how
    // to read — so this is the one shape where the head result is not a value.
    // A namespace function at the head (`Math.sqrt(x)`, ns_call_head) is one
    // op over its arguments, so the chain resumes past its ARGUMENTS.
    const NsFnSpec* nsfn = fn_direct ? nullptr : ns_call_head(ast);
    const Binding* borrowed =
        fn_direct || nsfn ? nullptr : borrowed_call_head(ast);
    auto res = nsfn      ? compile_ns_call(ast, *ast.nodes[2], *nsfn)
               : fn_direct ? ExprResult{chunk_.fn_slot, false}
               : borrowed  ? read_borrowed_head(*ast.nodes[0], *borrowed)
                           : compile_expr(*ast.nodes[0]);
    // The class the value in hand is promised to be, step by step: what the
    // head's own declaration says of a field (`s.pos`), then what that
    // class's declaration says of the next (`s.pos.x`) — the same promise
    // `let p = s.pos; p.x` takes through a binding. Any other step forgets.
    std::string_view promised;
    for (size_t i = nsfn ? 3 : 1; i < ast.nodes.size(); ++i) {
      const auto& post = *ast.nodes[i];
      bool keeps_promise = false;
      if (post.original_tag == "ARGUMENTS"_) {
        // Only the head's own call reaches a callee the compiler can name —
        // `f()()` calls whatever the first call returned. A direct `fn(...)`
        // re-enters the very chunk it runs in.
        StaticCallee tgt{};
        if (i == 1)
          tgt = fn_direct ? StaticCallee{chunk_idx_}
                          : head_callee(*ast.nodes[0], res);
        res = i == 1 && fn_direct
                  ? compile_self_call_step(ast, post, res, tgt)
                  : compile_call_step(ast, post, res, tgt,
                                      /*callee_in_cell=*/i == 1 && borrowed);
      } else if (post.original_tag == "INDEX"_)
        res = compile_index_read(ast, post, res);
      else if (post.original_tag == "SAFE_INDEX"_) {
        nil_jumps.push_back(emit(Op::JumpIfNil, res.slot));
        res = compile_index_read(ast, post, res);
      } else if (post.original_tag == "DOT"_ ||
                 post.original_tag == "SAFE_DOT"_) {
        if (post.original_tag == "SAFE_DOT"_)
          nil_jumps.push_back(emit(Op::JumpIfNil, res.slot));
        if (i + 1 < ast.nodes.size() &&
            ast.nodes[i + 1]->original_tag == "ARGUMENTS"_) {
          res = compile_method_call(ast, post, *ast.nodes[i + 1], res);
          ++i;  // consume ARGUMENTS
        } else {
          res = compile_property_read(
              ast, post, res,
              i == 1 ? declared_read_tag(*ast.nodes[0], post.token)
                     : field_read_tag(culebra::class_field_types_of(promised),
                                      post.token));
          promised = i == 1 ? field_class_name(*ast.nodes[0], post.token)
                            : field_class_in(
                                  culebra::class_field_classes_of(promised),
                                  post.token);
          keeps_promise = true;
        }
      } else if (post.original_tag == "NONNULL"_) {
        StampGuard pos(*this, post);
        emit(Op::NilChk, res.slot);
      } else
        reject(post, "call chain");
      if (!keeps_promise) promised = {};
    }
    if (!has_safe) return res;
    store_into(out, res, /*dst_is_fresh=*/true);
    for (size_t j : nil_jumps) patch_to_here(j);
    return {out, true};
  }

  // What a name promises about its fields: the enclosing class for `self`,
  // and a binding's own declared class for everything else.
  const culebra::ClassFieldTypes* name_fields(const peg::Ast& head) {
    using namespace peg::udl;
    if (head.tag != "IDENTIFIER"_) return nullptr;
    if (head.token == "self") return self_fields_;
    const Binding* b = lookup_at(head);
    return b ? b->decl_fields : nullptr;
  }

  // The tag a `<name>.<field>` read yields when `<name>`'s declared class
  // declares `<field>` with a scalar type — 0 when it does not, which is
  // every other read. The write check (docs/language.md §10) is what makes
  // this an answer rather than a guess.
  int32_t declared_read_tag(const peg::Ast& head, std::string_view field) {
    return field_read_tag(name_fields(head), field);
  }
  // The same for the enclosing class's own `self.<field>`.
  int32_t self_field_read_tag(std::string_view field) {
    return field_read_tag(self_fields_, field);
  }
  static int32_t field_read_tag(const culebra::ClassFieldTypes* fields,
                                std::string_view field) {
    if (!fields) return 0;
    auto it = fields->find(field);
    if (it == fields->end()) return 0;
    switch (static_cast<culebra::FieldType>(it->second)) {
      case culebra::FieldType::Float: return TAG_FLOAT;
      case culebra::FieldType::Long: return TAG_LONG;
      case culebra::FieldType::Bool: return TAG_BOOL;
      case culebra::FieldType::Any:
      case culebra::FieldType::Named:
      case culebra::FieldType::Count: break;
    }
    return 0;
  }

  // One `.name` postfix with no call after it: the property value read,
  // followed by the bare built-in method reject when the name could be one
  // (the JIT emits that cold check under the same compile-time filter).
  ExprResult compile_property_read(const peg::Ast& at, const peg::Ast& post,
                                   ExprResult recv, int32_t known_tag = 0) {
    return compile_property_read(at, post, post.token, recv, known_tag);
  }
  // The same read of `name`, which `name_at` stands for in the source.
  ExprResult compile_property_read(const peg::Ast& at, const peg::Ast& name_at,
                                   std::string_view name, ExprResult recv,
                                   int32_t known_tag = 0) {
    // An unboxed instance's field IS a slot of the run — no object to read
    // it out of, so no instruction at all. A name that is not one of the
    // declared fields cannot reach here: the chain only carries the marker
    // when every step was checked against the layout first.
    if (int32_t ix = inline_field_index(recv, name); ix >= 0)
      return {recv.slot + ix, /*owned=*/false};
    int32_t t;
    {
      StampGuard pos(*this, at);
      t = alloc_temp(at);
      emit(Op::PropVal, t, recv.slot, prop_site(name), known_tag);
    }
    if (known_tag == 0 && culebra::is_builtin_method_name(name)) {
      StampGuard pos(*this, name_at);  // the method name's own position
      emit(Op::BareMethChk, t, recv.slot, name_const(name));
    }
    return {t, true};
  }

  // The method names the slice cannot answer. Each is decided by NAME (and,
  // for a built-in, by argument count) at compile time — the receiver's type
  // is only known at run time, and for these the JIT resolves against
  // machinery with no runtime counterpart the executor could call:
  //   - a built-in method the table above does not carry at this arity is
  //     inline tag dispatch (compile_builtin_method); `Math.keys()` is the
  //     dict builtin on a namespace object, not the closed-member read the
  //     property path would do
  //   - `drop` / `__drop__` / `parameters` have their own dispatches (the
  //     release guard, the synthesized class walker)
  //   - a name that resolves as a free function is a UFCS candidate:
  //     `3.dbl()` is `dbl(3)`, decided by a runtime has-property gate — so it
  //     is rejected even when the table implements the built-in, whose own
  //     gate has no UFCS arm
  // The sets come from shared tables (builtin_method_names, kBuiltinFns), so
  // the boundary cannot drift from the backends'.
  //
  // The UFCS test only consults THIS chunk's scopes, and that is the whole
  // test: FnAnalysis already counts a candidate living in an enclosing frame
  // as a free variable of the reading function, so resolve_captures binds it
  // (or a nil cell, where nothing does) at the fn literal, and a candidate that
  // is a builtin never enters scopes_ at all — is_stdlib_global catches those.
  // `.name` / `.params` / `.return_type` on a Function receiver are answered
  // by culebra_runtime_fn_introspect_get, which reads the signature out of
  // the metadata the closure carries — the same one the keyword resolver and
  // the arity check read, holding the name, the return type and the
  // parameters.

  // The compile-time UFCS candidate for `name` at this site, if any:
  // a scope binding first (Function-ness is a
  // runtime fact; a non-Function declines the gate there), then a bare
  // stdlib global the resolver owns. A built-in that subsumes its global
  // (`to_string`) needs no UFCS arm: the built-in performs the same
  // conversion on every receiver the global would have taken. Only the
  // stdlib half of the test is exempt — a name the user declared shadows
  // the built-in on both backends, and that stays out of slice.
  // The static half of the UFCS gate, baked into the HasProp operand: the
  // tags whose own built-in table binds this name, plus a bit saying the name
  // is an iterator-protocol one (which an iterator-shaped Object resolves as
  // well), or one a sequence lacks (kHasPropPlainObjBit). Read from the very
  // tables method calls bind from
  // (bmeth_specs), so the lanes cannot disagree about which receiver owns a name.
  static int32_t has_prop_gate_operand(std::string_view name) {
    int32_t m = 0;
    for (auto& [t, tbl] : builtin_value_tables())
      if (tbl->count(name)) m |= bmeth_tag_bit(t);
    if (fn_introspection_name(name)) m |= bmeth_tag_bit(TAG_FUNC);
    // A dict builtin resolves on every Object, whatever its shape — except the
    // sized names, which a sequence does not take (obj_plain_only).
    if (dict_builtin_table()->count(name)) {
      if (bmeth_name_plain_only(name))
        m |= kHasPropPlainObjBit;
      else
        m |= bmeth_tag_bit(TAG_OBJECT);
    }
    if (culebra::canon_iterator_sigs().count(name)) m |= kHasPropIterBit;
    return m;
  }

  // The check the JIT emits in front of an unresolved built-in method call,
  // as one op over a baked table. Every verdict comes from the interp's own
  // parameter lists, so the three lanes cannot disagree; a receiver whose
  // table BINDS this shape is one the slice has no implementation for, and
  // that stays a rejection rather than a guess.
  void emit_builtin_arity_check(const peg::Ast& at, const peg::Ast& post,
                                const peg::Ast& args, ExprResult recv) {
    std::string method(post.token);
    if (!culebra::is_builtin_method_name(method)) return;
    auto scan = culebra::scan_arg_list(args);
    auto argc = static_cast<int64_t>(args.nodes.size());
    std::vector<Chunk::ArityArm> arms;
    auto take = [&](const auto& tbl, int8_t tag) {
      auto v = builtin_call_verdict(tbl, method, scan, argc);
      if (v.kind == BuiltinVerdict::Kind::Valid)
        reject(post, culebra::format("built-in method '{}'", method));
      if (v.kind != BuiltinVerdict::Kind::Error) return false;
      // Rich errors anchor at the call's callee (a parenthesized receiver
      // puts the CALL node on the `(`, which is not where the interp
      // reports), count-based ones at the ARGUMENTS node.
      auto [rl, rc] = culebra::call_callee_position(at);
      arms.push_back({tag, kconst_str(v.err_kind), kconst_str(v.msg),
                      kconst_str(method),
                      static_cast<uint32_t>(v.at_call_root ? rl : args.line),
                      static_cast<uint32_t>(v.at_call_root ? rc
                                                           : args.column)});
      return true;
    };
    for (auto& [t, tbl] : builtin_value_tables()) take(*tbl, t);
    // Any Object resolves the dict table; only an iterator-shaped one reaches
    // the iterator table — eval_property's order, so at most one applies. Both
    // stand behind the receiver's OWN members, which win over either table
    // (`range(0, 2)` carries its own `iter`, and takes no diagnostic from the
    // dict one) — the arm carries the name so the check can ask.
    if (!take(*dict_builtin_table(), Chunk::kArityObj))
      take(culebra::canon_iterator_sigs(), Chunk::kArityIter);
    if (arms.empty()) return;
    StampGuard pos(*this, args);
    emit(Op::BArity, recv.slot,
         static_cast<int32_t>(chunk_.arity_checks.size()));
    chunk_.arity_checks.push_back(std::move(arms));
  }

  // The keyword diagnostics a BUILT-IN owes, over the same per-receiver arms
  // the arity check uses. Two errors live here, in the interp's own order:
  // a keyword a built-in cannot bind (any name but a keyword-only
  // parameter's, and every `**` splat), and then the argument list's
  // structural errors. Both are raised before a single argument runs, and
  // only by a receiver that resolves the name in a built-in table — a member
  // of the receiver's own binds the call itself, which the arms' name test
  // leaves alone. Answers whether the call is doomed, so the caller can send
  // what is left (a member of that name, a miss) down the property read.
  bool emit_builtin_kwargs_error(const peg::Ast& post, const peg::Ast& args,
                                 ExprResult recv) {
    std::string method(post.token);
    if (!culebra::is_builtin_method_name(method)) return false;
    std::string kind, msg;
    auto line = static_cast<uint32_t>(args.line);
    auto col = static_cast<uint32_t>(args.column);
    if (!builtin_method_keywords_bindable(method, args)) {
      kind = "TypeError";
      msg = culebra::builtin_method_kwargs_error_message(method);
    } else if (auto e = culebra::check_arg_list(args)) {
      kind = e->kind;
      msg = e->message;
      line = static_cast<uint32_t>(e->line);
      col = static_cast<uint32_t>(e->col);
    } else {
      return false;
    }
    std::vector<Chunk::ArityArm> arms;
    auto add = [&](int8_t tag) {
      arms.push_back({tag, kconst_str(kind), kconst_str(msg),
                      kconst_str(method), line, col});
    };
    auto has_name = [&](const auto& tbl) {
      return builtin_method_sig(tbl, method) != nullptr;
    };
    for (auto& [t, tbl] : builtin_value_tables())
      if (has_name(*tbl)) add(t);
    // eval_property's order: any Object resolves the dict table, and only an
    // iterator-shaped one reaches the iterator table.
    if (has_name(*dict_builtin_table()))
      add(Chunk::kArityObj);
    else if (has_name(culebra::canon_iterator_sigs()))
      add(Chunk::kArityIter);
    if (arms.empty()) return false;
    StampGuard pos(*this, args);
    emit(Op::BArity, recv.slot,
         static_cast<int32_t>(chunk_.arity_checks.size()));
    chunk_.arity_checks.push_back(std::move(arms));
    return true;
  }

  // An explicit release, `x.__drop__()` or `x.drop()` with no arguments: the
  // at-most-once guard when the receiver is an instance with a release hook
  // (and, for `drop`, no `drop` of its own: a method, a property or a trait
  // default of that name is what the call means then), and the ordinary
  // dispatch otherwise. compile_class_parameters' shape: one check, the
  // synthesized arm, and the general tail for everything the check rules out,
  // so a free `drop` in scope never takes the call from a receiver the guard
  // answers for.
  //
  // The guard only reads the receiver, so the op borrows it — but this arm is
  // still the receiver's last reader, and the other arm consumes it, so an
  // owned one is released here rather than left to the statement sweep. The
  // call's value is nil whatever the hook's body returned.
  ExprResult compile_release_call(const peg::Ast& at, const peg::Ast& post,
                                  const peg::Ast& args, ExprResult recv) {
    StampGuard pos(*this, at);
    int32_t out = alloc_temp(at);
    int32_t gate = alloc_temp(at);
    emit(Op::DropChk, gate, recv.slot, post.token == culebra::kDropCall ? 1 : 0);
    size_t to_normal = emit(Op::JumpIfFalse, gate);
    emit(Op::Drop, out, recv.slot);
    if (recv.owned) emit(Op::Release, recv.slot);
    size_t done = emit(Op::Jump);
    patch_to_here(to_normal);
    store_into(out, compile_method_tail(at, post, args, recv),
               /*dst_is_fresh=*/true);
    patch_to_here(done);
    return {out, true};
  }

  // `x.parameters(...)`: the synthesized walker when the receiver is a class
  // instance resolving no `parameters` of its own, and the ordinary dispatch
  // otherwise. compile_class_parameters_call's shape, with its `useAuto`
  // check as one op and its other two arms folded into the general tail —
  // that tail's HasProp gate asks exactly what the JIT's propBB asks.
  ExprResult compile_class_parameters(const peg::Ast& at, const peg::Ast& post,
                                      const peg::Ast& args, ExprResult recv) {
    StampGuard pos(*this, at);
    int32_t out = alloc_temp(at);
    int32_t gate = alloc_temp(at);
    emit(Op::ClsParamsChk, gate, recv.slot);
    size_t to_normal = emit(Op::JumpIfFalse, gate);
    {
      // The arguments run on every arm; here they are only evaluated.
      TempScope ts(*this);
      for (const auto& a : args.nodes) compile_expr(*a);
    }
    emit(Op::ClsParamsWalk, out, recv.slot);
    // The walker only borrows, but this arm is the receiver's last reader —
    // and the other arms consume it. Release here rather than leaving it to
    // the statement sweep: a temporary receiver's automatic drop runs as soon
    // as the call is over, ahead of whatever the result feeds.
    if (recv.owned) emit(Op::Release, recv.slot);
    size_t done = emit(Op::Jump);
    patch_to_here(to_normal);
    store_into(out, compile_method_tail(at, post, args, recv),
               /*dst_is_fresh=*/true);
    patch_to_here(done);
    return {out, true};
  }

  // `x.m(args)` — compile_method_call's property tail. The property resolves
  // FIRST, before any argument compiles: that is the probed order on both
  // backends (a namespace's AttributeError fires without evaluating the
  // arguments; a plain dict's miss evaluates them and then fails the
  // TAG_FUNC check). Receiver and arguments then share one contiguous run
  // with the receiver at its head — CallM hands that head over as `self`,
  // the JitFn ABI's receiver, instead of minting a bound-method wrapper.
  ExprResult compile_method_call(const peg::Ast& at, const peg::Ast& post,
                                 const peg::Ast& args, ExprResult recv) {
    // The synthesized `parameters()`: a class instance that resolves no
    // `parameters` of its own answers with the walker over its fields, and
    // nothing else about the call matters — surplus positional arguments are
    // evaluated and ignored, as they are for any other 0-parameter method.
    // Everything the check rules out falls into the ordinary dispatch, whose
    // HasProp gate asks the very question the JIT's own `else` arm asks (an
    // own slot, a trait default, or a namespace).
    if (post.token == "parameters" && !has_kwargs(args))
      return compile_class_parameters(at, post, args, recv);
    if (args.nodes.empty() && (post.token == culebra::kDropCall ||
                               post.token == culebra::kDropHook))
      return compile_release_call(at, post, args, recv);
    return compile_method_tail(at, post, args, recv);
  }

  ExprResult compile_method_tail(const peg::Ast& at, const peg::Ast& post,
                                 const peg::Ast& args, ExprResult recv) {
    // By POSITIONAL count: a keyword binds by name, so it is not one of the
    // arguments a built-in's shape is written in.
    const BMethSpec* spec =
        bmeth_lookup(post.token, positional_args(args).size());
    // The call a receiver that DOES resolve this name gets: the built-in when
    // the table carries this shape, otherwise the diagnostic those receivers
    // owe (arity check first) and
    // then the ordinary property read.
    auto resolved_call = [&](ExprResult r) -> ExprResult {
      // A built-in method binds positionally; the one keyword it takes names
      // a keyword-only parameter, and the spec carries that slot. A keyword
      // it cannot bind dooms the call for every receiver that resolves the
      // name as a built-in, and what is left — a member of that name, a miss
      // — takes the ordinary property read either way.
      if (has_kwargs(args)) {
        if (emit_builtin_kwargs_error(post, args, r))
          return compile_property_call(at, post, args, r);
        if (spec && spec->kw)
          return compile_builtin_method(at, post, args, r, *spec);
        emit_builtin_arity_check(at, post, args, r);
        return compile_property_call(at, post, args, r);
      }
      if (spec) return compile_builtin_method(at, post, args, r, *spec);
      emit_builtin_arity_check(at, post, args, r);
      return compile_property_call(at, post, args, r);
    };
    // What a declined candidate leaves behind.
    auto declined_call = [&](ExprResult r) -> ExprResult {
      return compile_property_call(at, post, args, r);
    };
    // The candidate: a binding of the name, else the stdlib global.
    const Binding* cb = lookup_or_declared(post, std::string(post.token));
    // A built-in that subsumes its same-named global (`to_string`) does so
    // only for a call it can bind: with a keyword it cannot, the global is
    // the callee the interp reaches, and its own binder answers.
    bool global_cand =
        is_stdlib_global(post.token) &&
        !(spec && spec->subsumes_global && !has_kwargs(args));
    if (!cb && !global_cand) return resolved_call(recv);
    // A visible candidate: the runtime gate decides, interp's eval_call
    // order — resolution first, arguments inside whichever arm runs. Every
    // arm writes the merge temp once per disjoint path (compile_if's
    // discipline), and each consumes the receiver exactly once at runtime
    // (a Take fires only on the arm that executes).
    StampGuard pos(*this, at);
    int32_t out = alloc_temp(at);
    int32_t gate = alloc_temp(at);
    emit(Op::HasProp, gate, recv.slot, name_const(post.token),
         has_prop_gate_operand(post.token));
    size_t to_ufcs = emit(Op::JumpIfFalse, gate);
    // hit arm: the receiver resolves the name itself.
    store_into(out, resolved_call(recv), /*dst_is_fresh=*/true);
    size_t done_hit = emit(Op::Jump);
    patch_to_here(to_ufcs);
    // The candidate load. A lazy dispatcher cell's sentinel is no Function,
    // so UfcsTakes below declines it like interp's pre-decl env miss (no
    // UnboundErr); NsGet is the resolver's cached closure, always a Function.
    ExprResult candv = cb ? read_binding(post, *cb, /*unbound_guard=*/false)
                          : [&] {
                              int32_t t = alloc_temp(post);
                              emit(Op::NsGet, t, kconst_str(post.token));
                              return ExprResult{t, true};
                            }();
    if (cb && cb->lazy && is_stdlib_global(post.token)) {
      // A predeclared `fn` shadowing a stdlib global: until its decl
      // statement runs, interp's env walk still resolves the GLOBAL, so a
      // sentinel substitutes the resolver's closure instead of declining.
      // The sentinel is not RC'd, so NsGet's +1 overwrites it in place.
      size_t subst = emit(Op::JumpIfTag, candv.slot, 0, TAG_NO_SELF);
      size_t over = emit(Op::Jump);
      patch_to_here(subst);
      emit(Op::NsGet, candv.slot, kconst_str(post.token));
      patch_to_here(over);
    }
    // The candidate's half of the gate: a Function whose first parameter
    // accepts this receiver. Asked before any argument runs, like HasProp.
    int32_t takes = alloc_temp(at);
    emit(Op::UfcsTakes, takes, candv.slot, recv.slot);
    size_t to_call = emit(Op::JumpIfTrue, takes);
    // Anything else declines, and the gate already said this receiver does
    // not resolve the name — so what is left is the ordinary property read
    // and its own errors (a scalar's member TypeError before the arguments
    // run, an object-ish miss after). NOT resolved_call: a built-in with no
    // receiver gate at all (`to_string`) would answer here over a receiver
    // the gate just ruled out.
    store_into(out, declined_call(recv), /*dst_is_fresh=*/true);
    size_t done_miss = emit(Op::Jump);
    patch_to_here(to_call);
    // UFCS: `name(receiver, args...)`. The receiver rides as positional[0];
    // the call site is the ARGUMENTS node (interp's eval_ufcs_call, the
    // JIT's CallSiteAt(argsAst)).
    if (has_kwargs(args)) {
      // The resolver binds the names against the candidate's own parameters.
      // No call boundary is published here — the JIT leaves its kwargs arm
      // unwired too, so a position-less error keeps reporting at the call
      // site on every backend.
      StampGuard call_pos(*this, args);
      store_into(out,
                 compile_kwargs_call(at, args, candv.slot, /*recv=*/nullptr,
                                     &recv, &post),
                 /*dst_is_fresh=*/true);
    } else {
      int32_t argc = static_cast<int32_t>(args.nodes.size());
      int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
      alloc_temp(at);             // [0] = the receiver
      for (int32_t i = 0; i < argc; i++) alloc_temp(*args.nodes[i]);
      store_into(base, recv, /*dst_is_fresh=*/true);
      for (int32_t i = 0; i < argc; i++)
        store_into(base + 1 + i, compile_expr(*args.nodes[i]),
                   /*dst_is_fresh=*/true);
      int32_t t = alloc_temp(at);
      emit(Op::BoundPos);  // ambient stamp = the chain node `at`
      {
        StampGuard call_pos(*this, args);
        size_t ix = emit(Op::Call, t, candv.slot, base, argc + 1);
        // positional[0] is the receiver: it has no argument expression, and
        // the interp reports a parameter error on it at the method name.
        std::vector<const peg::Ast*> asts{&post};
        for (const auto& a : args.nodes) asts.push_back(a.get());
        record_call_argpos(ix, args, std::move(asts));
      }
      store_into(out, {t, true}, /*dst_is_fresh=*/true);
    }
    patch_to_here(done_hit);
    patch_to_here(done_miss);
    return {out, true};
  }

  // The no-candidate tail (and both non-UFCS arms of the gated form):
  // resolve the property, then the arguments, then the JitFn call.
  ExprResult compile_property_call(const peg::Ast& at, const peg::Ast& post,
                                   const peg::Ast& args, ExprResult recv) {
    StampGuard pos(*this, at);
    int32_t callee = alloc_temp(at);
    emit(Op::PropRaw, callee, recv.slot, prop_site(post.token));
    if (has_kwargs(args))
      return compile_kwargs_call(at, args, callee, &recv, nullptr, nullptr,
                                 post.token);
    int32_t argc = static_cast<int32_t>(args.nodes.size());
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    alloc_temp(at);             // [0] = the receiver
    for (int32_t i = 0; i < argc; i++) alloc_temp(*args.nodes[i]);
    store_into(base, recv, /*dst_is_fresh=*/true);
    // A promoted body local of a lowering's state object is storage, not a
    // method: calling one passes no receiver, which is a run-time fact about
    // the receiver's proto, asked at this same point.
    emit(Op::CallRecv, base, 0, name_const(post.token));
    for (int32_t i = 0; i < argc; i++)
      store_into(base + 1 + i, compile_expr(*args.nodes[i]),
                 /*dst_is_fresh=*/true);
    int32_t t = alloc_temp(at);
    size_t ix = emit(Op::CallM, t, callee, base, argc);
    record_call_target(ix, postfix_ctor_callee(at, post), argc);
    record_call_name(ix, post.token);
    std::vector<const peg::Ast*> asts;
    for (const auto& a : args.nodes) asts.push_back(a.get());
    record_call_argpos(ix, args, std::move(asts));
    return {t, true};
  }

  // `x.m(args)` where `m` is a built-in the table implements at this arity.
  // The run is one slot wider than a plain method call's: its head is
  // MethGate's gate slot, which decides between the built-in and a
  // user-defined method of the same name and reaches BMeth as the choice.
  // The emission order IS the evaluation order both backends show: resolve
  // the property and gate the receiver, then the arguments left to right,
  // each type-checked at its own position the moment it lands.
  ExprResult compile_builtin_method(const peg::Ast& at, const peg::Ast& post,
                                    const peg::Ast& args, ExprResult recv,
                                    const BMethSpec& spec) {
    StampGuard pos(*this, at);  // the chain head: the gate's and BMeth's anchor
    auto pos_args = positional_args(args);
    const peg::Ast* kw_val = spec.kw ? kwarg_value(args, spec.kw) : nullptr;
    int32_t argc = static_cast<int32_t>(pos_args.size());
    // A keyword-bearing call needs its own merge temp: the gate's answer
    // decides between the built-in and the resolver, and only one arm runs.
    int32_t out = kw_val ? alloc_temp(at) : -1;
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    alloc_temp(at);             // [0] = the gate (user method or sentinel)
    alloc_temp(at);             // [1] = the receiver
    for (int32_t i = 0; i < spec.nargs; i++)
      alloc_temp(i < argc ? *pos_args[i] : at);
    emit(Op::MethGate, base, recv.slot, prop_site(post.token),
         bmeth_spec_index(spec));
    size_t to_builtin = 0;
    size_t done_user = 0;
    if (kw_val) {
      // A member of the receiver's own binds the keyword the way any other
      // call does — through the resolver, against that member's parameters.
      // The gate slot IS that member, so the property is read only once (a
      // getter of the name must not run twice).
      to_builtin = emit(Op::JumpIfTag, base, 0, TAG_NO_SELF);
      store_into(out, compile_kwargs_call(at, args, base, &recv),
                 /*dst_is_fresh=*/true);
      done_user = emit(Op::Jump);
      patch_to_here(to_builtin);
    }
    store_into(base + 1, recv, /*dst_is_fresh=*/true);
    // A name two receivers spell at different arities owes an ArityError,
    // not a method miss — and the interp raises it before the arguments run.
    if (bmeth_has_rival_arity(spec)) {
      StampGuard args_pos(*this, args);
      emit(Op::ArityChk, base, 0, bmeth_spec_index(spec));
    }
    for (int32_t i = 0; i < argc; i++)
      store_into(base + 2 + i, compile_expr(*pos_args[i]),
                 /*dst_is_fresh=*/true);
    // The keyword's value is written last, which is also where the source
    // puts it: a keyword may not precede a positional argument.
    if (kw_val)
      store_into(base + 2 + argc, compile_expr(*kw_val),
                 /*dst_is_fresh=*/true);
    // Every argument runs before any is bound — the interp binder's order,
    // so the checks come as one run after the whole list, each still stamped
    // at its own argument.
    for (int32_t i = 0; i < argc; i++) {
      if (spec.params[i] == BParam::Any) continue;  // undeclared: no check
      StampGuard arg_pos(*this, *pos_args[i]);
      // The spec's own index is the whole operand: type, parameter name and
      // the receivers the check covers all come back out of the table.
      emit(Op::ChkParam, base + 2 + i, base, bmeth_spec_index(spec), i);
    }
    if (kw_val) {
      // Parameter order, not argument order: an undeclared callback ahead of
      // the keyword still owes its `Function` check first.
      if (spec.callback_param >= 0) {
        StampGuard cb_pos(*this, *pos_args[spec.callback_param]);
        emit(Op::CbType, base + 2 + spec.callback_param, base,
             kconst_str(spec.pnames[spec.callback_param]));
      }
      // A keyword-capable built-in reports its binder errors at the call
      // root, where the interp's own rich errors point — not at the value.
      emit(Op::ChkParam, base + 2 + argc, base, bmeth_spec_index(spec), argc);
    } else if (spec.kw) {
      // The keyword the call left out: its declared default is `false`, the
      // only one any built-in's keyword-only parameter carries.
      emit(Op::LoadConst, base + 2 + argc, kconst({TAG_BOOL, 0}));
    } else if (spec.nargs > argc) {
      // The omitted optional argument: the interp's declared default, so the
      // op's arity is fixed per built-in and needs no absent-argument arm.
      // The literal is materialised in the type the parameter it fills
      // declares — `truncate`'s ellipsis is a String, `split`'s limit a Long.
      emit(Op::LoadConst, base + 2 + argc,
           spec.params[argc] == BParam::Long
               ? kconst_long(std::strtoll(spec.def, nullptr, 10))
               : kconst_str(spec.def));
    }
    int32_t t = alloc_temp(at);
    assert(argc == spec.argc && "the row is the one for the written arity");
    size_t ix = emit(Op::BMeth, t, base, bmeth_spec_index(spec));
    record_call_name(ix, spec.name);
    // A user method shadowing the built-in name takes the gate slot and is
    // called from here, so this site publishes argument positions like any
    // other call — its typed parameters report at the argument expression.
    std::vector<const peg::Ast*> asts;
    for (const auto* a : pos_args) asts.push_back(a);
    record_call_argpos(ix, args, std::move(asts));
    if (!kw_val) return {t, true};
    store_into(out, {t, true}, /*dst_is_fresh=*/true);
    patch_to_here(done_user);
    return {out, true};
  }

  // KWARG / KWARG_SPLAT argument nodes, under whichever of tag/original_tag
  // the AST optimizer left them.
  static bool is_kwarg(const peg::Ast& a) {
    using namespace peg::udl;
    return a.tag == "KWARG"_ || a.original_tag == "KWARG"_;
  }
  static bool is_kwarg_splat(const peg::Ast& a) {
    using namespace peg::udl;
    return a.tag == "KWARG_SPLAT"_ || a.original_tag == "KWARG_SPLAT"_;
  }

  // The call's positional arguments: a keyword binds by name, so it takes no
  // slot in the run the built-in reads.
  static std::vector<const peg::Ast*> positional_args(const peg::Ast& args) {
    std::vector<const peg::Ast*> out;
    for (const auto& a : args.nodes)
      if (!is_kwarg(*a) && !is_kwarg_splat(*a)) out.push_back(a.get());
    return out;
  }

  // The expression this call gives the keyword `name`, or null. First wins,
  // like the binder — a repeat is a structural error raised before any of it.
  static const peg::Ast* kwarg_value(const peg::Ast& args,
                                     std::string_view name) {
    for (const auto& a : args.nodes)
      if (is_kwarg(*a) && a->nodes[0]->token == name) return a->nodes[1].get();
    return nullptr;
  }

  // Whether this argument list carries keyword content at all.
  static bool has_kwargs(const peg::Ast& args) {
    for (const auto& a : args.nodes)
      if (is_kwarg(*a) || is_kwarg_splat(*a)) return true;
    return false;
  }

  // `f(a, k: v, **o)` / `o.m(k: v)` — the runtime resolver binds the names
  // against the callee's parameter metadata, so the whole list rides one op.
  // The three kinds keep their own stretch of one contiguous run (that is
  // how the resolver is handed them), while the VALUES evaluate in source
  // order, which is the order both backends show.
  // `pos0` is a value that rides as positional[0] with no argument expression
  // of its own — the UFCS receiver, whose parameter errors report at the
  // method name (`pos0_at`), the way the positional UFCS call reports them.
  ExprResult compile_kwargs_call(const peg::Ast& at, const peg::Ast& args,
                                 int32_t callee_slot, ExprResult* recv,
                                 ExprResult* pos0 = nullptr,
                                 const peg::Ast* pos0_at = nullptr,
                                 std::string_view member = {}) {
    using namespace peg::udl;
    // Structural errors — a positional after a keyword, a repeated keyword —
    // are the interp's to raise where it scans the list: before any argument
    // runs, and catchable.
    if (auto e = culebra::check_arg_list(args)) {
      emit_raise(e->kind, e->message, e->line, e->col);
    }
    struct Slotted {
      const peg::Ast* value;
      int32_t slot;
    };
    std::vector<Slotted> in_order;
    std::vector<std::string_view> keys;
    int32_t n_pos = 0, n_kw = 0, n_splat = 0;
    for (const auto& a : args.nodes) {
      if (is_kwarg_splat(*a))
        n_splat++;
      else if (is_kwarg(*a))
        n_kw++;
      else
        n_pos++;
    }
    int32_t off = recv ? 1 : 0;
    int32_t lead = pos0 ? 1 : 0;  // the UFCS receiver, positional[0]
    n_pos += lead;
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    if (recv) alloc_temp(at);
    for (int32_t i = 0; i < n_pos + n_kw + n_splat; i++) alloc_temp(at);
    if (recv) store_into(base, *recv, /*dst_is_fresh=*/true);
    if (pos0) store_into(base + off, *pos0, /*dst_is_fresh=*/true);
    int32_t pi = lead, ki = 0, si = 0;
    for (const auto& a : args.nodes) {
      if (is_kwarg_splat(*a)) {
        in_order.push_back({a->nodes[0].get(),
                            base + off + n_pos + n_kw + si++});
      } else if (is_kwarg(*a)) {
        keys.push_back(a->nodes[0]->token);
        in_order.push_back({a->nodes[1].get(), base + off + n_pos + ki++});
      } else {
        in_order.push_back({a.get(), base + off + pi++});
      }
    }
    for (const auto& s : in_order)
      store_into(s.slot, compile_expr(*s.value), /*dst_is_fresh=*/true);
    int32_t t = alloc_temp(at);
    auto spec = static_cast<int32_t>(chunk_.kwcalls.size());
    Chunk::KwCall kc{recv != nullptr, n_pos, n_kw, n_splat, {}};
    for (auto k : keys)
      kc.kw_keys.push_back(
          reinterpret_cast<const char*>(chunk_.consts[kconst_str(k)].data));
    chunk_.kwcalls.push_back(std::move(kc));
    // The binder's own errors report at the CALLEE, which a parenthesized
    // one puts past the `(` the call node starts at — the anchor the arity
    // check already reads out of the same helper. A UFCS call is the
    // exception: interp's eval_ufcs_call sets its site at the ARGUMENTS
    // node, which is the stamp this already carries.
    if (!pos0) {
      auto [cl, cc] = culebra::call_callee_position(at);
      stamp_at(cl, cc);
    }
    size_t ix = emit(Op::CallKw, t, callee_slot, base, spec);
    if (!member.empty()) record_call_name(ix, member);
    // Only the positionals: they bind to the parameters of the same index,
    // which is what an argument-position table indexes by. A keyword value
    // reports at the call site on every backend, so leaving its parameter
    // without an entry is the agreement, not a gap.
    std::vector<const peg::Ast*> asts;
    if (pos0_at) asts.push_back(pos0_at);
    for (const auto& a : args.nodes)
      if (!is_kwarg(*a) && !is_kwarg_splat(*a)) asts.push_back(a.get());
    record_call_argpos(ix, args, std::move(asts));
    return {t, true};
  }

  // Throw `kind`/`message` at the given source position when control
  // reaches here — the shape an error the compiler can see but the language
  // raises at run time takes (the interp's own timing, and catchable).
  void emit_raise(std::string_view kind, const std::string& message,
                  size_t line, size_t col) {
    stamp_at(line, col);
    emit(Op::RaiseErr, 0, kconst_str(kind), kconst_str(message));
  }

  // One argument-list postfix: positional args in a contiguous run of
  // owned temps (the JitFn ABI's arg slab), one Call op. Evaluation order
  // is callee first, then args left to right — both backends' order.
  ExprResult compile_call_step(const peg::Ast& ast, const peg::Ast& args,
                               ExprResult callee, StaticCallee target = {},
                               bool callee_in_cell = false) {
    if (has_kwargs(args))
      return compile_kwargs_call(ast, args, callee.slot, nullptr);
    int32_t argc = static_cast<int32_t>(args.nodes.size());
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    for (int32_t i = 0; i < argc; i++) alloc_temp(*args.nodes[i]);
    for (int32_t i = 0; i < argc; i++)
      store_into(base + i, compile_expr(*args.nodes[i]),
                 /*dst_is_fresh=*/true);
    int32_t t = alloc_temp(ast);
    size_t ix = emit(Op::Call, t, callee.slot, base, argc);
    record_call_target(ix, target, argc, callee_in_cell);
    std::vector<const peg::Ast*> asts;
    for (const auto& a : args.nodes) asts.push_back(a.get());
    record_call_argpos(ix, args, std::move(asts));
    return {t, true};
  }

  // `_lazy_ns_register("Name", fn () { … })` — the intrinsic the stdlib
  // splice emits at top level, one per lazy source module. It is not a call
  // the language has: the name resolves to nothing, and the builder must be
  // recorded rather than invoked. arg0 is always a string literal, so the
  // name is a constant here as it is a rodata pointer in the JIT's arm.
  std::optional<ExprResult> compile_lazy_ns_register(const peg::Ast& ast) {
    using namespace peg::udl;
    if (ast.nodes[0]->tag != "IDENTIFIER"_ ||
        ast.nodes[0]->token != "_lazy_ns_register" || ast.nodes.size() < 2 ||
        ast.nodes[1]->original_tag != "ARGUMENTS"_)
      return std::nullopt;
    const auto& args = *ast.nodes[1];
    if (args.nodes.size() != 2) return std::nullopt;
    StampGuard pos(*this, ast);
    auto builder = compile_expr(*args.nodes[1]);
    emit(Op::LazyNsReg, 0, builder.slot,
         kconst_str(literal_text(*args.nodes[0])));
    int32_t t = alloc_temp(ast);
    emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
    return ExprResult{t, true};
  }

  // The text of a literal argument a lowering or a splice writes (`"x"`,
  // `true`): the token under its single-child wrappers.
  static std::string literal_text(const peg::Ast& arg) {
    const peg::Ast* n = &arg;
    while (n->nodes.size() == 1) n = n->nodes[0].get();
    return std::string(n->token);
  }

  // What the effect lowering writes for a variable it moved onto its state
  // instance (PromotedLocals, state_lowering.h) that may be read before a
  // declaration of it has run. The slot holds the unbound sentinel until one
  // has, as a lazy binding's cell does here, and a read asks it what
  // read_binding and read_shadowing ask:
  //   __unbound()           the sentinel
  //   __bound(p, "x")       p, or the NameError for `x` while p is the sentinel
  //   __bound_in(r, p, "x") r, once __bound(p, "x") has passed
  //   __var(…), __let(…)    the variable they name (LoweredTarget)
  // Only a lowering's fragment compiles them, and no program can declare
  // their names (culebra::kLoweringIntrinsics), so none holds the sentinel.
  std::optional<ExprResult> compile_lowering_intrinsic(const peg::Ast& ast) {
    using namespace peg::udl;
    const auto& head = *ast.nodes[0];
    auto op = head.token;
    if (head.tag != "IDENTIFIER"_ || !culebra::is_lowering_intrinsic(op) ||
        ast.nodes.size() != 2 || ast.nodes[1]->original_tag != "ARGUMENTS"_ ||
        !culebra::is_lowering_fragment(ast.path))
      return std::nullopt;
    const auto& args = ast.nodes[1]->nodes;
    auto name = [&](size_t i) { return kconst_str(literal_text(*args[i])); };
    check_use(head, nullptr);  // the intrinsic's name binds nothing
    if (op == "__lowered_frame")  // a statement (compile_lowered_frame_marker)
      reject(ast, "a lowered frame's marker read as a value");
    StampGuard pos(*this, ast);
    if (op == "__unbound" && args.empty()) {
      int32_t t = alloc_temp(ast);
      emit(Op::LoadConst, t, kconst({TAG_NO_SELF, 0}));
      return ExprResult{t, true};
    }
    if (op == "__bound" && args.size() == 2) {
      auto v = compile_expr(*args[0]);
      emit(Op::UnboundErr, v.slot, name(1));
      return v;
    }
    if (op == "__bound_in" && args.size() == 3) {
      auto holder = compile_expr(*args[0]);
      emit(Op::UnboundErr, compile_expr(*args[1]).slot, name(2));
      return holder;
    }
    if (auto v = lowered_target(head, *ast.nodes[1]);
        v && v->kind != LoweredTarget::Declare)
      return read_lowered(ast, *v);
    return std::nullopt;
  }

  // A variable the effect lowering names by what it is rather than by its
  // name (PromotedLocals::reference), which reads and writes as the binding
  // it would be in a plain fn:
  //   __var(p, "x", m, o)   a conditional one (Binding::conditional): its
  //                         slot p holds the sentinel until a declaration of
  //                         it has run, and the name means o until then;
  //                         once one has, the Bool in m is its `mut`
  //   __let(p, "x")         one that refuses a write
  //   __declare(p, m, mut)  the target of a `let` / `mut` of a conditional one
  // p is the variable's place (a field of the state instance, or its box's
  // `v`) and m a field of the instance; o is another of these, a place, or
  // the name itself, resolved here as a name is.
  struct LoweredTarget {
    enum Kind { Var, Let, Declare } kind;
    const peg::Ast* place;
    const peg::Ast* mut = nullptr;
    const peg::Ast* outer = nullptr;
    int32_t name = -1;      // kconst_str of "x", for the ImmutableError
    bool decl_mut = false;  // __declare's own `mut`
  };
  std::optional<LoweredTarget> lowered_target(const peg::Ast& head,
                                              const peg::Ast& args) {
    using namespace peg::udl;
    if (!culebra::names_lowered_variable(head) ||
        args.original_tag != "ARGUMENTS"_)
      return std::nullopt;
    check_use(head, nullptr);  // the intrinsic's name binds nothing
    const auto& a = args.nodes;
    if (head.token == "__var" && a.size() == 4)
      return LoweredTarget{LoweredTarget::Var, a[0].get(), a[2].get(),
                           a[3].get(), kconst_str(literal_text(*a[1]))};
    if (head.token == "__let" && a.size() == 2)
      return LoweredTarget{LoweredTarget::Let, a[0].get(), nullptr, nullptr,
                           kconst_str(literal_text(*a[1]))};
    if (head.token == "__declare" && a.size() == 3)
      return LoweredTarget{LoweredTarget::Declare, a[0].get(), a[1].get(),
                           nullptr, -1, literal_text(*a[2]) == "true"};
    return std::nullopt;
  }

  // A lowered variable's value, as read_binding gives a name's: until a
  // declaration of it has run, what the name means above it.
  ExprResult read_lowered(const peg::Ast& at, const LoweredTarget& v) {
    if (v.kind != LoweredTarget::Var) return compile_expr(*v.place);
    return read_until_declared(
        at,
        [&](int32_t out) {
          store_into(out, compile_expr(*v.place), /*dst_is_fresh=*/true);
        },
        [&](int32_t out) { store_into(out, compile_expr(*v.outer)); });
  }

  // A write of `val` to a lowered variable: emit_rebind's arms, over places.
  // `val` keeps its +1 through every arm, and the statement sweep frees it,
  // as compile_place_target's does.
  void store_lowered(const peg::Ast& at, const LoweredTarget& v, int32_t val) {
    if (v.kind == LoweredTarget::Let) {
      emit(Op::ImmutErr, v.name);
      return;
    }
    if (v.kind == LoweredTarget::Declare) {
      declare_lowered(at, v, val, v.decl_mut);
      return;
    }
    size_t to_unbound =
        emit(Op::JumpIfTag, compile_expr(*v.place).slot, 0, TAG_NO_SELF);
    size_t to_store = emit(Op::JumpIfTrue, compile_expr(*v.mut).slot);
    emit(Op::ImmutErr, v.name);
    patch_to_here(to_store);
    compile_place_target(*v.place, val);
    size_t to_join = emit(Op::Jump, 0);
    patch_to_here(to_unbound);
    store_outer(at, v, val);
    patch_to_here(to_join);
  }

  // The unbound arm: the write goes to what the name means until a
  // declaration has run, under that one's own rules (a stdlib global's is
  // that it refuses), and where it means nothing the write declares the
  // variable, immutably.
  void store_outer(const peg::Ast& at, const LoweredTarget& v, int32_t val) {
    using namespace peg::udl;
    const peg::Ast& o = *v.outer;
    if (o.nodes.size() == 2)
      if (auto ov = lowered_target(*o.nodes[0], *o.nodes[1]))
        return store_lowered(at, *ov, val);
    if (o.tag != "IDENTIFIER"_) return compile_place_target(o, val);
    const Binding* b = lookup_name(std::string(o.token));
    check_use(o, b);
    if (b) {
      emit_rebind(at, *b, {val, /*owned=*/false});
    } else if (is_stdlib_global(o.token)) {
      emit(Op::ImmutErr, kconst_str(o.token));
    } else {
      declare_lowered(at, v, val, /*is_mut=*/false);
    }
  }

  // Fill a conditional variable's slot and record its declaration's `mut`.
  void declare_lowered(const peg::Ast& at, const LoweredTarget& v, int32_t val,
                       bool is_mut) {
    compile_place_target(*v.place, val);
    int32_t m = alloc_temp(at);
    emit(Op::LoadConst, m, kconst({TAG_BOOL, is_mut}));
    compile_place_target(*v.mut, m);
  }

  // `__var(…) = v`, `__var(…) op= v`, `__declare(…) = v`: a lowered target,
  // in compile_assignment's and compile_compound_assign's order.
  ExprResult compile_lowered_assign(const peg::Ast& ast,
                                    const culebra::AssignmentView& av,
                                    const LoweredTarget& v) {
    const auto& tgt = *ast.nodes[av.lvaloff];
    if (av.compound) {
      StampGuard pos(*this, ast);
      return compile_compound_steps(
          ast, av, [&] { return read_lowered(tgt, v); },
          [&](ExprResult r) { store_lowered(tgt, v, r.slot); });
    }
    auto rhs = compile_assign_rhs(ast, av);
    StampGuard pos(*this, ast);
    store_lowered(tgt, v, rhs.slot);
    return rhs;
  }

  // A direct `fn(...)` in a receiver frame: the frame's own closure called
  // with the frame's own receiver. CallM's run already has that shape — the
  // receiver at its head — so this is compile_property_call's tail with the
  // callee taken from the `fn` slot instead of a property read.
  ExprResult compile_self_call_step(const peg::Ast& at, const peg::Ast& args,
                                    ExprResult callee,
                                    StaticCallee target = {}) {
    ExprResult recv{chunk_.self_slot, false};
    if (has_kwargs(args))
      return compile_kwargs_call(at, args, callee.slot, &recv);
    int32_t argc = static_cast<int32_t>(args.nodes.size());
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    alloc_temp(at);             // [0] = the receiver
    for (int32_t i = 0; i < argc; i++) alloc_temp(*args.nodes[i]);
    store_into(base, recv, /*dst_is_fresh=*/true);
    for (int32_t i = 0; i < argc; i++)
      store_into(base + 1 + i, compile_expr(*args.nodes[i]),
                 /*dst_is_fresh=*/true);
    int32_t t = alloc_temp(at);
    size_t ix = emit(Op::CallM, t, callee.slot, base, argc);
    record_call_target(ix, target, argc);
    std::vector<const peg::Ast*> asts;
    for (const auto& a : args.nodes) asts.push_back(a.get());
    record_call_argpos(ix, args, std::move(asts));
    return {t, true};
  }

  // One `[k]` postfix applied to `recv`, as an rvalue read (the write-context
  // IndexWr/IndexCo reads, emitted inline by compile_assign_index, stay
  // point-only like the JIT's compound dispatch: a range key falls into their
  // Long-key check). A range key — literal (`xs[1..3]`) or stored — rides the
  // same Index op: its runtime is-range dispatch slices before the receiver
  // arms (culebra_runtime_index_get's order). The op is stamped at the enclosing node
  // `at`, where both backends anchor every index error.
  ExprResult compile_index_read(const peg::Ast& at, const peg::Ast& post,
                                ExprResult recv) {
    auto key = compile_expr(post);
    StampGuard pos(*this, at);
    int32_t t = alloc_temp(at);
    emit(Op::Index, t, recv.slot, key.slot);
    return {t, true};
  }

  // `a..b` / `a..=b` (optionally `by step`) and the bare `..`: a Range
  // object over a contiguous start/end/step slot run. Each present
  // endpoint is ChkNum'd (the step ChkLong'd) right after it compiles —
  // `'a'..t()` throws before t() runs, the JIT's check-after-each-compile
  // order — with every check and the RangeNew stamped at the range node,
  // both backends' anchor for endpoint type errors.
  ExprResult compile_range(const peg::Ast& ast) {
    using namespace peg::udl;
    culebra::RangeLayout lay{};
    if (ast.tag != "RANGE_OPERATOR"_) lay = culebra::decode_range_layout(ast);
    int32_t base = next_slot_;  // alloc_raw is sequential: a contiguous run
    for (int i = 0; i < 3; i++) alloc_temp(ast);
    if (lay.start) {
      store_into(base + 0, compile_expr(*lay.start), /*dst_is_fresh=*/true);
      emit(Op::ChkNum, base + 0);
    }
    if (lay.end) {
      store_into(base + 1, compile_expr(*lay.end), /*dst_is_fresh=*/true);
      emit(Op::ChkNum, base + 1);
    }
    if (lay.step) {
      store_into(base + 2, compile_expr(*lay.step), /*dst_is_fresh=*/true);
      emit(Op::ChkLong, base + 2);
    } else {
      emit(Op::LoadConst, base + 2, kconst_long(1));
    }
    int32_t t = alloc_temp(ast);
    emit(Op::RangeNew, t, base,
         (lay.start ? 1 : 0) | (lay.end ? 2 : 0) | (lay.inclusive ? 4 : 0));
    return {t, true};
  }

  // `if` / ternary in any position: a result temp starts nil, the taken
  // arm's block writes it exactly once, every arm jumps to the common end.
  // No else-arm leaves it nil (interp parity).
  ExprResult compile_if(const peg::Ast& ast, bool read = true) {
    auto iv = culebra::view_if(ast);
    // The result outlives the init scope — it is the whole construct's value
    // — so its slot is taken before that scope opens.
    int32_t res = alloc_temp(ast);
    InitScope init(*this, ast, iv.init);
    // A later test may not run, so what it declares takes the conditional
    // pre-declaration: the statement head's, except under an init clause,
    // whose scope is theirs.
    if (iv.init) {
      DeclList tests;
      collect_test_decls(ast, tests, /*conditional=*/false);
      predeclare_conditional_cells(ast, tests);
    }
    // Each arm is a scope of its own, as a block is: what it declares and
    // the defers it registers end with it.
    auto compile_arm = [&](const peg::Ast& body) {
      compile_block_into(body, res, /*defer_key=*/nullptr, read);
    };
    std::vector<size_t> end_jumps;
    size_t i = iv.arm_off;
    for (; i + 1 < ast.nodes.size(); i += 2) {
      auto cond = compile_expr(*ast.nodes[i]);
      size_t skip = emit_test(Op::JumpIfFalse, cond.slot, *ast.nodes[i]);
      compile_arm(*ast.nodes[i + 1]);
      end_jumps.push_back(emit(Op::Jump));
      patch_to_here(skip);
    }
    if (i < ast.nodes.size()) {  // trailing else block
      compile_arm(*ast.nodes[i]);
    }
    for (size_t j : end_jumps) patch_to_here(j);
    return {res, true};
  }

  // `cond { test => body, ..., _ => default }` — the subjectless conditional,
  // compile_if's shape with a test per arm. A `_` WILDCARD test is the
  // unconditional default, so the arms after it are dead and never compiled;
  // with none reached the result stays nil. Each arm body is a scope of its
  // own, as an `if` arm is.
  ExprResult compile_cond(const peg::Ast& ast, bool read = true) {
    using namespace peg::udl;
    int32_t res = alloc_temp(ast);
    std::vector<size_t> end_jumps;
    for (const auto& arm : ast.nodes) {  // each COND_ARM: [test, body]
      const auto& test = *arm->nodes[0];
      if (test.tag == "WILDCARD"_) {
        compile_block_into(*arm->nodes[1], res, /*defer_key=*/nullptr, read);
        break;
      }
      auto c = compile_expr(test);
      size_t skip = emit_test(Op::JumpIfFalse, c.slot, test);
      compile_block_into(*arm->nodes[1], res, /*defer_key=*/nullptr, read);
      end_jumps.push_back(emit(Op::Jump));
      patch_to_here(skip);
    }
    for (size_t j : end_jumps) patch_to_here(j);
    return {res, true};
  }

  // `&&` / `||` / `??`: the taken operand's value (not a coercion) is the
  // result, JIT/interp-style. Each operand lands in the result slot, then
  // the short-circuit test reads it back — to_bool enforces strict Bool
  // truthiness for `&&` / `||`; `??` only tests the nil tag.
  ExprResult compile_short_circuit(const peg::Ast& ast, Op jump_op) {
    int32_t res = alloc_temp(ast);
    std::vector<size_t> end_jumps;
    for (size_t i = 0; i < ast.nodes.size(); i++) {
      store_into(res, compile_expr(*ast.nodes[i]), /*dst_is_fresh=*/i == 0);
      if (i + 1 < ast.nodes.size())
        end_jumps.push_back(emit_test(jump_op, res, *ast.nodes[i]));
    }
    for (size_t j : end_jumps) patch_to_here(j);
    return {res, true};
  }

  // A single comparison, or the chain `a < b < c` = `(a<b) && (b<c)` with
  // each middle operand evaluated once (Python semantics, mirroring
  // compile_condition). The chain's Bool lands in `res`; a failing link
  // leaves its false there and short-circuits.
  ExprResult compile_condition(const peg::Ast& ast) {
    auto cmp_op = [&](const peg::Ast& op_node) -> Op {
      auto t = op_node.token;
      if (t == "==") return Op::Eq;
      if (t == "!=") return Op::Ne;
      if (t == "<") return Op::Lt;
      if (t == "<=") return Op::Le;
      if (t == ">") return Op::Gt;
      if (t == ">=") return Op::Ge;
      reject(op_node, culebra::format("operator '{}'", t));
    };
    auto lhs = compile_expr(*ast.nodes[0]);
    if (ast.nodes.size() == 3) {
      auto rhs = compile_expr(*ast.nodes[2]);
      int32_t t = alloc_temp(ast);
      emit(cmp_op(*ast.nodes[1]), t, lhs.slot, rhs.slot);
      return {t, true};
    }
    int32_t res = alloc_temp(ast);
    std::vector<size_t> false_jumps;
    for (size_t i = 1; i + 1 < ast.nodes.size(); i += 2) {
      auto rhs = compile_expr(*ast.nodes[i + 1]);
      int32_t t = alloc_temp(ast);
      emit(cmp_op(*ast.nodes[i]), t, lhs.slot, rhs.slot);
      store_into(res, {t, true}, /*dst_is_fresh=*/i == 1);
      if (i + 3 < ast.nodes.size())
        false_jumps.push_back(emit(Op::JumpIfFalse, res));
      lhs = rhs;
    }
    for (size_t j : false_jumps) patch_to_here(j);
    return {res, true};
  }

  // A clause that binds the payload whole — `catch e`, `catch _` — is handed
  // the caught slot's `+1` outright. Every other clause tests first, so it
  // borrows the payload until it has accepted it.
  static bool clause_takes_payload(const culebra::ArmView& av) {
    using namespace peg::udl;
    return !av.guard && (av.pattern->tag == "IDENTIFIER"_ ||
                         av.pattern->tag == "WILDCARD"_);
  }

  // `try BODY catch PATTERN (if GUARD)? HANDLER …` as an expression. The
  // body's scope is an ordinary Cleanup entry that also carries a handler:
  // the unwind walk has already run the nested scopes' steps and this
  // scope's own (its defers, then its slots) by the time the handler has the
  // caught value. The clauses are then a `match` over it — the same arm
  // head, bindings mutable (the interp's catch-binding default), each body
  // into the same result slot — whose no-match exit re-raises the value
  // where it was raised instead of yielding nil. Normal-path exits
  // (fall-through, break/continue/return crossing the region) release
  // through the regular scope machinery.
  ExprResult compile_try(const peg::Ast& ast, bool read = true) {
    using namespace peg::udl;
    auto tv = culebra::view_try(ast);
    int32_t res = alloc_temp(ast);
    int32_t caught = alloc_temp(ast);
    // A clause that takes everything leaves nothing to pass on; otherwise
    // the position is kept for the Rethrow (CaughtPos, at the handler).
    bool takes_all = std::ranges::any_of(tv.clauses, [](const auto& clause) {
      return culebra::arm_takes_everything(culebra::view_arm(*clause));
    });
    int32_t raised_at = takes_all ? -1 : alloc_temp(ast);
    // Region defer mark: taken before the region opens whenever any defer
    // can be pending inside it — the body's own scope-level defers share it
    // (the stack height is identical at region entry and body-scope entry),
    // and defers of nested scopes sit above it, so the handler's single run
    // covers a throw from any depth. The slot lives below `wm`, out of the
    // release ladder's range.
    int32_t rmark = -1;
    if (analysis_.try_region_has_defer.contains(&ast)) {
      rmark = alloc_slot(ast, "(try.mark)");
      emit(Op::DeferMark, rmark);
    }
    bool body_scope_defer = analysis_.scope_has_defer.contains(tv.body);
    // The body inline (compile_block_into minus its own DeferScope): the
    // catching part of the body's scope must END before its fall-through
    // defer run, because a defer throwing at the try body's NORMAL exit
    // escapes this catch (the try's own defers run outside its
    // try/catch pair), while one throwing at a NESTED scope's exit — still
    // inside the region — is caught here, as the source nesting has
    // it. The tail keeps a cleanup entry of its own so the body's bindings
    // still release as that escaping throw passes them.
    pending_scope_mark_ = rmark;
    push_scope(ast);
    predeclare_forward_refs(*tv.body);
    compile_body_into(*tv.body, res, read);
    auto end = static_cast<uint32_t>(chunk_.code.size());
    if (body_scope_defer) emit(Op::DeferRunTo, rmark);
    auto region = pop_scope();
    size_t end_jump = emit(Op::Jump);
    auto handler = static_cast<uint32_t>(chunk_.code.size());
    for (size_t ix : region) {
      auto& cu = chunk_.cleanups[ix];
      if (cu.start >= end) continue;  // wholly in the fall-through tail
      auto tail_end = cu.end;
      cu.end = std::min(cu.end, end);
      cu.handler = handler;
      cu.caught_slot = caught;
      // The tail releases the same bindings but catches nothing.
      if (tail_end > end)
        chunk_.cleanups.push_back({end, tail_end, /*parent=*/-1,
                                   cu.defer_mark_slot, cu.slot_lo, cu.slot_hi,
                                   cu.cells_before});
    }
    if (raised_at >= 0) emit(Op::CaughtPos, raised_at);
    std::vector<size_t> end_jumps{end_jump};
    for (size_t i = 0; i < tv.clauses.size(); i++) {
      auto av = culebra::view_arm(*tv.clauses[i]);
      bool whole = clause_takes_payload(av);
      push_scope(ast);
      std::vector<size_t> fail;  // patched to the next clause's start
      if (!whole) {
        compile_arm_head(*av.pattern, av.guard, caught, fail);
        // The bindings hold what they read; the payload's own `+1` ends
        // where a plain `catch e` would have taken it over.
        emit(Op::Release, caught);
      } else if (av.pattern->tag == "WILDCARD"_) {
        emit(Op::Release, caught);  // `catch _`: drop the payload's +1
      } else {
        const auto& id = *av.pattern;
        auto name = std::string(id.token);
        bool cell = info_->captured_locals.contains(name);
        int32_t e = cell ? alloc_cell_slot(id, name) : alloc_slot(id, name);
        emit(cell ? Op::CellNew : Op::Take, e, caught);
        push_binding(id, {name, e, /*is_mut=*/true, cell});
      }
      // The clause body is its own defer scope (scan_eh_defer keys the
      // node); handler code sits outside the region, so its defers behave
      // like any scope's — a throwing one propagates outward, past this try.
      compile_block_into(*av.body, res, /*defer_key=*/av.body, read);
      int32_t clause_top = next_slot_;
      pop_scope();
      // compile_match's rule for arms of one statement: a clause that walked
      // a pattern keeps its slot indices from the next one.
      if (!whole) next_slot_ = clause_top;
      if (i + 1 < tv.clauses.size() || raised_at >= 0)
        end_jumps.push_back(emit(Op::Jump));
      for (size_t ix : fail) patch_to_here(ix);
    }
    // No clause took it: the exception goes on as it was raised.
    if (raised_at >= 0) emit(Op::Rethrow, caught, raised_at);
    for (size_t ix : end_jumps) patch_to_here(ix);
    return {res, true};
  }

  // One arm's head — a `match` arm's or a `catch` clause's: test → bind →
  // guard, the two-phase walk compile_destructure_assign shares. No pattern
  // binds before all of its tests pass, so a failed test jumps (via `fail`)
  // to the next arm with nothing live, and only a guard failure has bindings
  // to release.
  void compile_arm_head(const peg::Ast& pat, const peg::Ast* guard,
                        int32_t subj, std::vector<size_t>& fail) {
    compile_pattern_test(pat, subj, fail);
    // Bind once every test passed. Arm bindings are mutable (interp's
    // try_pattern default) and declare like a `let`, so a captured one
    // lives in a cell. The subject is borrowed — it belongs to a statement
    // temp, and a leaf retains its own reference. An ObjGet in this walk
    // cannot miss (the tests proved every key present), so its edge joins
    // the mismatch edge unused.
    compile_pattern_bind(pat, subj, /*subj_owned=*/false, fail,
                         /*is_mut=*/true, /*declares=*/true);
    if (!guard) return;
    predeclare_conditional_decls(*guard);
    auto g = compile_expr(*guard);
    // Branch on the guard being TAKEN, so the failing path is the fall
    // through and its release ladder is emitted here — with the arm's
    // scope still open, which is what lets the whole pattern's bindings
    // (not just one) be released by the ordinary scope ladder.
    size_t take = emit_test(Op::JumpIfTrue, g.slot, *guard);
    release_down_to(scopes_.back().slot_watermark);
    fail.push_back(emit(Op::Jump));
    patch_to_here(take);
  }

  // `match` as an expression. The subject is owned by a statement temp across
  // the arms (the JIT holds it in a dedicated subject scope; here the
  // statement sweep / the break-return temp releases are the single
  // releaser). Every arm runs its head (compile_arm_head), then its body. The
  // body block writes the shared result slot exactly once (compile_if's
  // shape); no arm matched → nil.
  ExprResult compile_match(const peg::Ast& ast, bool read = true) {
    using namespace peg::udl;
    auto mv = culebra::view_match(ast);
    int32_t res = alloc_temp(ast);  // the construct's value: outside the scope
    InitScope init(*this, ast, mv.init);
    predeclare_conditional_decls(*mv.subject);
    int32_t subj = alloc_temp(ast);
    store_into(subj, compile_expr(*mv.subject), /*dst_is_fresh=*/true);
    std::vector<size_t> end_jumps;
    for (const auto& arm : mv.arms->nodes) {
      auto av = culebra::view_arm(*arm);
      push_scope(ast);
      std::vector<size_t> fail_jumps;  // patched to the next arm's start
      compile_arm_head(*av.pattern, av.guard, subj, fail_jumps);
      // The arm body is its own defer scope (scan_eh_defer's MATCH case
      // keys the body node): defers fire when the arm's braces close, the
      // arm value already owned in `res`.
      compile_block_into(*av.body, res, /*defer_key=*/av.body, read);
      int32_t arm_top = next_slot_;
      pop_scope();  // the taken path's binding release
      // Arms are alternative paths but ONE statement, so they must not share
      // slot indices: the scope rollback could re-declare a plain slot as a
      // captured binding's cell — the kind a release ladder picks statically
      // per slot. (pop_scope itself never hands out a temp the arm left.)
      // Keeping the water mark costs slots in proportion to the whole match,
      // which kMaxSlots bounds.
      next_slot_ = arm_top;
      end_jumps.push_back(emit(Op::Jump));
      for (size_t ix : fail_jumps) patch_to_here(ix);
    }
    for (size_t ix : end_jumps) patch_to_here(ix);
    return {res, true};
  }

  // `let [a, b] = e` / `let {x} = e` / `[a, b] = e`. The pattern is matched
  // before a single target is written — the two-phase walk the interp and
  // the JIT share, which is what makes a mismatch leave the targets alone
  // and every fail edge release-free (nothing but statement temps is live).
  // Evaluates to the right-hand value, like the other assignment forms.
  ExprResult compile_destructure_assign(const peg::Ast& ast) {
    auto dv = culebra::view_destructure(ast);
    bool declares = dv.declares;
    bool is_mut = dv.is_mut;
    const auto& pat = *dv.pattern;
    // Both of this statement's throws — the mismatch and a leaf's
    // ImmutableError — report the destructure node, so the walks run under
    // its stamp (the RHS's own guards restore it).
    StampGuard pos(*this, ast);
    // The value lands in a temp before the pattern names exist, so
    // `let [x] = x` reads the outer `x` (compile_assignment's rule).
    int32_t rv = alloc_temp(ast);
    store_into(rv, compile_expr(*dv.rhs), /*dst_is_fresh=*/true);
    std::vector<size_t> fail;
    compile_pattern_test(pat, rv, fail);
    // The subject is the statement's value too, so the walk borrows it; the
    // element temps it reads are handed over instead.
    compile_pattern_bind(pat, rv, /*subj_owned=*/false, fail, is_mut, declares);
    size_t done = emit(Op::Jump);
    for (size_t ix : fail) patch_to_here(ix);
    emit(Op::DestrErr);
    patch_to_here(done);
    return {rv, false};
  }

  // Writes the pattern's bindings, the tests already passed. Element reads
  // repeat (an Array read is pure, and nothing between the walks can change
  // the subject); the `fail` edges an ObjGet needs are the mismatch's, dead
  // on this walk. A leaf consumes its subject register's `+1` when the
  // caller offers it (`subj_owned`, true for the element temps read here);
  // a container ignores the offer, since its children read the temp more
  // than once and the statement sweep is the single releaser.
  void compile_pattern_bind(const peg::Ast& pat, int32_t subj, bool subj_owned,
                            std::vector<size_t>& fail, bool is_mut,
                            bool declares) {
    using namespace peg::udl;
    switch (pat.tag) {
      case "IDENTIFIER"_:
        bind_pattern_name(pat, pat, subj, subj_owned, is_mut, declares);
        return;
      case "TYPED_IDENT"_:
        bind_pattern_name(pat, *pat.nodes[0], subj, subj_owned, is_mut,
                          declares);
        return;
      case "ARRAY_PATTERN"_:
      case "FOR_BINDING"_:
      case "TUPLE_PATTERN"_: {
        bool too_many = false;
        int rest = rest_index(pat, pat.tag == "ARRAY_PATTERN"_, too_many);
        const auto& elems = pat.nodes;
        for (size_t i = 0; i < elems.size(); i++) {
          if (!culebra::find_pattern_binding(*elems[i])) continue;
          int32_t t = alloc_temp(pat);
          if (static_cast<int>(i) == rest) {
            emit(Op::SeqRest, t, subj, static_cast<int32_t>(i),
                 static_cast<int32_t>(elems.size() - 1));
            bind_pattern_name(*elems[i], *elems[i]->nodes[0], t,
                              /*src_owned=*/true, is_mut, declares);
            continue;
          }
          int32_t at = rest >= 0 && static_cast<int>(i) > rest
                           ? static_cast<int32_t>(i) -
                                 static_cast<int32_t>(elems.size())
                           : static_cast<int32_t>(i);
          emit(Op::SeqGet, t, subj, at);
          compile_pattern_bind(*elems[i], t, /*subj_owned=*/true, fail, is_mut,
                               declares);
        }
        return;
      }
      case "CTOR_PATTERN"_: {
        // The test walk already proved the variant and every payload field,
        // so this walk only reads what a sub-pattern binds.
        for (size_t i = 1; i < pat.nodes.size(); i++) {
          if (!culebra::find_pattern_binding(*pat.nodes[i])) continue;
          int32_t t = alloc_temp(*pat.nodes[i]);
          fail.push_back(
              emit(Op::ObjGet, t, 0, subj,
                   name_const(culebra::positional_field_name(i - 1))));
          compile_pattern_bind(*pat.nodes[i], t, /*subj_owned=*/true, fail,
                               is_mut, declares);
        }
        return;
      }
      case "OBJECT_PATTERN"_: {
        for (const auto& entry : pat.nodes) {
          if (entry->tag == "REST_PATTERN"_) {
            if (!culebra::find_pattern_binding(*entry)) continue;
            int32_t t = alloc_temp(*entry);
            emit(Op::ObjRest, t, 0, subj,
                 kconst_str(object_pattern_keys(pat)));
            bind_pattern_name(*entry, *entry->nodes[0], t, /*src_owned=*/true,
                              is_mut, declares);
            continue;
          }
          bool full = entry->tag == "OBJECT_PAT_ENTRY"_;
          const peg::Ast* sub = full ? entry->nodes[1].get() : nullptr;
          if (sub ? !culebra::find_pattern_binding(*sub)
                  : culebra::is_sink_name(entry->token))
            continue;
          auto key = object_entry_key(*entry);
          int32_t t = alloc_temp(*entry);
          fail.push_back(emit(Op::ObjGet, t, 0, subj, name_const(key)));
          if (sub)
            compile_pattern_bind(*sub, t, /*subj_owned=*/true, fail, is_mut,
                                 declares);
          else
            bind_pattern_name(*entry, *entry, t, /*src_owned=*/true, is_mut,
                              declares);
        }
        return;
      }
      default:
        return;  // literals and `_` bind nothing
    }
  }

  // One pattern leaf's write. A declaring form (`let` / `mut`) binds a new
  // name exactly as `let x = v` does, cell included when the name is
  // captured; a `let`-less one reassigns the visible binding with `x = v`'s
  // rules, mutability check and all. An owned `src` hands its `+1` to the
  // store (`_` drops it back to the sweep, as does the unreachable code
  // after an ImmutErr).
  void bind_pattern_name(const peg::Ast& at, const peg::Ast& ident,
                         int32_t src, bool src_owned, bool is_mut,
                         bool declares) {
    auto name = std::string(ident.token);
    if (culebra::is_sink_name(name)) return;
    ExprResult v{src, src_owned};
    if (declares) {
      // A leaf whose name was pre-declared here fills that cell instead of
      // minting a second one — compile_assign_var's rule.
      if (Binding* pre = predeclared_here(name)) {
        fill_predeclared(at, ident, *pre, v, is_mut);
        return;
      }
      if (Binding* held = captured_here(name)) {
        redeclare_held(ident, *held, v, is_mut);
        return;
      }
      // A REPL line's top-level leaf binds in the session, like `let x = v`.
      if (repl_top()) {
        Binding& sb = bind_session(ident, name);
        note_declaration(ident, sb);
        store_cell(at, sb.slot, v);
        emit_session_decl_bind(sb, is_mut);
        sb.is_mut = is_mut;
        sb.lazy = false;
        sb.shadowed_builtin = false;
        return;
      }
      bool cell = info_->captured_locals.contains(name);
      int32_t slot =
          cell ? alloc_cell_slot(ident, name) : alloc_slot(ident, name);
      if (cell) {
        store_new_cell(at, slot, v);
      } else {
        store_into(slot, v, /*dst_is_fresh=*/true);
      }
      push_binding(ident, {name, slot, is_mut, cell});
      return;
    }
    const Binding* b = lookup_or_session(ident, name);
    bool leaf_declares = !b && !is_stdlib_namespace(name) && !is_stdlib_global(name);
    if (!leaf_declares) check_write(ident, b);
    // A leaf naming nothing visible declares it, exactly as bare `x = v`
    // does — immutably. (`self` is not special here: the interp's pattern
    // walk binds it like any other leaf, probed on both backends.)
    if (leaf_declares) {
      bind_pattern_name(at, ident, src, src_owned, /*is_mut=*/false,
                        /*declares=*/true);
      return;
    }
    if (!b) {  // a stdlib global: an existing immutable binding, so it refuses
      emit(Op::ImmutErr, kconst_str(name));
      return;
    }
    emit_rebind(at, *b, v);  // at the statement's stamp
  }

  // Emits the tests for one leaf pattern: fall through on match, jump (via
  // `fail`) on mismatch. Bindings are NOT emitted here — the caller binds
  // after the whole pattern passed, which is what makes the fail edges
  // release-free.
  // The pattern testers' shared tag gate: fall through when the subject's
  // tag is in `tags`, otherwise jump via `fail`.
  void emit_tag_gate(int32_t subj, std::initializer_list<int8_t> tags,
                     std::vector<size_t>& fail) {
    std::vector<size_t> ok;
    for (int8_t t : tags) ok.push_back(emit(Op::JumpIfTag, subj, 0, t));
    fail.push_back(emit(Op::Jump));
    for (size_t ix : ok) patch_to_here(ix);
  }

  void compile_pattern_test(const peg::Ast& pat, int32_t subj,
                            std::vector<size_t>& fail) {
    using namespace peg::udl;
    // A PATTERN node with children is an or-pattern: alternatives tried in
    // order, first match wins. An alternative never binds — parse rejects
    // that shape (`reject_or_pattern_binding`), which is what lets the tests
    // below stand alone from the binding pass.
    if (pat.tag == "PATTERN"_ && !pat.nodes.empty()) {
      std::vector<size_t> ok_jumps;
      for (size_t i = 0; i < pat.nodes.size(); i++) {
        std::vector<size_t> alt_fail;
        compile_pattern_test(*pat.nodes[i], subj, alt_fail);
        if (i + 1 < pat.nodes.size()) {
          ok_jumps.push_back(emit(Op::Jump));
          for (size_t ix : alt_fail) patch_to_here(ix);
        } else {
          fail.insert(fail.end(), alt_fail.begin(), alt_fail.end());
        }
      }
      for (size_t ix : ok_jumps) patch_to_here(ix);
      return;
    }
    // Tag gate: fall through when the subject's tag is in `tags`.
    auto tag_gate = [&](std::initializer_list<int8_t> tags) {
      emit_tag_gate(subj, tags, fail);
    };
    // Value check after the gate: Eq against the literal constant. The
    // gate makes Eq's dispatch exact (a Float subject never numerically
    // equals a Long pattern — interp's try_pattern checks type first).
    auto lit_eq = [&](int32_t kidx) {
      int32_t k = alloc_temp(pat);
      emit(Op::LoadConst, k, kidx);
      int32_t t = alloc_temp(pat);
      emit(Op::Eq, t, subj, k);
      fail.push_back(emit(Op::JumpIfFalse, t));
    };
    switch (pat.tag) {
      case "WILDCARD"_:
      case "IDENTIFIER"_:
        return;  // always matches; IDENTIFIER binds in the caller
      case "TYPED_IDENT"_:
        compile_type_gate(*pat.nodes[1], subj, fail);
        return;
      case "TYPE_PATTERN"_:  // a type name alone: the gate, and no binding
        compile_type_gate(pat, subj, fail);
        return;
      case "NIL"_:
        tag_gate({TAG_NIL});
        return;
      case "BOOLEAN"_:
        tag_gate({TAG_BOOL});
        lit_eq(kconst({TAG_BOOL, pat.token == "true"}));
        return;
      case "NUMBER"_:
      case "FLOAT"_:
      case "UNARY_MINUS"_: {
        // A numeric literal, negated or not (the grammar admits nothing else
        // under the minus here): the same type and an equal value.
        auto v = *literal_scalar(pat);
        tag_gate({static_cast<int8_t>(v.tag)});
        lit_eq(kconst(v));
        return;
      }
      case "RANGE_PATTERN"_: {
        // Range#contains' interval, inlined: a number of either type passes
        // the gate (anything else is outside, never an error), then Le/Lt's
        // own numeric arms decide — exact on two Longs, promoted otherwise,
        // false on NaN.
        auto lay = culebra::decode_range_layout(pat);
        tag_gate({TAG_LONG, TAG_FLOAT});
        auto bound = [&](const peg::Ast& lit, Op op, bool subj_first) {
          int32_t k = alloc_temp(pat);
          emit(Op::LoadConst, k, kconst(*literal_scalar(lit)));
          int32_t t = alloc_temp(pat);
          emit(op, t, subj_first ? subj : k, subj_first ? k : subj);
          fail.push_back(emit(Op::JumpIfFalse, t));
        };
        if (lay.start) bound(*lay.start, Op::Le, /*subj_first=*/false);
        if (lay.end) {
          bound(*lay.end, lay.inclusive ? Op::Le : Op::Lt, /*subj_first=*/true);
        }
        return;
      }
      case "STRING"_:
      case "INTERPOLATED_CONTENT"_:
      case "INTERPOLATED_STRING"_: {
        // A string literal pattern matches String and StringView subjects
        // by content (try_pattern's to_string_view comparison; Eq on two
        // strlikes is that comparison). Only constant interpolated forms
        // are valid — an embedded expression makes the pattern a
        // never-match, mirroring interp/JIT's pre-execution-lint defense.
        std::string s;
        if (pat.tag == "STRING"_) {
          s = std::string(pat.token);
        } else if (pat.tag == "INTERPOLATED_CONTENT"_) {
          s = culebra::decode_interpolated_content(pat.token);
        } else {
          for (const auto& child : pat.nodes) {
            if (child->tag != "INTERPOLATED_CONTENT"_) {
              fail.push_back(emit(Op::Jump));
              return;
            }
            s += culebra::decode_interpolated_content(child->token);
          }
        }
        tag_gate({TAG_STRING, TAG_STRINGVIEW});
        lit_eq(kconst_str(s));
        return;
      }
      case "ARRAY_PATTERN"_:
        compile_seq_pattern_test(pat, subj, fail, /*allow_rest=*/true);
        return;
      case "FOR_BINDING"_:  // multi-target `for k, v in …`: a tuple's shape
      case "TUPLE_PATTERN"_:
        compile_seq_pattern_test(pat, subj, fail, /*allow_rest=*/false);
        return;
      case "OBJECT_PATTERN"_:
        compile_obj_pattern_test(pat, subj, fail);
        return;
      case "CTOR_PATTERN"_:
        compile_ctor_pattern_test(pat, subj, fail);
        return;
      default:
        reject(pat, culebra::format("pattern '{}'", pat.name));
    }
  }

  // Does matching this pattern test anything, or does it accept every value?
  // A pattern that only binds needs no element read in the testing walk.
  static bool pattern_has_test(const peg::Ast& pat) {
    using namespace peg::udl;
    return !(pat.tag == "WILDCARD"_ || pat.tag == "IDENTIFIER"_ ||
             pat.tag == "REST_PATTERN"_);
  }

  // The `...rest` element's position in an array pattern, or -1. A second
  // rest makes the pattern a never-match in the other backends (interp bails
  // out of ARRAY_PATTERN, the JIT leaves the extra REST_PATTERN to its
  // default-false arm), which `too_many` reports back.
  static int rest_index(const peg::Ast& pat, bool allow_rest,
                        bool& too_many) {
    using namespace peg::udl;
    int found = -1;
    too_many = false;
    if (!allow_rest) return -1;  // a tuple pattern's grammar has no rest
    for (size_t i = 0; i < pat.nodes.size(); i++) {
      if (pat.nodes[i]->tag != "REST_PATTERN"_) continue;
      if (found >= 0) {
        too_many = true;
        return found;
      }
      found = static_cast<int>(i);
    }
    return found;
  }

  // `[p, q]` / `(p, q)` / `[h, ...t, z]`: shape and length, then the element
  // sub-patterns that test something. Post-rest elements index from the end,
  // so the tail's length never has to reach a register.
  void compile_seq_pattern_test(const peg::Ast& pat, int32_t subj,
                                std::vector<size_t>& fail, bool allow_rest) {
    bool too_many = false;
    int rest = rest_index(pat, allow_rest, too_many);
    if (too_many) {
      fail.push_back(emit(Op::Jump));  // at most one rest: never matches
      return;
    }
    const auto& elems = pat.nodes;
    auto fixed = static_cast<int32_t>(elems.size() - (rest >= 0 ? 1 : 0));
    fail.push_back(emit(Op::SeqChk, subj, 0, fixed, rest >= 0 ? 1 : 0));
    for (size_t i = 0; i < elems.size(); i++) {
      if (static_cast<int>(i) == rest || !pattern_has_test(*elems[i])) continue;
      int32_t at = rest >= 0 && static_cast<int>(i) > rest
                       ? static_cast<int32_t>(i) - static_cast<int32_t>(
                                                       elems.size())
                       : static_cast<int32_t>(i);
      int32_t t = alloc_temp(pat);
      emit(Op::SeqGet, t, subj, at);
      compile_pattern_test(*elems[i], t, fail);
    }
  }

  // `{k}` / `{k: p}`: an Object, then every named key present (extra keys are
  // ignored). The tag gate stands on its own so `{}` still rejects a
  // non-Object, which no entry would be left to catch.
  // `Ok(x)` / `Result.Ok(x)`: an enum variant, then its positional payload
  // fields against the sub-patterns. The path goes to TypeMatch whole, read
  // as a constructor's name (d=1, ctor_matches): a qualified name is the
  // variant plus the enum it belongs to, which is what tells two enums that
  // each declare an `Ok` apart, and an unqualified `Long(x)` is the variant
  // `Long` though no Object is a `Long`. The TAG_OBJECT gate comes first,
  // so the field reads below never take a scalar for an object.
  void compile_ctor_pattern_test(const peg::Ast& pat, int32_t subj,
                                 std::vector<size_t>& fail) {
    emit_tag_gate(subj, {TAG_OBJECT}, fail);
    fail.push_back(emit(Op::TypeMatch, subj, 0,
                        kconst_str(pat.nodes[0]->token), /*ctor=*/1));
    for (size_t i = 1; i < pat.nodes.size(); i++) {
      int32_t t = alloc_temp(*pat.nodes[i]);
      fail.push_back(emit(Op::ObjGet, t, 0, subj,
                          name_const(culebra::positional_field_name(i - 1))));
      if (pattern_has_test(*pat.nodes[i]))
        compile_pattern_test(*pat.nodes[i], t, fail);
    }
  }

  // The key an object pattern entry names: `key: pattern` or the bare `key`.
  static std::string_view object_entry_key(const peg::Ast& entry) {
    using namespace peg::udl;
    return entry.tag == "OBJECT_PAT_ENTRY"_ ? entry.nodes[0]->token
                                            : entry.token;
  }

  // The keys an object pattern names, `;` separated: what its `...rest` leaves
  // out. A key is an identifier, so no key holds the separator.
  static std::string object_pattern_keys(const peg::Ast& pat) {
    using namespace peg::udl;
    std::string keys;
    for (const auto& entry : pat.nodes) {
      if (entry->tag == "REST_PATTERN"_) continue;
      if (!keys.empty()) keys += ';';
      keys += object_entry_key(*entry);
    }
    return keys;
  }

  void compile_obj_pattern_test(const peg::Ast& pat, int32_t subj,
                                std::vector<size_t>& fail) {
    using namespace peg::udl;
    emit_tag_gate(subj, {TAG_OBJECT}, fail);
    for (const auto& entry : pat.nodes) {
      if (entry->tag == "REST_PATTERN"_) {
        // Only a plain Object has entries to hand over. The rest itself is
        // built once, by the bind walk.
        fail.push_back(emit(Op::ObjPlain, 0, 0, subj));
        continue;
      }
      bool full = entry->tag == "OBJECT_PAT_ENTRY"_;
      const peg::Ast* sub = full ? entry->nodes[1].get() : nullptr;
      auto key = object_entry_key(*entry);
      int32_t t = alloc_temp(*entry);
      fail.push_back(emit(Op::ObjGet, t, 0, subj, name_const(key)));
      if (sub && pattern_has_test(*sub)) compile_pattern_test(*sub, t, fail);
    }
  }

  // One alternative of an annotation, as tag compares that jump (via `skip`)
  // when one matches. Mirrors _culebra_type_matches_single's own structure
  // in order: a callable or an all-of bound is not a tag set, a trailing `?`
  // also admits Nil, generic args are documentation, and the base case is
  // that function's _culebra_type_tags test — which is why a hit here can
  // never disagree with it. Anything else (a user class, an enum, a trait)
  // emits nothing and leaves the decision to the check itself.
  void emit_type_check_gate_alt(std::string_view tn, int32_t subj,
                          std::vector<size_t>& skip) {
    if (culebra::is_fn_type(tn) || culebra::has_toplevel_plus(tn)) return;
    if (!tn.empty() && tn.back() == '?') {
      skip.push_back(emit(Op::JumpIfTag, subj, 0, TAG_NIL));
      emit_type_check_gate_alt(tn.substr(0, tn.size() - 1), subj, skip);
      return;
    }
    if (tn.find('<') != std::string_view::npos)
      tn = culebra::parse_generic_head(tn).outer;
    auto t = _culebra_type_tags(tn);
    for (int8_t tag = 0; tag < 16; ++tag)
      if (t.has(tag)) skip.push_back(emit(Op::JumpIfTag, subj, 0, tag));
  }

  // Tag fast path in front of a ChkArg / ChkTypeAt against type_sites[site]:
  // a value of a tag the interned annotation admits jumps past the check,
  // anything else falls into it. The check is emitted unchanged, so every
  // error keeps its kind, message and position, and the gate can only ever
  // skip a check that would have passed. Emitted as bytecode, so the
  // executor, `--jit` and AOT all get it.
  void emit_type_check_gate(int32_t site, int32_t subj,
                            std::vector<size_t>& skip) {
    const CulebraTagSet tags = chunk_.type_sites[site]->tags;
    for (int8_t tag = 0; tag < 16; ++tag)
      if (_culebra_tag_set_has(tags, tag))
        skip.push_back(emit(Op::JumpIfTag, subj, 0, tag));
  }

  // A value checked against an annotation where it stands (stamped by the
  // caller; d<0 reports at this instruction): the tag gate, then the check
  // the gate skips when the tag already matches, worded by `context`.
  void emit_type_check(std::string_view type, int32_t slot,
                       const std::string& context) {
    if (!culebra::TypeAnnotation::checks_anything(type)) return;
    int32_t site = type_site(type);
    std::vector<size_t> skip;
    emit_type_check_gate(site, slot, skip);
    emit(Op::ChkTypeAt, slot, site, kconst_str(context), -1);
    for (size_t ix : skip) patch_to_here(ix);
  }

  // A declared parameter type checked at its argument, as "parameter 'x'".
  void emit_param_type_check(std::string_view type, int32_t slot,
                             std::string_view pname) {
    emit_type_check(type, slot, culebra::format("parameter '{}'", pname));
  }

  // A pattern's type annotation: fall through when the subject satisfies it,
  // jump (via `fail`) when it doesn't, as the annotation's check decides.
  // Each alternative is the check's own tag gate (emit_type_check_gate_alt),
  // then the runtime's type_matches unless the tags already decided the name
  // (_culebra_type_tags' `exact`; generic args stripped, so `Array<Long>` is
  // Array's tag alone). A union ORs its alternatives, and an `Any`
  // alternative (an unbounded Generic parameter's, too) gates nothing at all.
  void compile_type_gate(const peg::Ast& type_node, int32_t subj,
                         std::vector<size_t>& fail) {
    auto full = lower_annotation(type_node.token);
    // (name, whether its tag decides it). Collected before emitting so an
    // `Any` alternative can drop the whole gate without leaving half of it
    // behind.
    std::vector<std::pair<std::string_view, bool>> alts;
    auto add_single = [&](std::string_view tn) -> bool {  // false: Any
      auto head = tn;
      if (head.find('<') != std::string_view::npos)
        head = culebra::parse_generic_head(head).outer;
      if (head == "Any") return false;
      alts.push_back({head, _culebra_type_tags(head).exact});
      return true;
    };
    if (full.find('|') != std::string_view::npos) {
      for (auto cand : culebra::split_union_types(full))
        if (!add_single(cand)) return;
    } else if (!add_single(full)) {
      return;
    }
    std::vector<size_t> ok;
    for (const auto& [name, decided] : alts) {
      emit_type_check_gate_alt(name, subj, ok);
      if (decided) continue;
      // TypeMatch falls through on a match; this chain wants the opposite
      // polarity, so the mismatch edge is what continues to the next
      // alternative.
      size_t nomatch = emit(Op::TypeMatch, subj, 0, kconst_str(name));
      ok.push_back(emit(Op::Jump));
      patch_to_here(nomatch);
    }
    fail.push_back(emit(Op::Jump));
    for (size_t ix : ok) patch_to_here(ix);
  }

  // Interpolated / triple strings over a normalized piece list: literal
  // chunks fold at compile time (consecutive ones into one constant, so a
  // pure-literal string is a single LoadConst with no concat chain — the
  // compile_triple_string fold); each `{expr}` piece renders through Disp,
  // or Fmt with its spec, and StrCat chains the accumulator left-to-right
  // (compile_interpolated_string's order). Strings aren't RC'd, so the
  // temps carry no release pressure.
  // Left-fold StrCat accumulator: the first piece becomes the accumulator,
  // later ones chain through a temp, and finish() answers the empty string
  // when nothing was added. Shared by the interpolation and format-spec
  // builders — the ownership-sensitive concat logic lives once.
  struct StrCatAcc {
    Compiler& c;
    const peg::Ast& at;
    int32_t acc = -1;
    void add(int32_t piece) {
      if (acc < 0) {
        acc = piece;
        return;
      }
      int32_t t = c.alloc_temp(at);
      c.emit(Op::StrCat, t, acc, piece);
      acc = t;
    }
    int32_t finish() {
      if (acc < 0) {
        acc = c.alloc_temp(at);
        c.emit(Op::LoadConst, acc, c.kconst_str(""));
      }
      return acc;
    }
  };

  ExprResult compile_interp_pieces(
      const peg::Ast& ast, const std::vector<culebra::InterpPiece>& pieces) {
    using namespace peg::udl;
    std::string pending;
    StrCatAcc cat{*this, ast};
    auto flush = [&] {
      if (pending.empty()) return;
      int32_t t = alloc_temp(ast);
      emit(Op::LoadConst, t, kconst_str(pending));
      pending.clear();
      cat.add(t);
    };
    for (const auto& p : pieces) {
      if (!p.expr) {
        pending += culebra::decode_interpolated_content(p.text);
        continue;
      }
      flush();
      const peg::Ast& node = *p.expr;
      auto view = culebra::view_interp_expr(node);
      auto v = compile_expr(*view.value);
      // A spec with its own `{field}` is built before the render op, out of
      // the value that is already in hand — the fields are ordinary
      // expressions and run in source order, as the other engines run them.
      int32_t spec_slot = -1;
      if (view.spec && !view.constant_spec)
        spec_slot = compile_format_spec(*view.spec);
      // SetOpPos rides the enclosing string literal's stamp (the pending
      // position here); the render op itself is stamped at the piece so
      // Fmt's spec errors report the `{expr:spec}` node.
      emit(Op::SetOpPos);
      int32_t t = alloc_temp(ast);
      StampGuard pos(*this, node);
      if (spec_slot >= 0)
        emit(Op::Fmt, t, v.slot, spec_slot, 1);
      else if (view.spec)
        emit(Op::Fmt, t, v.slot, kconst_str(view.spec_text));
      else
        emit(Op::Disp, t, v.slot);
      cat.add(t);
    }
    flush();
    return {cat.finish(), true};
  }

  // A spec carrying nested `{field}`s (`"{s:>{w}}"`): literal chunks are
  // constants, each field's Long becomes its decimal text, and the pieces
  // concatenate left to right — the interp's build_format_spec piece for
  // piece, so both assemble the same spec and reject the same non-Long
  // field at the field's own position.
  int32_t compile_format_spec(const peg::Ast& spec) {
    StrCatAcc acc{*this, spec};
    for (const auto& node : spec.nodes) {
      auto piece = culebra::view_spec_piece(*node);
      if (!piece.expr) {
        int32_t t = alloc_temp(spec);
        emit(Op::LoadConst, t, kconst_str(piece.text));
        acc.add(t);
        continue;
      }
      const auto& field = *piece.expr;
      auto v = compile_expr(field);
      {
        StampGuard fpos(*this, field);
        size_t skip = emit(Op::JumpIfTag, v.slot, 0, TAG_LONG);
        emit(Op::ChkTypeAt, v.slot, type_site("Long"),
             kconst_str(culebra::kSpecFieldContext), -1);
        patch_to_here(skip);
      }
      int32_t t = alloc_temp(field);
      emit(Op::Disp, t, v.slot);
      acc.add(t);
    }
    return acc.finish();
  }

  ExprResult compile_expr(const peg::Ast& ast) {
    using namespace peg::udl;
    StampGuard pos(*this, ast);
    switch (ast.tag) {
      case "NUMBER"_:
      case "FLOAT"_:
      case "BOOLEAN"_: {
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst(*literal_scalar(ast)));
        return {t, true};
      }
      case "NIL"_: {
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
        return {t, true};
      }
      case "STRING"_: {
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst_str(ast.token));
        return {t, true};
      }
      case "INTERPOLATED_STRING"_: {
        std::vector<culebra::InterpPiece> pieces;
        pieces.reserve(ast.nodes.size());
        for (const auto& piece : ast.nodes) {
          if (piece->tag == "INTERPOLATED_CONTENT"_)
            pieces.push_back({std::string(piece->token), nullptr});
          else
            pieces.push_back({{}, piece.get()});
        }
        return compile_interp_pieces(ast, pieces);
      }
      case "TRIPLE_STRING"_:
        // normalize_triple_pieces is the shared dedent authority (its
        // SyntaxError for a mis-indented close surfaces at compile time
        // here, like the JIT).
        return compile_interp_pieces(ast, culebra::normalize_triple_pieces(ast));
      case "ARRAY"_: {
        int32_t t = alloc_temp(ast);
        emit(Op::ArrayNew, t);
        if (ast.nodes.size() > 1) {  // sized: [v](n) / [v](n, d)
          auto count = compile_expr(*ast.nodes[1]);
          ExprResult def{-1, false};
          if (ast.nodes.size() > 2) def = compile_expr(*ast.nodes[2]);
          // Count and default stay register-owned (array_resize borrows
          // both); every count error anchors at the array literal, the
          // interp's eval boundary / the JIT's PosGuard position.
          StampGuard pos(*this, ast);
          emit(Op::ArrayResize, t, count.slot, def.slot);
        }
        const auto& seq = *ast.nodes[0];
        bool has_spread = false;
        for (const auto& e : seq.nodes)
          if (e->tag == "SPREAD_ELEM"_) has_spread = true;
        for (size_t i = 0; i < seq.nodes.size(); i++) {
          const auto& e = *seq.nodes[i];
          if (e.tag == "SPREAD_ELEM"_) {
            // array_extend borrows the source — no owned_src: a temp's +1
            // falls to the statement sweep, a binding stays untouched.
            auto v = compile_expr(*e.nodes[0]);
            StampGuard pos(*this, e);
            emit(Op::ArrayExtend, t, v.slot);
          } else if (has_spread) {
            // A spread broke the index alignment: pure append, the JIT's
            // has_spread switch. (A sized literal cannot reach here — the
            // sized+spread mix is a parse-time SyntaxError.)
            auto v = compile_expr(e);
            emit(Op::ArrayPush, t, owned_src(e, v));
          } else {
            // ArrayAppend absorbs a +1: owned_src retains a borrowed slot
            // into a temp and drops a consumed temp from the sweep list.
            auto v = compile_expr(e);
            emit(Op::ArrayAppend, t, static_cast<int32_t>(i),
                 owned_src(e, v));
          }
        }
        return {t, true};
      }
      case "RANGE"_:
      case "RANGE_OPERATOR"_:  // bare `..`: open both ends
        return compile_range(ast);
      case "TUPLE"_: {
        int32_t t = alloc_temp(ast);
        emit(Op::TupleNew, t, static_cast<int32_t>(ast.nodes.size()));
        for (const auto& n : ast.nodes) {
          auto v = compile_expr(*n);
          emit(Op::TuplePush, t, owned_src(*n, v));
        }
        return {t, true};
      }
      case "OBJECT"_: {
        int32_t t = alloc_temp(ast);
        // A literal whose properties are all plain IDENTIFIER keys — a
        // subset of the ones the loop below routes through Op::ObjectSet
        // (never ObjectSetAny or ObjectMerge (spread)) — has an entirely
        // static final key set. Pre-build its Shape and
        // slots once instead of transitioning through one Shape per key on
        // every execution (see ObjectNewShaped).
        bool all_static_keys = true;
        for (const auto& prop : ast.nodes) {
          if (prop->tag == "SPREAD_ELEM"_ ||
              culebra::view_object_property(*prop).key->tag !=
                  "IDENTIFIER"_) {
            all_static_keys = false;
            break;
          }
        }
        int32_t spec_idx = -1;
        if (all_static_keys) {
          Chunk::ObjectShapeSpec spec;
          for (const auto& prop : ast.nodes) {
            auto key = culebra::view_object_property(*prop).key->token;
            auto* data = reinterpret_cast<const char*>(
                chunk_.consts[name_const(key)].data);
            // Dedup in first-occurrence order — matches the shape a
            // duplicate key would transition to via sequential appends
            // (find_slot hits the first one, later ObjectSets overwrite it).
            if (std::find_if(spec.keys.begin(), spec.keys.end(),
                             [&](const char* k) { return key == k; }) ==
                spec.keys.end())
              spec.keys.push_back(data);
          }
          spec_idx = static_cast<int32_t>(chunk_.object_shape_specs.size());
          chunk_.object_shape_specs.push_back(std::move(spec));
          emit(Op::ObjectNewShaped, t, spec_idx);
        } else {
          emit(Op::ObjectNew, t);
        }
        for (const auto& prop : ast.nodes) {
          if (prop->tag == "SPREAD_ELEM"_) {
            // object_merge borrows the source; no owned_src — a temp's +1
            // falls to the statement sweep, a binding stays untouched.
            auto v = compile_expr(*prop->nodes[0]);
            // The non-Object-source TypeError carries this instruction's own
            // position — anchor it at the spread element, compile_array's
            // ArrayExtend precedent (distinct entries can each misreport).
            StampGuard pos(*this, *prop);
            emit(Op::ObjectMerge, t, v.slot);
            continue;
          }
          auto pv = culebra::view_object_property(*prop);
          // A String key spelled whole ('k', `k`, "k") is a name the program
          // wrote, as an IDENTIFIER is, and is stored as one: by name, so
          // its layout is never one budgeted for keys from data. Not one
          // holding a NUL: a name crosses the C ABI as a C string, so such a
          // key goes by value, whose bytes keep their length.
          std::string name(pv.key->token);
          bool named = pv.key->tag == "IDENTIFIER"_ ||
                       (culebra::_ast_literal_string(*pv.key, name) &&
                        nameable(name));
          if (!named) {
            // Any other literal key (Float/Number/Nil/Bool/Tuple, or a
            // String with an interpolation) — object_set_any. Both key and
            // value are absorbed.
            auto key = compile_expr(*pv.key);
            auto val = compile_expr(*pv.value);
            // Hashing an unhashable key throws positionless, and a String
            // key can also hit the well-known-name contract check (both
            // positionless) — publish the literal's own position first,
            // emit_object_set's emit order.
            StampGuard pos(*this, ast);
            emit(Op::SetOpPos);
            emit(Op::ObjectSetAny, t, owned_src(*pv.key, key),
                 owned_src(*pv.value, val), pv.is_mut ? 1 : 0);
            continue;
          }
          // A named key. Shorthand `{x}` reads the variable through the
          // ordinary identifier path (lookup / stdlib global / the same
          // compile-time "unresolved identifier" reject as a bare read —
          // interp's shorthand is a plain scope read too, so an undefined
          // name never reaches a runtime NameError in this slice).
          auto val = compile_expr(*pv.value);
          if (culebra::is_well_known_prop(name)) {
            // The contract error is positionless; publish the key's position
            // first (emit_object_set's condition — confined to the four
            // protocol names, a plain property pays nothing).
            StampGuard pos(*this, *pv.key);
            emit(Op::SetOpPos);
          }
          if (spec_idx >= 0) {
            // The slot is already there (ObjectNewShaped), at the index the
            // spec's key list gives — a duplicate key resolves to its first
            // occurrence, the slot the sequential form's find_slot hit.
            // Looked up by index each time: a nested literal in a value
            // expression may have grown `object_shape_specs` since.
            const auto& keys = chunk_.object_shape_specs[spec_idx].keys;
            auto it = std::find_if(keys.begin(), keys.end(), [&](const char* k) {
              return pv.key->token == k;
            });
            emit(Op::SlotInit, t, owned_src(*pv.value, val),
                 name_const(pv.key->token),
                 Chunk::encode_slot_init(
                     {static_cast<int32_t>(it - keys.begin()), pv.is_mut,
                      culebra::prop_key_kind(pv.key->token)}));
            continue;
          }
          emit(Op::ObjectSet, t, owned_src(*pv.value, val), name_const(name),
               pv.is_mut ? 1 : 0);
        }
        return {t, true};
      }
      case "IDENTIFIER"_: {
        // A receiver frame's `fn` reads as the bound wrapper (the JIT's
        // fn.handle path); a direct `fn(...)` call skips it and re-passes
        // the receiver instead — see compile_call.
        if (ast.token == "fn" && chunk_.fn_bound_slot >= 0) {
          int32_t t = alloc_temp(ast);
          emit(Op::FnHandle, t, chunk_.self_slot, chunk_.fn_slot,
               chunk_.fn_bound_slot);
          return {t, true};
        }
        // Inside an inlined `@value` body, `self` IS the unboxed run: it
        // goes through no Binding, so it can neither be shadowed by, nor
        // leak into, the surrounding frame. Every other name the body reads
        // is answered by the lookup below, which the frame confines to the
        // body's own (lookup_name_mut).
        if (!member_frames_.empty()) {
          const auto& f = member_frames_.back();
          if (ast.token == "self")
            return {f.base, /*owned=*/false, -1, f.layout, f.class_ast};
        }
        const Binding* b = lookup_at(ast);
        if (b) {
          // A `let mut` local the whole-scope walk proved unboxed for its
          // entire lexical extent (precheck_value_bindings_at): every textual
          // reference to it was independently classified as a shape this
          // splice mechanism understands before this binding was ever
          // marked, so this read, wherever it is reached from, is one of
          // them — the same "self IS the unboxed run" guarantee above,
          // widened from one fixed name per splice to any binding this
          // scope has proven unboxed.
          if (b->unboxed_class) {
            // value_ref_ok already proved THIS occurrence is a boundary
            // consumer (an ordinary call's argument, a container-literal
            // element, a container store) rather than one of the
            // run-native shapes above — rebox here instead of escaping the
            // marker to code that never learned to check it (spec §15.8).
            if (materialize_at_.contains(&ast))
              return materialize_run(
                  ast, {b->slot, /*owned=*/false, -1, b->unboxed_layout,
                        b->unboxed_class});
            return {b->slot, /*owned=*/false, -1, b->unboxed_layout,
                   b->unboxed_class};
          }
          return read_binding(ast, *b);
        }
        // `self` is not an unresolved name: every frame has one, and a frame
        // with no receiver holds the sentinel whose read is the interp's
        // NameError. Outside any function there is no slot to hold it, so
        // materialize the sentinel and let the same guard answer.
        // The exception is a session that already holds a `self`: only a
        // debugger builds one, and it does so from a paused method frame,
        // where `self` is exactly the receiver that frame is running on.
        // `fn` is the same: every function binds it, so unresolved it is a
        // read outside any function.
        if ((ast.token == "self" || ast.token == "fn") &&
            !session_declared(ast.token)) {
          int32_t t = alloc_temp(ast);
          emit(Op::LoadConst, t, kconst({TAG_NO_SELF, 0}));
          emit(Op::UnboundErr, t, kconst_str(ast.token));
          return {t, true};
        }
        // A REPL line's unresolved names belong to the session, and its cell
        // outranks the stdlib global of the same name — `let to_string = 7`
        // on one line makes `to_string` read 7 on the next. Which of the two
        // it is stays a run-time question (the cell is still unbound when the
        // stdlib wins), and read_shadowing already asks it that way.
        // A member body being spliced in was not written on a line: its
        // unresolved names are the stdlib's.
        if (repl_ && member_frames_.empty()) {
          // Inside a function the name is normally a free variable whose cell
          // the enclosing frame captured, which is what lets the body run on
          // another thread. A name declared only in a block or arm that did
          // not run reaches here too: nothing captured it, and its unbound
          // cell raises the NameError the script lane raises.
          return read_binding(ast, bind_session(ast, std::string(ast.token)));
        }
        if (is_stdlib_global(ast.token) || is_stdlib_namespace(ast.token)) {
          int32_t t = alloc_temp(ast);
          emit(Op::NsGet, t, kconst_str(ast.token));
          return {t, true};
        }
        // Nothing here binds the name and no stdlib global answers it: the
        // read is the interpreter's run-time NameError, raised where it
        // stands. Compile-time rejection would decline programs that only
        // mention the name on a path they never take (a doc example whose
        // point IS the error, `if false { … }`), and the differential gates
        // are what still catch a name the VM failed to bind — the
        // interpreter answers those, so the lanes diverge rather than agree.
        {
          int32_t t = alloc_temp(ast);
          emit(Op::RaiseErr, 0, kconst_str("NameError"),
               kconst_str(culebra::format("undefined variable '{}'", ast.token)));
          return {t, true};  // unreachable
        }
      }
      case "UNARY_MINUS"_:
        // `allow_trailing_class=false`: reached through the ordinary,
        // universal compile_expr dispatch, whose caller could be anything
        // (an argument, a print, a comparison) that never learned to check
        // `.unboxed`. Only try_inline_run_headed_chain (compile_call's own
        // upfront lookahead, which has ALSO validated a trailing chain
        // this result feeds into) is allowed to ask for the unboxed form —
        // see compile_unary_minus's own comment for why.
        return compile_unary_minus(ast, /*allow_trailing_class=*/false);
      case "UNARY_NOT"_: {
        auto r = compile_expr(*ast.nodes[1]);
        int32_t t = alloc_temp(ast);
        emit(Op::Not, t, r.slot);
        return {t, true};
      }
      case "UNARY_PLUS"_:
        return compile_expr(*ast.nodes[1]);
      case "UNARY_BNOT"_: {
        auto r = compile_expr(*ast.nodes[1]);
        int32_t t = alloc_temp(ast);
        emit(Op::BitNot, t, r.slot);
        return {t, true};
      }
      case "POWER"_: {
        // [base, POWER_OPERATOR, exponent]; right-associativity is the
        // grammar's recursion. Always the Pow op — see its enum note on
        // why the JIT's literal peepholes need no mirror here.
        auto base = compile_expr(*ast.nodes[0]);
        auto exp = compile_expr(*ast.nodes[2]);
        int32_t t = alloc_temp(ast);
        emit(Op::Pow, t, base.slot, exp.slot);
        return {t, true};
      }
      case "BIT_OR"_:
      case "BIT_XOR"_:
      case "BIT_AND"_:
      case "SHIFT"_:
      case "ADDITIVE"_:
      case "MULTIPLICATIVE"_:
        // `allow_trailing_class=false` for the same reason UNARY_MINUS
        // passes it above — see compile_fold's own comment.
        return compile_fold(ast, /*allow_trailing_class=*/false);
      case "CONDITION"_:
        return compile_condition(ast);
      case "LOGICAL_AND"_:
        return compile_short_circuit(ast, Op::JumpIfFalse);
      case "LOGICAL_OR"_:
        return compile_short_circuit(ast, Op::JumpIfTrue);
      case "NIL_COALESCE"_:
        return compile_short_circuit(ast, Op::JumpIfNotNil);
      case "IF"_:
      case "CONDITIONAL"_:
        return compile_if(ast);
      case "COND"_:
        return compile_cond(ast);
      case "ASSIGNMENT"_: {  // expression position: `let r = (w += 2)`
        auto r = compile_assignment(ast);
        assert(!r.unboxed_class &&
               "a binding an expression writes stays boxed "
               "(precheck_value_bindings_at)");
        return r;
      }
      case "DESTRUCTURE_ASSIGN"_:
        return compile_destructure_assign(ast);
      case "PLACE_ASSIGN"_:
        return compile_place_assign(ast);
      case "TRY"_:
        return compile_try(ast);
      case "MATCH"_:
        return compile_match(ast);
      case "YIELD"_: {  // the frame suspends, its value moved out
        if (!chunk_.is_generator) reject(ast, "yield outside a generator body");
        int32_t src = owned_src(ast, compile_expr(*ast.nodes[0]));
        emit_gen_suspend(ast, Op::Yield, src);
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
        return {t, true};
      }
      case "THROW"_: {
        int32_t src = owned_src(ast, compile_expr(*ast.nodes[0]));
        emit(Op::Throw, src);
        // Dummy nil for the (unreachable) expression value, keeping the
        // stream well-formed — the compile_throw pattern.
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
        return {t, true};
      }
      case "RETURN"_:
      case "BREAK"_:
      case "CONTINUE"_: {
        // The other diverging statements, reached wherever an expression is
        // (`let y = return e`, `f(return e)`, `[1, break]`): they never
        // produce a value, so the statement compiles as itself and the
        // dummy nil above stands in for the one nothing reads.
        compile_statement_inner(ast);
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
        return {t, true};
      }
      case "FUNCTION"_:
      case "LAMBDA"_: {
        // [PARAMETERS, RETURN_TYPE?, BLOCK] — the body is always last.
        int32_t idx = compile_fn_chunk(ast, ast.nodes[0].get(),
                                       *ast.nodes.back(), {.plain = true});
        int32_t t = alloc_temp(ast);
        emit(Op::MakeClosure, t, idx);
        return {t, true, idx};
      }
      case "CALL"_: {
        if (is_direct_global_call(ast, "println")) {
          emit(Op::Println, compile_expr(*ast.nodes[1]->nodes[0]).slot);
          int32_t t = alloc_temp(ast);
          emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
          return {t, true};
        }
        if (is_direct_global_call(ast, "to_float")) {
          int32_t v = compile_expr(*ast.nodes[1]->nodes[0]).slot;
          int32_t t = alloc_temp(ast);
          // The adapter reported its parse / type error at the call site
          // (_jit_thread.call_col), not at the argument — stamp the op after
          // the argument has compiled with positions of its own.
          StampGuard pos(*this, ast);
          emit(Op::ToFloat, t, v);
          return {t, true};
        }
        return compile_call(ast);
      }
      case "WHILE"_:
      case "FOR"_: {
        // Loops in value position evaluate to nil (interp parity:
        // `let d = while false { 1 }` reads nil).
        if (ast.tag == "WHILE"_) compile_while(ast);
        else compile_for(ast);
        int32_t t = alloc_temp(ast);
        emit(Op::LoadConst, t, kconst({TAG_NIL, 0}));
        return {t, true};
      }
      default:
        if (!ast.is_token && ast.nodes.size() == 1)
          return compile_expr(*ast.nodes[0]);
        reject(ast, culebra::format("expression '{}'", ast.name));
    }
  }
};

inline const char* op_name(Op op) {
  static constexpr const char* kNames[] = {
      "LoadConst", "Move",      "Take",       "Release",
      "Neg",       "Not",       "Add",        "Sub",          "Mul",
      "Div",       "Mod",       "Pow",        "JumpIfSame",   "MatMul",
      "BitAnd",    "BitOr",     "BitXor",     "Shl",          "Shr",
      "BitNot",
      "Eq",        "Ne",        "Lt",
      "Le",        "Gt",        "Ge",         "ArrayNew",     "ArrayAppend",
      "ArrayPush", "ArrayExtend", "ArrayResize",
      "TupleNew",  "TuplePush",
      "ObjectNew", "ObjectNewShaped", "ObjectSet", "SlotInit", "ObjectSetAny", "ObjectMerge",
      "ModReg",    "ModGet",
      "RangeNew",  "ChkLong",   "ChkNum",     "NilChk",
      "Index",     "IndexWr",   "IndexCo",    "IndexSet",
      "PropSet",   "PropWr",    "PropCo",     "NsWrChk",
      "PropVal",   "BareMethChk", "MethGate", "ChkParam", "CallRecv",
      "CbType",
      "ArityChk",  "BMeth",
      "PropRaw",
      "HasProp",   "UfcsTakes", "Drop",      "DropChk",    "ClsParamsChk", "ClsParamsWalk",
      "SeqChk",    "SeqGet",    "SeqRest",    "ObjGet",       "ObjPlain",    "ObjRest",     "DestrErr",
      "Jump",      "JumpIfFalse", "JumpIfTrue", "JumpIfNotNil", "JumpIfNil",
      "JumpIfTag",
      "MakeClosure", "Call",    "CallM",      "CallKw",  "RaiseErr", "Ret",
      "CellNew",   "CellGet",   "CellSet",    "CellRelease",  "BindCapture",
      "ImmutErr",  "UnboundErr", "MultifnReg", "MfSelf",       "ClsSelf",      "WkErr",
      "ClassMeta", "DeriveFn",  "RegPack",    "EnumVariant",  "TypeMatch",
      "DeclMatch",
      "ClassObj",  "BindStatic",
      "MakeInst",  "ValueBox",  "PropPeek",  "ValueUnbox", "ValueStore",
      "FieldsInit", "FieldInit", "SelfMerge",
      "TraitReset", "TraitDefault", "TraitReg", "PosSnap", "ChkTypeAt",
      "ChkArg",    "ArgTag",    "JumpIfFilled", "ArgsRest",   "KwRest",
      "RecEnter",
      "RecLeave",
      "NsGet",
      "SetOpPos",  "BoundPos",  "Disp",       "Fmt",          "StrCat",
      "Throw",     "Rethrow",    "CaughtPos",
      "DeferMark", "DeferPush",  "DeferRunTo",
      "ForOpen",   "ForNext",   "ForDispose",
      "ForPrep",   "ForLoop",   "Println",    "ToFloat",      "NsCall",
      "Safepoint", "DropSuppress",
      "BArity",    "LazyNsReg", "FnHandle",  "OwnedMark", "OwnedExit",
      "ReplCell",  "ReplBind",  "DbgStmt",
      "Halt",      "MoveRetain", "ReleaseMany",
      "GenStart",  "Yield"};
  static_assert(std::size(kNames) == static_cast<size_t>(Op::Yield) + 1);
  return kNames[static_cast<size_t>(op)];
}

inline std::string dump(const Chunk& c) {
  std::string out;
  out += culebra::format("; slots: {}\n", c.num_slots);
  if (!c.capture_src_slots.empty()) {
    out += "; captures from creator slots:";
    for (auto s : c.capture_src_slots) out += culebra::format(" r{}", s);
    out += "\n";
  }
  for (size_t s = 0; s < c.slot_names.size(); ++s)
    out += culebra::format(";   r{} = {}\n", s, c.slot_names[s]);
  for (size_t i = 0; i < c.code.size(); ++i) {
    const auto& in = c.code[i];
    auto [line, col] = chunk_pos_at(c, i);
    out += culebra::format("{:4}: {:<12} {:4} {:4} {:4} {:4}   ; {}:{}", i,
                           op_name(in.op), in.a, in.b, in.c, in.d, line, col);
    if (auto t = chunk_call_target_at(c, i); t.chunk >= 0 || t.callee_in_cell) {
      if (t.chunk >= 0)
        out += culebra::format(
            "  -> chunk {}{}", t.chunk,
            t.reach == Chunk::Reach::Mono        ? " (mono)"
            : t.reach == Chunk::Reach::MonoGated ? " (mono, gated)"
            : t.reach == Chunk::Reach::Guarded   ? " (guarded)"
                                                 : "");
      if (t.callee_in_cell) out += "  [callee in cell]";
    }
    if (in.op == Op::NsCall)
      out += culebra::format("  -> {}", nsfn_name(in.c));
    if (op_names_prop_site(in.op))
      out += culebra::format("  .{}", c.prop_sites[in.c].key);
    if (in.op == Op::ReleaseMany) {
      out += "  ->";
      for (int32_t sl : chunk_release_run(c, in))
        out += culebra::format(" r{}", sl);
    }
    out += "\n";
  }
  return out;
}

inline std::string dump(const VmProgram& p) {
  std::string out;
  for (size_t i = 0; i < p.chunks.size(); ++i) {
    const auto& c = p.chunks[i];
    if (i == 0) {
      out += "; == main ==\n";
    } else {
      out += culebra::format("; == fn {} (arity {}) ==\n", i, c.arity);
    }
    out += dump(c);
  }
  return out;
}

// The VM executor. A frame's registers live on the machine stack, where the
// conservative scan roots them for free, or — for a frame the loop entered
// itself — on the Runtime's VmStack, which the collector reads through its
// roots hook. Numeric/comparison dispatch mirrors the
// JIT's emit paths instruction for instruction: the Long×Long fast path is
// inline, everything else funnels into the exact runtime helper the JIT
// calls — so behavior, error kinds/messages, and positions match by
// construction. Helper throws propagate out of run() (no EH in the slice
// yet); the abandoned frame's registers are reclaimed by the conservative
// backstop, mirroring the JIT's uncaught-error path.
struct Exec {
  // The chunk a closure of ours runs, read off its meta (VmChunkRef). Only
  // MakeClosure mints a closure whose fn_ptr is the trampoline, and a rebuilt
  // one (another isolate's, the lazy-namespace registry's) carries the same
  // meta, so the fn_ptr is what says the meta is a VmChunkRef.
  static const VmFnDesc& desc_of(const JitClosure* cls) {
    assert(cls->fn_ptr == reinterpret_cast<void*>(&trampoline) && cls->meta);
    return reinterpret_cast<const VmChunkRef*>(cls->meta)->desc;
  }

  // The same for any closure: null when it is not one of ours, or names no
  // chunk of a live program.
  static const VmFnDesc* closure_desc(JitClosure* cls) {
    if (!cls || cls->fn_ptr != reinterpret_cast<void*>(&trampoline) ||
        !cls->meta)
      return nullptr;
    const VmFnDesc& d = desc_of(cls);
    if (!d.prog || static_cast<size_t>(d.chunk) >= d.prog->chunks.size())
      return nullptr;
    return &d;
  }

  // The metadata a closure over chunk `i` carries — built once per program
  // (build_param_metas) and handed to every closure MakeClosure mints, the
  // way the lowering hands over its module global.
  static const JitParamMeta* chunk_meta(const VmProgram& p, int32_t i) {
    assert(static_cast<size_t>(i) < p.param_metas.size());
    return &p.param_metas[i]->ref.meta;
  }

  // Safe for programs that outlive their own execution too (the REPL's
  // case): a closure one line built stays callable from a later one, since
  // what it names its chunk by is the program's, not the run's.
  static void run(VmProgram& p) {
    prepare(p);
    run_prepared(p);
  }

  static void prepare(VmProgram& p) {
    build_param_metas(p);
    _jit_vm_stack_roots_hook = &vm_stack_roots;
    for (size_t i = 0; i < p.param_metas.size(); ++i)
      p.param_metas[i]->ref.desc = {&p, static_cast<int32_t>(i)};
  }

  static void run_prepared(VmProgram& p) {
    at_boundary([&] { run_frame(p, 0, nullptr, 0, nullptr); });
  }

  // A run whose caller is itself the boundary (an isolate's thread, which
  // hands join() the value an uncaught `throw` carried): that throw goes on
  // as thrown rather than as the report.
  static void run_carrying(VmProgram& p) {
    prepare(p);
    at_boundary</*carry=*/true>([&] { run_frame(p, 0, nullptr, 0, nullptr); });
  }

  // The engine's boundary around program code: what it leaves uncaught goes
  // on as the report every lane prints, holding nothing in the Runtime. A
  // program's run, and the code a host runs for one outside it (the prompt's
  // echo calls a `__str__`). `carry`: see run_carrying.
  template <bool carry = false, class Body>
  static void at_boundary(Body&& body) {
    try {
      body();
    } catch (const CulebraException& e) {
      if constexpr (carry) throw;
      // Uncaught user throw: format first, then consume the carrier's
      // reference — JIT::exec's boundary, so main.cc prints the same
      // "uncaught: ..." on every lane.
      auto s = format_uncaught_throw(e);
      culebra_runtime_consume_throw(e);
      throw std::runtime_error(std::move(s));
    } catch (const Interrupted&) {
      culebra_runtime_release_passed_error();
      throw;
    } catch (CulebraError& e) {
      culebra_runtime_release_passed_error();
      // Backfill a positionless error from the published op position at
      // the engine boundary — JIT::exec's rule.
      _jit_backfill_op_pos(e);
      throw;
    }
  }

  // JitFn-ABI entry: native code (and the executor's own Call op) reaches a
  // VM function through the closure's fn_ptr like any other closure; the
  // closure's meta says which chunk to interpret. The receiver
  // scalars are unused until methods enter the slice.
  static void trampoline(JitValue* ret, JitClosure* cls, int8_t self_tag,
                         int64_t self_data, int64_t n_args, JitValue* args) {
    const VmFnDesc& d = desc_of(cls);
    *ret = run_frame(*d.prog, d.chunk, cls, n_args, args, self_tag, self_data);
  }

  // One culebra frame, as dispatch runs it. A run_frame keeps its own on
  // the machine stack (`parent` null); a resolved call made from inside the
  // loop pushes the callee's onto the Runtime's VmStack and keeps running,
  // instead of entering run_frame again (Lua's and V8's shape): no C++ frames
  // per culebra call, and a throw crosses culebra frames without crossing
  // C++ ones.
  struct VmStack;
  struct VmFrame {
    const Chunk* c;
    JitValue* regs;
    int64_t* marks;
    JitClosure* cls;
    JitValue* args;
    int64_t n_args;
    int32_t chunk_idx;
    // The instruction running: dispatch stores it at every instruction and
    // (re-)enters here, and the unwinder reads the frame's pc off it.
    const Insn* ip;
    int64_t frame_depth;
    VmFrame* parent;
    // Where this frame's callees go, resolved once per run_frame; null in a
    // debug session, which keeps every frame in run_frame (DbgFrameGuard).
    VmStack* stack;
    // The caller's call site: the result register, and the run of argument
    // registers the callee consumed (nil'd when it returns or throws, as
    // run_resolved's Drain does).
    int32_t ret_reg, run_base, run_n;
    size_t mark_seg, mark_used;  // the VmStack position to pop back to
    bool yielded = false;        // dispatch left through Op::Yield
  };

  // A debug session keeps the frame stack: the entry goes up as soon as the
  // window exists and comes down on every exit, throw included.
  struct DbgFrameGuard {
    bool on;
    DbgFrameGuard(bool on, const VmProgram& p, const Chunk& c, JitValue* regs)
        : on(on) {
      if (on) dbg_state().frames.push_back({&p, &c, regs});
    }
    ~DbgFrameGuard() {
      if (on) dbg_state().frames.pop_back();
    }
  };

  // The defer marks of the scopes open at `pc` move with the stack's height.
  static void gen_rebase_defers(const Chunk& c, JitValue* regs, size_t pc,
                                int64_t delta) {
    if (delta == 0) return;
    for (int32_t k = chunk_innermost_cleanup(c, pc); k >= 0;) {
      const auto& cu = c.cleanups[static_cast<size_t>(k)];
      if (cu.defer_mark_slot >= 0 && regs[cu.defer_mark_slot].tag == TAG_LONG)
        regs[cu.defer_mark_slot].data += delta;
      k = cu.parent;
    }
  }

  // Put `g`'s frame back on the machine stack (`regs`, `marks`) and its
  // defers back on the defer stack; the frame record to run it from.
  static VmFrame gen_restore(JitGenFrame& g, const Chunk& c, JitValue* regs,
                             int64_t* marks, bool closing, int64_t depth,
                             bool tracking) {
    std::memcpy(regs, g.regs.data(), g.regs.size() * sizeof(JitValue));
    // What the suspension point reads first (Compiler::emit_gen_suspend).
    regs[c.code[g.pc - 1].b] = JitValue{TAG_BOOL, closing ? 1 : 0};
    std::memcpy(marks, g.marks.data(), g.marks.size() * sizeof(int64_t));
    std::fill(g.regs.begin(), g.regs.end(), JitValue{TAG_NIL, 0});
    gen_rebase_defers(c, regs, g.pc, _jit_gen_defers_back(g));
    for (const auto& cu : c.cleanups)
      if (cu.parent < 0 && cu.site_slot >= 0)
        culebra_runtime_gen_resnap_site(&regs[cu.site_slot]);
    return VmFrame{.c = &c,
                   .regs = regs,
                   .marks = marks,
                   .cls = g.cls,
                   .args = nullptr,
                   .n_args = 0,
                   .chunk_idx = g.chunk,
                   .ip = c.code.data() + g.pc,
                   .frame_depth = depth,
                   .parent = nullptr,
                   .stack = tracking ? nullptr : &vm_stack()};
  }

  // JitGenFrame::resume for a frame this executor made: the registers go to
  // a window on the machine stack, dispatch runs from the saved pc, and at a
  // yield they go back.
  static bool gen_resume(JitGenFrame& g, JitValue& out, bool closing) {
    const VmProgram& p = *static_cast<const VmProgram*>(g.prog);
    const Chunk& c = p.chunks[static_cast<size_t>(g.chunk)];
    JitValue regs[c.num_slots > 0 ? c.num_slots : 1];
    int64_t marks[c.owned_depths > 0 ? c.owned_depths : 1];
    // The depth first: a RecursionError here leaves the frame suspended
    // and whole, nothing of it having moved.
    int64_t depth = c.counts_frame ? culebra_runtime_recursion_enter() : -1;
    JitGenActive active(g);  // a throw out of the body leaves the frame Done
    const bool tracking = dbg_state().tracking;
    VmFrame base = gen_restore(g, c, regs, marks, closing, depth, tracking);
    // The window is a frame of the call stack again, on top of its resumer.
    DbgFrameGuard dbg_frame{tracking, p, c, regs};
    VmFrame* top = &base;
    JitValue rv;
    for (;;) {
      try {
        rv = dispatch(p, top);
        break;
      } catch (...) {
        if (!unwind_frames(top, &base)) throw;
      }
    }
    if (!base.yielded) {
      _culebra_value_release_impl(static_cast<int8_t>(rv.tag), rv.data);
      return false;
    }
    std::memcpy(g.regs.data(), regs, g.regs.size() * sizeof(JitValue));
    std::memcpy(g.marks.data(), marks, g.marks.size() * sizeof(int64_t));
    g.pc = static_cast<size_t>(base.ip - c.code.data());
    g.jit.state = c.code[g.pc - 1].c;
    _jit_gen_defers_away(g);
    active.leave(JitGenFrame::Suspended);
    out = rv;
    return true;
  }

  // The register windows of inline frames, per Runtime — the frames belong
  // to the heap that holds their values, and a Runtime's teardown finds its
  // stack empty or revived empty (kSlotVmStack). Segments never move, so a
  // frame's `regs` and `parent` stay valid; the collector reads the frames'
  // registers through vm_stack_roots, since nothing here is on the machine
  // stack its scan walks.
  struct VmStack {
    static constexpr size_t kSegment = size_t{1} << 15;  // JitValues
    std::vector<std::unique_ptr<JitValue[]>> segs;
    size_t seg = 0, used = 0;
  };
  static VmStack& vm_stack() {
    return culebra::runtime_substate<VmStack>(culebra::kSlotVmStack);
  }
  // A frame's block: the record, then its registers, then its marks.
  static constexpr size_t kFrameHeader =
      (sizeof(VmFrame) + sizeof(JitValue) - 1) / sizeof(JitValue);
  static size_t frame_block_size(const Chunk& c) {
    return kFrameHeader + static_cast<size_t>(c.num_slots) +
           static_cast<size_t>(c.owned_depths);
  }
  // Uninitialized: the caller writes the record before anything can walk it.
  static JitValue* vm_stack_alloc(VmStack& vs, size_t n) {
    if (vs.segs.empty()) vs.segs.emplace_back(new JitValue[VmStack::kSegment]);
    if (vs.used + n > VmStack::kSegment) {
      // A null record ends the root walk's pass over this segment.
      if (VmStack::kSegment - vs.used >= kFrameHeader)
        std::memset(vs.segs[vs.seg].get() + vs.used, 0,
                    kFrameHeader * sizeof(JitValue));
      if (++vs.seg == vs.segs.size())
        vs.segs.emplace_back(new JitValue[VmStack::kSegment]);
      vs.used = 0;
    }
    JitValue* at = vs.segs[vs.seg].get() + vs.used;
    vs.used += n;
    return at;
  }
  // Each live frame's registers and closure, walked block by block: the
  // record at the head of a block says how long it is. A register's payload
  // goes in whatever its tag says — a cell slot's JitCell, a for-in cursor's
  // closures ride TAG_LONG — so this is the machine-stack scan's rule, every
  // payload a candidate, not _gc_push_value's.
  static void vm_stack_roots(std::vector<void*>& out) {
    auto& vs = vm_stack();
    for (size_t s = 0; s < vs.segs.size() && s <= vs.seg; ++s) {
      JitValue* at = vs.segs[s].get();
      JitValue* end = at + (s < vs.seg ? VmStack::kSegment : vs.used);
      while (at + kFrameHeader <= end) {
        const auto* f = reinterpret_cast<const VmFrame*>(at);
        if (!f->c) break;
        for (int32_t i = 0; i < f->c->num_slots; ++i)
          out.push_back(reinterpret_cast<void*>(f->regs[i].data));
        out.push_back(f->cls);
        at += frame_block_size(*f->c);
      }
    }
  }

  // Param binding, mirroring the JIT prologue: fewer args than the required
  // count raises the interp's ArityError at the published call site; extras
  // drop (their +1 released) since __ARGS__ is outside the slice. The
  // recursion guard is a prologue instruction, after the parameters bind
  // (TypeError-before-RecursionError order), and `leave` runs only on the
  // normal return — unwinding skips it, like the JIT's frames.
  static void bind_params(const Chunk& c, JitValue* regs, JitClosure* cls,
                          int64_t n_args, JitValue* args, int8_t self_tag,
                          int64_t self_data) {
    if (!c.forwards_args && n_args < c.required) {
      for (int64_t i = 0; i < n_args; ++i)
        _culebra_value_release_impl(static_cast<int8_t>(args[i].tag),
                                    args[i].data);
      // The receiver's +1 would strand here too — the JIT's arity error
      // releases it in the same prologue, before the frame's cleanup
      // ladder covers anything.
      _culebra_value_release_impl(self_tag, self_data);
      // The runtime helper owns the diagnostic (message + prefer-the-
      // published-call-site policy) for every lane; cold path.
      std::vector<const char*> names;
      names.reserve(c.param_names.size());
      for (const auto& nm : c.param_names) names.push_back(nm.c_str());
      culebra_runtime_arity_missing(names.data(), n_args, 0, 0);
    }
    // A slot the caller did not fill takes the sentinel its defaulted
    // param's JumpIfFilled tests (the kwargs resolver's middle-gap tag,
    // which is also what a compiled caller leaves in the slab). A frame
    // that forwards its arguments (the ctor thunk) touches neither.
    if (!c.forwards_args) {
      // Where the caller's values stop being bindings: a resolved slab
      // fills every slot up to the arity, while a plain positional call to
      // a function with a `**rest` has nothing to bind past its last
      // regular parameter — the rest of what it passed is overflow. The
      // resolver's marker on the rest slot is what tells the two apart.
      int64_t from_args = c.arity;
      if (c.kwargs_rest_idx >= 0 &&
          !(c.kwargs_rest_idx < n_args &&
            args[c.kwargs_rest_idx].tag == TAG_KWREST))
        from_args = c.first_kw_only_idx >= 0 ? c.first_kw_only_idx
                                             : c.kwargs_rest_idx;
      for (int32_t i = 0; i < c.arity; ++i)
        regs[i] = (i < from_args && i < n_args) ? args[i]
                                                : JitValue{TAG_UNFILLED, 0};
      // A chunk that reads the overflow keeps their `+1`s for the Array
      // its ArgsRest instruction builds.
      if (!c.keeps_args)
        for (int64_t i = from_args; i < n_args; ++i)
          _culebra_value_release_impl(static_cast<int8_t>(args[i].tag),
                                      args[i].data);
    }
    // The receiver: a receiver frame's slot takes the +1 (and the frame
    // teardown releases it); every other frame drops it, like the JIT's
    // constructor thunk does with the class object it was called on. An
    // absent receiver (TAG_NO_SELF) reads as nil, the interp's plain-call
    // fallthrough.
    if (c.self_slot >= 0) {
      regs[c.self_slot] = (self_tag == TAG_NO_SELF && !c.self_raw)
                              ? JitValue{TAG_NIL, 0}
                              : JitValue{self_tag, self_data};
    } else {
      _culebra_value_release_impl(self_tag, self_data);
    }
    if (c.fn_slot >= 0) {
      regs[c.fn_slot] = JitValue{TAG_FUNC, reinterpret_cast<int64_t>(cls)};
      _culebra_value_retain_impl(TAG_FUNC, regs[c.fn_slot].data);
    }
  }

  // The frame a resolved call site enters inside the loop, bound and ready:
  // run_resolved's work without its run_frame. `run` is the run of argument
  // registers the callee consumes — the receiver first on a CallM. Null when
  // the call must go through run_frame after all: a debug session keeps its
  // frame stack by run_frame's guard. Out of line, so the loop's own
  // registers are not spent on it.
  [[gnu::noinline]] static VmFrame* enter_inline(
      const VmProgram& p, VmFrame* f, int32_t tgt, const JitValue& callee,
      JitValue self, int32_t ret_reg, int32_t run_base, int32_t n_run,
      int32_t argc, int64_t line, int64_t col) {
    VmStack* vs = f->stack;
    if (!vs) return nullptr;
    assert(call_target_holds(p, callee, tgt));
    const Chunk& c = p.chunks[static_cast<size_t>(tgt)];
    culebra::throw_if_too_many_positionals(
        c.first_kw_only_idx, argc, [&] { return c.kw_only_name(); }, line,
        col);
    const size_t need = frame_block_size(c);
    if (need > VmStack::kSegment) return nullptr;
    const size_t mark_seg = vs->seg, mark_used = vs->used;
    JitValue* block = vm_stack_alloc(*vs, need);
    JitValue* regs = block + kFrameHeader;
    // zero-init == {TAG_NIL, 0}; OwnedMark writes a mark before it is read.
    std::memset(regs, 0, static_cast<size_t>(c.num_slots) * sizeof(JitValue));
    JitValue* run = f->regs + run_base;
    auto* cls = reinterpret_cast<JitClosure*>(callee.data);
    // The record goes up before the binding runs: binding can allocate, and
    // a collect walks the stack record by record.
    auto* nf = new (block) VmFrame{
        .c = &c,
        .regs = regs,
        .marks = reinterpret_cast<int64_t*>(regs + c.num_slots),
        .cls = cls,
        .args = argc ? run + (n_run - argc) : nullptr,
        .n_args = argc,
        .chunk_idx = tgt,
        .ip = c.code.data(),
        .frame_depth = -1,  // "never entered", as run_frame starts a callee
        .parent = f,
        .stack = vs,
        .ret_reg = ret_reg,
        .run_base = run_base,
        .run_n = n_run,
        .mark_seg = mark_seg,
        .mark_used = mark_used};
    try {
      bind_params(c, regs, cls, argc, nf->args, static_cast<int8_t>(self.tag),
                  self.data);
    } catch (...) {
      pop_inline(nf);
      throw;
    }
    return nf;
  }

  // Pop an inline frame, handing the caller what the call left: its result,
  // if it returned, and the argument run nil'd either way. Returns the
  // caller's frame.
  static VmFrame* pop_inline(VmFrame* f) {
    VmFrame* pf = f->parent;
    for (int32_t i = 0; i < f->run_n; ++i)
      pf->regs[f->run_base + i] = JitValue{TAG_NIL, 0};
    f->stack->seg = f->mark_seg;
    f->stack->used = f->mark_used;
    return pf;
  }
  [[gnu::noinline]] static VmFrame* leave_inline(VmFrame* f, JitValue rv) {
    int32_t ret_reg = f->ret_reg;
    VmFrame* pf = pop_inline(f);
    pf->regs[ret_reg] = rv;
    ++pf->ip;  // past the call
    return pf;
  }

  static JitValue run_frame(const VmProgram& p, int32_t chunk_idx,
                            JitClosure* cls, int64_t n_args, JitValue* args,
                            int8_t self_tag = TAG_NO_SELF,
                            int64_t self_data = 0) {
    const Chunk& c = p.chunks[chunk_idx];
    if (c.num_slots > kMaxSlots)
      throw CulebraError("VmError", "--vm: frame too large");
    // Only the frame's live window, and only as much machine stack as it
    // needs. A fixed kMaxSlots array cost 4 KB of C stack per culebra
    // frame whatever the chunk's size, which put the recursion limit out
    // of reach on any shape that nests two frames per level: a `new`
    // recursing through its ctor thunk ran out of an 8 MB stack at ~760
    // levels and took SIGSEGV where the other backends raise
    // RecursionError. The window stays on the machine stack so the
    // conservative collector keeps finding these roots by scanning it; the
    // frames this one's loop enters itself are rooted through the VmStack's
    // hook instead. zero-init == {TAG_NIL, 0}; the executor never reads past
    // num_slots.
    JitValue regs[c.num_slots > 0 ? c.num_slots : 1];
    std::memset(regs, 0, sizeof(JitValue) * static_cast<size_t>(c.num_slots));
    const bool tracking = dbg_state().tracking;
    DbgFrameGuard dbg_frame{tracking, p, c, regs};
    if (chunk_idx != 0)
      bind_params(c, regs, cls, n_args, args, self_tag, self_data);
    // A try handler restores the recursion count to this frame's own level
    // (frames unwound between the throw and the handler never ran their
    // `leave`) — the JIT's try.rec snapshot, taken where its prologue takes
    // it: the RecEnter instruction, once the parameters are bound. Until it
    // runs the frame is uncounted, and the "never entered" sentinel makes
    // every restore below a no-op (a default expression that throws unwinds
    // through a frame that never touched the count).
    int64_t frame_depth = chunk_idx != 0 ? -1
                                         : culebra_runtime_recursion_depth();
    // The frame's owned-stack watermarks, one per open scope depth. Kept
    // out of the register file on purpose — see Op::OwnedMark. Sized from the
    // chunk like the register window above, not from kMaxOwnedDepth: a fixed
    // array charges every frame for the deepest nesting the budget allows,
    // which is what put the register window's recursion limit out of reach
    // before Phase 2 shrank it.
    int64_t marks[c.owned_depths > 0 ? c.owned_depths : 1];
    VmFrame base{.c = &c,
                 .regs = regs,
                 .marks = marks,
                 .cls = cls,
                 .args = args,
                 .n_args = n_args,
                 .chunk_idx = chunk_idx,
                 .ip = c.code.data(),
                 .frame_depth = frame_depth,
                 .parent = nullptr,
                 .stack = tracking ? nullptr : &vm_stack()};
    VmFrame* top = &base;
    // Dispatch, re-entering at a try scope's handler when a throw lands
    // inside one. Classification shares the JIT landingpad's carrier
    // machinery: try_translate materializes a CulebraError as an error
    // Object, a user throw already carries a value, and a foreign exception
    // leaves is_throw=0 and keeps unwinding (as does any throw with no
    // enclosing try). The inline frames above this one unwind here too, top
    // first (unwind_frames), each as run_frame's own catch used to.
    for (;;) {
      try {
        return dispatch(p, top);
      } catch (...) {
        if (!unwind_frames(top, &base)) throw;
      }
    }
  }

  // The throw path across the inline frames: unwind each from `top` down,
  // until a try scope catches (true, with `top` at that frame and its pc at
  // the handler) or `base` — run_frame's own frame — is unwound too (false,
  // and the caller rethrows). Each frame below `base` is popped as it goes.
  //
  // An unwind can throw in its own right — a defer throwing while its scope
  // unwinds — and that exception replaces the one in flight for the frames
  // below, which the nesting of run_frame's catches used to give for free.
  // The recursion from inside the handler is the same nesting: the frames
  // below unwind with the replacement as the exception being handled, and a
  // rethrow past `base` carries it out.
  static bool unwind_frames(VmFrame*& top, VmFrame* base) {
    for (;;) {
      VmFrame* f = top;
      try {
        if (unwind(*f)) return true;
      } catch (...) {
        if (f == base) throw;
        top = pop_inline(f);
        if (unwind_frames(top, base)) return true;
        // Nothing below caught it: the rethrow belongs in this handler, where
        // the replacement is the exception being handled — the caller's own
        // `throw;` would re-raise the one it replaced.
        throw;
      }
      if (f == base) return false;
      top = pop_inline(f);
    }
  }

  // The throw path: the interpreter's scope-by-scope teardown, which the JIT
  // emits as a chain of cleanup pads and the lowering mirrors block for
  // block. The in-flight temporaries of the throwing expression die first,
  // then each enclosing scope runs its pending defers and releases its own
  // bindings, innermost outward — so a `defer` and the `drop`s of the scope
  // it guards interleave the way they do on the other two backends. Returns
  // true when a try scope caught it (the frame's `ip` then sits at its
  // handler); otherwise the frame is uncounted and the caller re-raises.
  static bool unwind(VmFrame& f) {
    const Chunk& c = *f.c;
    JitValue* regs = f.regs;
    const size_t pc = static_cast<size_t>(f.ip - c.code.data());
    const int32_t chunk_idx = f.chunk_idx;
    const int64_t frame_depth = f.frame_depth;
    const int64_t* marks = f.marks;
    // Restore this frame's depth before any of it runs: the unwound callees
    // never ran their `leave`, and the defers (and any `drop` the releases
    // fire) must count from here. Every restore ignores the "never entered"
    // sentinel.
    culebra_runtime_recursion_restore(frame_depth);
    // A temporary is never a cell in its own generation, so it always takes
    // the plain release — and nils its slot, which is what makes the range
    // release below safe on an index a later generation turned into a cell.
    auto temps = chunk_temps_at(c, pc);
    int32_t floor = chunk_temp_floor(c, pc);
    for (size_t i = temps.size(); i > 0; --i)
      if (temps[i - 1] >= floor)
        release_slot(c, regs, temps[i - 1], /*as_cell=*/false);
    // A defer that throws replaces the exception in flight, and the unwind
    // goes on from that scope outward with the replacement: the scope's
    // bindings still release, the enclosing scopes still run their defers,
    // and an enclosing try scope of this frame may catch it (the carrier
    // already holds it — defer_run_to saw to that). Not the try whose own
    // body's defer it was: those run outside their catch's reach, as they do
    // when the body ends normally. The JIT's pads swap the exception they
    // carry at the same point.
    std::exception_ptr replaced;
    for (int32_t k = chunk_innermost_cleanup(c, pc); k >= 0;) {
      const auto& cu = c.cleanups[static_cast<size_t>(k)];
      bool frame = cu.parent < 0;
      // Read before the releases below, which nil the slot.
      int64_t site = frame && cu.site_slot >= 0 ? regs[cu.site_slot].data : 0;
      // The tag check is belt-and-braces: a scope's DeferMark runs before
      // any instruction its range covers.
      bool own_defer_threw = false;
      if (cu.defer_mark_slot >= 0 &&
          regs[cu.defer_mark_slot].tag == TAG_LONG) {
        try {
          culebra_runtime_defer_run_to(regs[cu.defer_mark_slot].data);
        } catch (...) {
          // thrown value: it replaces the one in flight, as any throw out of
          // a defer does, and goes on from here as it is.
          replaced = std::current_exception();
          own_defer_threw = true;
        }
      }
      bool hush = frame && c.suppress_frame_drop;
      if (hush) culebra_runtime_set_drop_suppressed(1);
      for (int32_t s : chunk_release_order(c, cu.slot_lo, cu.slot_hi)) {
        // A for-in's own step closes its iterator here: the rungs above have
        // already released the element, and this one releases the iterator
        // itself. The dispose is swallowed — an exception is in flight.
        if (cu.dispose_base >= 0 && s == cu.dispose_base + kForIter)
          for_dispose(regs + cu.dispose_base, /*swallow=*/true, 0, 0);
        release_slot(c, regs, s, chunk_slot_is_cell(c, s, cu.cells_before));
      }
      if (hush) culebra_runtime_set_drop_suppressed(0);
      // The frame's own step resolves the owned region once, after its
      // releases — the JIT resolves at its frame cleanup pad and nowhere
      // else on the throw path, so an inner scope's escaped resources wait
      // for the frame here too. Suppressed at program exit.
      if (frame && !hush && c.owned_frame_depth >= 0)
        culebra_runtime_owned_scope_exit(marks[c.owned_frame_depth]);
      // The library-frame step; a replacement goes on as a defer's does.
      if (site != 0) {
        try {
          culebra_runtime_reanchor(site);
        } catch (...) {
          // thrown value: kept and carried on, as the defer's is above.
          replaced = std::current_exception();
        }
      }
      if (cu.handler != Chunk::kNoHandler && !own_defer_threw) {
        culebra_runtime_try_translate();
        if (culebra_runtime_get_is_throw()) {
          culebra_runtime_clear_is_throw();
          regs[cu.caught_slot] = JitValue{culebra_runtime_get_thrown_tag(),
                                          culebra_runtime_get_thrown_data()};
          f.ip = c.code.data() + cu.handler;
          return true;
        }
        // Foreign: keep unwinding, the enclosing scopes' cleanup included.
      }
      k = cu.parent;
    }
    // Uncount the frame on the way out (chunk 0 is the program itself).
    if (chunk_idx != 0) culebra_runtime_recursion_restore(frame_depth - 1);
    if (replaced) std::rethrow_exception(replaced);
    return false;
  }

  // One slot's release, with the caller deciding cell or plain the way the
  // compiled ladders do (per generation — see Chunk::slot_cell_rank).
  // Release is destructive and nil-safe, so a slot an inner step already
  // emptied costs one no-op.
  static void release_slot(const Chunk& c, JitValue* regs, int32_t s,
                           bool as_cell) {
    if (s < 0 || s >= c.num_slots) return;
    if (as_cell)
      culebra_runtime_cell_release(reinterpret_cast<JitCell*>(regs[s].data));
    else if (_is_refcounted_value(regs[s]))
      _culebra_value_release_impl(static_cast<int8_t>(regs[s].tag),
                                    regs[s].data);
    regs[s] = JitValue{TAG_NIL, 0};
  }

  // --- for-in (the ForSlot cursor) --------------------------------------
  // `cur` points at the run's base, so the three below read the same layout
  // the compiler laid out and the lowering re-emits — each mirrors one of
  // the JIT's for-in emitters, over the same runtime helpers.

  // The tag dispatch: pick the cursor that walks this iterable and fill it.
  // The JIT twin is emit_for_open_dispatch.
  static void for_open(JitValue* cur, int64_t line, int64_t col) {
    cur[kForDisposed] = JitValue{TAG_LONG, 0};  // re-entry: a fresh walk
    JitValue it = cur[kForIterable];
    auto proto_open = [&](JitValue src) {
      // The slot owns what the protocol derives from, so the `iter()` frame
      // gets its own `+1` for `self` and the two refs die with two slots.
      cur[kForSrc] = src;
      JitValue iter = culebra_runtime_for_call_iter(static_cast<int8_t>(src.tag),
                                                    src.data, line, col);
      JitClosure* has_next = nullptr;
      JitClosure* next = nullptr;
      {
        // The open validates before the slot takes the iterator over, so a
        // broken one is released here rather than left to the ladder.
        JitUnwindRelease guard{iter};
        culebra_runtime_iter_protocol_open(static_cast<int8_t>(iter.tag),
                                           iter.data, line, col, &has_next,
                                           &next);
      }
      cur[kForIter] = iter;
      // The open's two +1s: the run's ladder releases them with the rest.
      cur[kForHasNext] = {TAG_FUNC, reinterpret_cast<int64_t>(has_next)};
      cur[kForNext] = {TAG_FUNC, reinterpret_cast<int64_t>(next)};
      cur[kForKind] = {TAG_LONG, FOR_PROTO};
    };
    auto open_counted = [&](int64_t ptr, int64_t count, int64_t kind) {
      cur[kForPtr] = {TAG_LONG, ptr};
      cur[kForCount] = {TAG_LONG, count};
      cur[kForPos] = {TAG_LONG, 0};
      cur[kForKind] = {TAG_LONG, kind};
    };
    switch (it.tag) {
      case TAG_ARRAY:
      case TAG_TUPLE: {
        auto* arr = reinterpret_cast<JitArray*>(it.data);
        open_counted(it.data, culebra_runtime_array_size(arr), FOR_ARRAY);
        return;
      }
      case TAG_SET: {
        // A Set walks a temporary Array of its members; the slot owns it.
        auto* members = culebra_runtime_set_to_array(
            reinterpret_cast<JitSet*>(it.data));
        cur[kForSetArr] = {TAG_ARRAY, reinterpret_cast<int64_t>(members)};
        open_counted(reinterpret_cast<int64_t>(members),
                     culebra_runtime_array_size(members), FOR_ARRAY);
        return;
      }
      case TAG_STRING:
      case TAG_STRINGVIEW: {
        auto* bytes = culebra_runtime_strlike_to_cstr(
            static_cast<int8_t>(it.tag), it.data);
        open_counted(reinterpret_cast<int64_t>(bytes),
                     culebra_runtime_str_size(bytes), FOR_STRING);
        return;
      }
      case TAG_OBJECT: {
        // A Range walks its own iterator, a value carrying `iter` drives
        // itself, and anything else takes the built-in key iterator — three
        // of the JIT's object arms, converging on one protocol open.
        if (culebra_runtime_is_range(static_cast<int8_t>(it.tag), it.data)) {
          auto* ri = culebra_runtime_range_iter(it.data, line, col);
          proto_open({TAG_OBJECT, reinterpret_cast<int64_t>(ri)});
          return;
        }
        auto* obj = reinterpret_cast<JitObject*>(it.data);
        // A Shared view is walked by position; the slot owns what the cursor
        // reads through.
        if (auto* walk = culebra_runtime_shared_for_open(obj, line, col)) {
          cur[kForSrc] = {TAG_OBJECT, reinterpret_cast<int64_t>(walk)};
          open_counted(reinterpret_cast<int64_t>(walk), 0, FOR_SHARED);
          return;
        }
        if (culebra_runtime_has_iter_method(obj)) {
          _culebra_value_retain_impl(static_cast<int8_t>(it.tag), it.data);
          proto_open(it);
          return;
        }
        auto* keys = culebra_runtime_object_iter(obj, line, col);
        proto_open({TAG_OBJECT, reinterpret_cast<int64_t>(keys)});
        return;
      }
      default:
        culebra_runtime_type_error_typed(
            line, col, "Array, Tuple, Set, Object, or String",
            static_cast<int8_t>(it.tag));
    }
  }

  // One step. True with the element's `+1` parked in kForElem, false when
  // the walk is over (emit_for_advance_{array,protocol,string,shared}).
  static bool for_next(JitValue* cur) {
    int8_t tag = TAG_NIL;
    int64_t data = 0;
    switch (cur[kForKind].data) {
      case FOR_ARRAY: {
        // Re-read the size rather than trust the opening count: the body may
        // shrink the receiver, and the walk ends where the live array does.
        auto* arr = reinterpret_cast<JitArray*>(cur[kForPtr].data);
        int64_t i = cur[kForPos].data;
        if (i >= culebra_runtime_array_size(arr)) return false;
        cur[kForPos].data = i + 1;
        culebra_runtime_array_get(arr, i, &tag, &data, 0, 0);
        // Read straight out of the container: the slot wants its own +1.
        _culebra_value_retain_impl(tag, data);
        break;
      }
      case FOR_STRING: {
        auto* bytes = reinterpret_cast<const char*>(cur[kForPtr].data);
        int64_t off = cur[kForPos].data;
        int64_t n = culebra_runtime_utf8_scalar_len(bytes, off,
                                                    cur[kForCount].data);
        if (n == 0) return false;
        cur[kForPos].data = off + n;
        // A 1-scalar view into the source buffer, as `s.iter()` yields.
        data = reinterpret_cast<int64_t>(
            culebra_runtime_str_scalar_view(bytes, off, n));
        tag = TAG_STRINGVIEW;
        _culebra_value_retain_impl(tag, data);
        break;
      }
      case FOR_SHARED: {
        // The step hands the element over at +1.
        int64_t i = cur[kForPos].data;
        if (!culebra_runtime_shared_for_next(
                reinterpret_cast<JitObject*>(cur[kForPtr].data), i, &tag,
                &data))
          return false;
        cur[kForPos].data = i + 1;
        break;
      }
      default: {
        // iter_advance transfers the step value's +1 already.
        if (!culebra_runtime_iter_advance(
                reinterpret_cast<JitClosure*>(cur[kForHasNext].data),
                reinterpret_cast<JitClosure*>(cur[kForNext].data),
                static_cast<int8_t>(cur[kForIter].tag), cur[kForIter].data,
                &tag, &data))
          return false;
        break;
      }
    }
    cur[kForElem] = JitValue{tag, data};
    return true;
  }

  // Close the iterator if it carries `dispose`, once. The slot keeps its own
  // ref throughout — the ladder that runs this frees it a rung later — so a
  // throwing dispose strands nothing (emit_iter_dispose_if_active).
  static void for_dispose(JitValue* cur, bool swallow, int64_t line,
                          int64_t col) {
    if (cur[kForDisposed].data) return;
    cur[kForDisposed] = JitValue{TAG_LONG, 1};
    JitValue iter = cur[kForIter];
    culebra_runtime_for_dispose(static_cast<int8_t>(iter.tag), iter.data,
                                swallow, line, col);
  }

  // The call site, with this call's per-argument positions when it has any
  // — one runtime entry publishes both, and set_call_site alone (which
  // resets the count) is what an argument-less call wants.
  // Whether an Object receiver reaches the builtin tables at all. A view
  // (Shared / packed / fixed-array) answers from what it wraps, so it misses
  // the table rather than taking its diagnostic. A namespace is NOT excluded:
  // the dict builtins are the one family it does resolve (`Math.size()` is
  // 24), and every other name is absent from the table anyway, so it reaches
  // its own AttributeError through the property read that follows.
  static bool object_takes_builtin_table(JitObject* o) {
    return culebra_runtime_nc_receiver_kind(reinterpret_cast<int64_t>(o)) == 0;
  }

  // The owned stack, read the way compiled code reads it: through the
  // thread state's cached pointer, not the Runtime's own lookup.
  static JitOwnedStack& owned_hot() {
    return *culebra_runtime_thread_state()->owned;
  }
  static int64_t owned_next_id() {
    return static_cast<int64_t>(owned_hot().next_id);
  }

  static void publish_call_site(const Chunk& c, size_t pc, int64_t line,
                                int64_t col) {
    if (const auto* ap = chunk_argpos_at(c, pc))
      culebra_runtime_set_call_positions(
          line, col, static_cast<int64_t>(ap->size()), ap->data());
    else
      culebra_runtime_set_call_site(line, col);
  }

  // The closure a dynamic call runs, in the JIT's order (emit_invoke): the
  // value itself when it is a Function, else the two cold probes — a
  // callable instance's `__call__`, then a class object's `new` — and the
  // TypeError a missing method has always raised when neither answers.
  // `member` is the name a method call read `callee` by and `recv` what it
  // read it from (null for a plain call): what a missing method is told with.
  // The `__call__` probe answers through `keep`, which holds it for the call
  // unless it is the class's own: the instance's own slot, or a trait's
  // default table, can let it go under the call (vm.md §5.3). A class
  // object's `new` is borrowed: `K.remove('new')` inside it frees it under
  // the call, but a constructor has read what it captured into its own
  // registers before its body runs (tests/test_borrowed_methods.cul).
  static JitValue probe_callee(const JitValue& callee, JitHeldMethod& keep,
                               int64_t line, int64_t col,
                               const char* member = nullptr,
                               const JitValue* recv = nullptr) {
    if (callee.tag == TAG_FUNC) return callee;
    auto tag = static_cast<int8_t>(callee.tag);
    // At the call's position: an ambiguous `__call__` raises here.
    keep = _jit_at_pos(line, col,
                       [&] { return _culebra_call_operator(tag, callee.data); });
    JitValue target =
        keep ? JitValue{TAG_FUNC, reinterpret_cast<int64_t>(keep.get())}
             : culebra_runtime_class_new_method(tag, callee.data);
    if (target.tag != TAG_FUNC) {
      if (recv)
        culebra_runtime_method_not_callable(
            line, col, tag, member, static_cast<int8_t>(recv->tag),
            recv->data);
      culebra_runtime_type_error_typed(line, col, "Function", tag);
    }
    return target;
  }

  // On a probe arm the called value becomes the receiver: its +1 is minted
  // here, and the receiver the call started with (`self_reg`, when the call
  // has one) is released and nil'd, so the frame's release ladder does not
  // free it a second time. A call with a keyword-only guard runs it first,
  // so the guard's throw strands no minted +1.
  static void adopt_callee_as_self(const JitValue& callee, JitValue* self_reg,
                                   JitValue& self) {
    if (callee.tag == TAG_FUNC) return;
    _culebra_value_retain_impl(static_cast<int8_t>(callee.tag), callee.data);
    if (self_reg) {
      _culebra_value_release_impl(static_cast<int8_t>(self_reg->tag),
                                  self_reg->data);
      *self_reg = JitValue{TAG_NIL, 0};
    }
    self = callee;
  }

  // The closure a positional call runs, with the keyword-only guard between
  // finding it and handing the receiver over.
  static JitValue dynamic_callee(const JitValue& callee, JitHeldMethod& keep,
                                 JitValue* self_reg, JitValue& self,
                                 int64_t argc, int64_t line, int64_t col,
                                 const char* member = nullptr) {
    JitValue target = probe_callee(callee, keep, line, col, member,
                                   member ? self_reg : nullptr);
    culebra_runtime_check_pos_count_cls(
        reinterpret_cast<JitClosure*>(target.data), argc, line, col);
    adopt_callee_as_self(callee, self_reg, self);
    return target;
  }

  // Run what dynamic_callee found. A target the frame's registers hold is
  // called rooted; one only `keep` holds sits in no register, so the wasm
  // collector must not run beneath it (rt_value.inc.h).
  static JitValue invoke_dynamic(const JitValue& target,
                                 const JitHeldMethod& keep, JitValue self,
                                 int64_t n, JitValue* args) {
    auto* fn = reinterpret_cast<JitClosure*>(target.data);
    return keep.holds() ? _jit_invoke(fn, self, n, args)
                        : _jit_invoke_rooted(fn, self, n, args);
  }

  // What a borrowed callee stands on, checked where the assert lanes run it
  // (`just test-assert`, CI's linux-assert): the cell the call read through
  // still holds the same value once the call is over — the throw path
  // included. That is the whole claim borrowed_call_head makes; a cell that
  // could be written under its own call would leave the frame running on a
  // closure nothing holds, so it is worth a lane rather than a comment.
  // Release builds keep an empty destructor and the members fall away.
  struct BorrowWitness {
    const JitValue* at;
    JitValue entry;
    explicit BorrowWitness(const JitValue* at)
        : at(at), entry(at ? *at : JitValue{TAG_NIL, 0}) {}
    ~BorrowWitness() {
      assert(!at || (at->tag == entry.tag && at->data == entry.data));
    }
  };

  // The frame a resolved call site enters (Chunk::call_targets): the
  // Function gate and the keyword-only guard both have static answers and
  // the chunk to run is known, so neither the cold probes nor the closure's
  // own fn_ptr is consulted. `run` is the receiver-and-arguments run the
  // callee consumes, nil'd on every exit as the dynamic arms do.
  static JitValue run_resolved(const VmProgram& p, int32_t tgt,
                               const JitValue& callee, JitValue self,
                               JitValue* run, int32_t n_run, int32_t argc,
                               int64_t line, int64_t col) {
    assert(call_target_holds(p, callee, tgt));
    const Chunk& tc = p.chunks[static_cast<size_t>(tgt)];
    culebra::throw_if_too_many_positionals(
        tc.first_kw_only_idx, argc, [&] { return tc.kw_only_name(); }, line,
        col);
    struct Drain {
      JitValue* run;
      int32_t n;
      ~Drain() {
        for (int32_t i = 0; i < n; ++i) run[i] = JitValue{TAG_NIL, 0};
      }
    } drain{run, n_run};
    return run_frame(p, tgt, reinterpret_cast<JitClosure*>(callee.data), argc,
                     argc ? run + (n_run - argc) : nullptr,
                     static_cast<int8_t>(self.tag), self.data);
  }

  // Which closure a Reach::Mono site enters: the dispatcher's monomorphic
  // body, since a dispatcher's own captures are not the ones the body's
  // frame reads. Nil where that shortcut is gone — or, at a gated site
  // (Reach::MonoGated), where its gate refuses these arguments — and the
  // site then takes the dynamic arm and its DispatchError.
  static JitValue mono_callee(const JitValue& callee, bool gated,
                              const JitValue* args, int32_t argc) {
    auto* dispatcher = reinterpret_cast<JitClosure*>(callee.data);
    auto* body = _jit_dispatcher_mono_body(dispatcher);
    if (body && gated && !culebra_runtime_mono_admits(dispatcher, argc, args))
      body = nullptr;
    return body ? JitValue{TAG_FUNC, reinterpret_cast<int64_t>(body)}
                : JitValue{TAG_NIL, 0};
  }

  // The closure a resolved site enters, and whether its shape's one run-time
  // question — if it has one — came out yes. A `no` sends the site down the
  // dynamic arm it would have taken all along. Both Call and CallM ask here,
  // so a shape is never handled by one and ignored by the other.
  // `args` are the positional arguments, which only a gated site reads.
  static bool resolved_entry(const VmProgram& p, Chunk::CallTarget tgt,
                             const JitValue& callee, const JitValue* args,
                             int32_t argc, JitValue& entered) {
    entered = callee;
    switch (tgt.reach) {
      case Chunk::Reach::Direct:
        return true;
      case Chunk::Reach::Mono:
      case Chunk::Reach::MonoGated:
        entered = mono_callee(callee, tgt.reach == Chunk::Reach::MonoGated,
                              args, argc);
        return entered.tag == TAG_FUNC;
      case Chunk::Reach::Guarded:
        return call_target_holds(p, callee, tgt.chunk);
    }
    return false;
  }

  // Is the closure a resolved site was handed the chunk the compiler named?
  // A resolved site does not ask at run time — the analysis has no fallback
  // — so this is what the assert lane checks, over the same sweep every
  // other build runs (`just test-assert`, and CI's linux-assert job).
  static bool call_target_holds(const VmProgram& p, const JitValue& callee,
                                int32_t tgt) {
    if (callee.tag != TAG_FUNC) return false;
    const auto* d = closure_desc(reinterpret_cast<JitClosure*>(callee.data));
    return d && d->prog == &p && d->chunk == tgt;
  }

  // The dispatch loop proper: runs until the frame it was entered at
  // returns, or unwinds with each frame's `ip` at its faulting instruction
  // (run_frame's catch consults them). `top` follows the inline frames.
  static JitValue dispatch(const VmProgram& p, VmFrame*& top) {
    // Numeric conversions via the runtime's own bit-punning helpers; both
    // call sites guard with both_num, so coerce_num's throw arm is dead.
    auto as_double = [](const JitValue& v) {
      return _culebra_coerce_num(static_cast<int8_t>(v.tag), v.data);
    };
    auto from_double = [](double d) {
      return JitValue{TAG_FLOAT, _culebra_double_to_bits(d)};
    };
    auto both_long = [](const JitValue& l, const JitValue& r) {
      return l.tag == TAG_LONG && r.tag == TAG_LONG;
    };
    auto both_num = [](const JitValue& l, const JitValue& r) {
      return (l.tag == TAG_LONG || l.tag == TAG_FLOAT) &&
             (r.tag == TAG_LONG || r.tag == TAG_FLOAT);
    };
    // Comparison's fast arm: the pairs a promotion answers exactly, asked
    // through the runtime's own predicate so the JIT's arm cannot drift.
    auto promotion_exact = [](const JitValue& l, const JitValue& r) {
      return _culebra_promotion_exact(static_cast<int8_t>(l.tag), l.data,
                                      static_cast<int8_t>(r.tag), r.data);
    };

    // The safepoint poll below runs per instruction, so resolve the heap
    // once: the Heap lives in the Runtime's substate for this frame's whole
    // execution (RuntimeScope restores any nested switch before control
    // returns here), and hoisting skips the thread-local + lazy-init chain
    // the opaque calls in the loop would otherwise force per iteration.
    [[maybe_unused]] gc::Heap* sp_heap = nullptr;
    if constexpr (gc::kDeferToSafepoint) sp_heap = &_gc_heap();
    // Replicated dispatch: an indirect jump at the end of every arm,
    // instead of the one site a switch shares. The shared site sees every
    // opcode the program runs and learns none of them; a per-arm site sees
    // what follows THAT opcode, which is often one thing.
    //
    // `kLabels` is indexed by the opcode, so its ORDER is the Op enum's. The
    // static_assert below catches an opcode added without a row; nothing in
    // the language catches a row in the wrong place (a label address is not
    // a constant expression, so the table cannot name its own indices), and
    // a permuted row runs the wrong instruction rather than printing a wrong
    // name the way kNames would. tools/checks/check_vm_dispatch_table.sh is
    // what holds the order, against kNames as the one written-out ordering.
    //
    // Each arm is a `do { } while (0)`, which is what keeps the conversion
    // a rename: an arm's own `break` still leaves it, a nested loop's still
    // binds to the loop, and leaving is an ordinary scope exit that runs
    // the destructors of whatever the arm built. A computed goto out of a
    // live scope skips those.
    static void* const kLabels[] = {
        &&L_LoadConst, &&L_Move, &&L_Take, &&L_Release, &&L_Neg,
        &&L_Not, &&L_Add, &&L_Sub, &&L_Mul, &&L_Div, &&L_Mod, &&L_Pow,
        &&L_JumpIfSame, &&L_MatMul, &&L_BitAnd, &&L_BitOr, &&L_BitXor,
        &&L_Shl, &&L_Shr, &&L_BitNot, &&L_Eq, &&L_Ne, &&L_Lt, &&L_Le, &&L_Gt,
        &&L_Ge, &&L_ArrayNew, &&L_ArrayAppend, &&L_ArrayPush, &&L_ArrayExtend,
        &&L_ArrayResize, &&L_TupleNew, &&L_TuplePush,
        &&L_ObjectNew, &&L_ObjectNewShaped, &&L_ObjectSet, &&L_SlotInit,
        &&L_ObjectSetAny, &&L_ObjectMerge, &&L_ModReg, &&L_ModGet,
        &&L_RangeNew, &&L_ChkLong, &&L_ChkNum, &&L_NilChk, &&L_Index,
        &&L_IndexWr,
        &&L_IndexCo, &&L_IndexSet, &&L_PropSet, &&L_PropWr, &&L_PropCo,
        &&L_NsWrChk, &&L_PropVal, &&L_BareMethChk, &&L_MethGate, &&L_ChkParam,
        &&L_CallRecv, &&L_CbType, &&L_ArityChk, &&L_BMeth, &&L_PropRaw,
        &&L_HasProp, &&L_UfcsTakes, &&L_Drop, &&L_DropChk, &&L_ClsParamsChk,
        &&L_ClsParamsWalk,
        &&L_SeqChk, &&L_SeqGet, &&L_SeqRest, &&L_ObjGet, &&L_ObjPlain, &&L_ObjRest, &&L_DestrErr,
        &&L_Jump, &&L_JumpIfFalse, &&L_JumpIfTrue, &&L_JumpIfNotNil,
        &&L_JumpIfNil, &&L_JumpIfTag, &&L_MakeClosure, &&L_Call, &&L_CallM,
        &&L_CallKw, &&L_RaiseErr, &&L_Ret, &&L_CellNew, &&L_CellGet,
        &&L_CellSet, &&L_CellRelease, &&L_BindCapture, &&L_ImmutErr,
        &&L_UnboundErr, &&L_MultifnReg, &&L_MfSelf, &&L_ClsSelf, &&L_WkErr,
        &&L_ClassMeta, &&L_DeriveFn, &&L_RegPack, &&L_EnumVariant,
        &&L_TypeMatch, &&L_DeclMatch, &&L_ClassObj, &&L_BindStatic,
        &&L_MakeInst,
        &&L_ValueBox, &&L_PropPeek, &&L_ValueUnbox, &&L_ValueStore,
        &&L_FieldsInit, &&L_FieldInit, &&L_SelfMerge,
        &&L_TraitReset, &&L_TraitDefault, &&L_TraitReg, &&L_PosSnap,
        &&L_ChkTypeAt, &&L_ChkArg, &&L_ArgTag, &&L_JumpIfFilled, &&L_ArgsRest,
        &&L_KwRest, &&L_RecEnter, &&L_RecLeave, &&L_NsGet, &&L_SetOpPos,
        &&L_BoundPos, &&L_Disp, &&L_Fmt, &&L_StrCat, &&L_Throw, &&L_Rethrow,
        &&L_CaughtPos, &&L_DeferMark,
        &&L_DeferPush, &&L_DeferRunTo, &&L_ForOpen, &&L_ForNext,
        &&L_ForDispose, &&L_ForPrep, &&L_ForLoop, &&L_Println, &&L_ToFloat,
        &&L_NsCall, &&L_Safepoint, &&L_DropSuppress, &&L_BArity,
        &&L_LazyNsReg, &&L_FnHandle, &&L_OwnedMark, &&L_OwnedExit,
        &&L_ReplCell, &&L_ReplBind, &&L_DbgStmt, &&L_Halt, &&L_MoveRetain,
        &&L_ReleaseMany, &&L_GenStart, &&L_Yield,
    };
    static_assert(std::size(kLabels) == static_cast<size_t>(Op::Yield) + 1);
    // The wasm safepoint rides the dispatch, which is the only place a
    // deferred collect runs (rt_gc.h kDeferToSafepoint). Between
    // instructions every live value of every frame sits in a register
    // window the collector sees — on the linear-memory stack, or on the
    // VmStack its roots hook walks — unless a helper frame that may hold
    // sole references is suspended below us, which safepoint_collect
    // checks. Folds away on native builds.
    VmFrame* f = top;
    // The loop runs on `ip` alone and stores it into the frame at every
    // dispatch for the unwinder — never reading it back, which is what put
    // a load, an add and a store on each instruction's critical path when
    // the unwinder's pc was the loop's own. A handler covering the loop
    // would need no store, but it gives every call site in the loop a
    // landing pad, and the personality routine's walk over that table
    // doubled the cost of a throw through five frames. An arm that moves
    // `ip` and may still throw stores it again (DbgStmt).
    //
    // GCC spills `ip` in a function this size unless told otherwise, and
    // the reload then sits right behind every indirect jump: +17% on a
    // loop of seven instructions. rbx is callee-saved on both x86-64 ABIs.
    // clang accepts the pin and ignores it.
#if defined(__x86_64__) && defined(__GNUC__)
    register const Insn* ip asm("rbx") = nullptr;
#else
    const Insn* ip = nullptr;
#endif
#define VM_NEXT()                                                          \
  do {                                                                     \
    if constexpr (gc::kDeferToSafepoint) {                                 \
      if (sp_heap->safepoint_pending()) sp_heap->safepoint_collect();      \
    }                                                                      \
    f->ip = ip;                                                            \
    goto* kLabels[static_cast<size_t>(ip->op)];                            \
  } while (0)
    // A frame switch comes back here, which binds the frame's chunk anew —
    // the arms read it as `c` whichever frame they run for.
  reenter:
    {
    const Chunk& c = *f->c;
    const Insn* code = c.code.data();
    JitValue* regs = f->regs;
#define VM_PC (static_cast<size_t>(ip - code))
    // Borrow-contract helpers throughout the dispatch (the `_borrow` twins):
    // operands stay owned by the frame's registers on every path, so a try
    // handler's release ladder is the one releaser after a throw.
    auto to_bool = [&](const JitValue& v, size_t at) {
      if (v.tag == TAG_BOOL) return v.data != 0;
      auto [line, col] = chunk_pos_at(c, at);
      return culebra_runtime_to_bool_borrow(static_cast<int8_t>(v.tag),
                                            v.data, line, col);
    };
    ip = f->ip;
    VM_NEXT();
      L_LoadConst:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = c.consts[in.b];
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Move:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = regs[in.b];
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MoveRetain:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = regs[in.b];
          if (_is_refcounted_value(regs[in.a]))
            _culebra_value_retain_impl(static_cast<int8_t>(regs[in.a].tag),
                                         regs[in.a].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Take:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = regs[in.b];
          regs[in.b] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Release:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (_is_refcounted_value(regs[in.a]))
            _culebra_value_release_impl(static_cast<int8_t>(regs[in.a].tag),
                                          regs[in.a].data);
          regs[in.a] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ReleaseMany:  // a whole ladder, fused by the shape pass
        do {
          [[maybe_unused]] const Insn& in = *ip;
          for (int32_t sl : chunk_release_run(c, in)) {
            JitValue& v = regs[sl];
            if (_is_refcounted_value(v))
              _culebra_value_release_impl(static_cast<int8_t>(v.tag), v.data);
            v = JitValue{TAG_NIL, 0};
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Neg:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.b];
          if (v.tag == TAG_LONG) {
            regs[in.a] = JitValue{
                TAG_LONG, static_cast<int64_t>(
                              0 - static_cast<uint64_t>(v.data))};
          } else {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            regs[in.a] = culebra_runtime_num_neg_borrow(
                static_cast<int8_t>(v.tag), v.data, line, col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Not:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{TAG_BOOL, !to_bool(regs[in.b], VM_PC)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Add:
      L_Sub:
      L_Mul:
      L_Div:
      L_Mod:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& l = regs[in.b];
          const JitValue& r = regs[in.c];
          JitValue out;
          if (both_long(l, r)) {
            auto lu = static_cast<uint64_t>(l.data);
            auto ru = static_cast<uint64_t>(r.data);
            switch (in.op) {
              case Op::Add: out = {TAG_LONG, static_cast<int64_t>(lu + ru)}; break;
              case Op::Sub: out = {TAG_LONG, static_cast<int64_t>(lu - ru)}; break;
              case Op::Mul: out = {TAG_LONG, static_cast<int64_t>(lu * ru)}; break;
              case Op::Div:
              case Op::Mod: {
                if (r.data == 0) {
                  auto [line, col] = chunk_pos_at(c, VM_PC);
                  culebra_runtime_div_zero(line, col);
                }
                // MIN / -1 wraps like the rest of Long arithmetic
                // (language.md: "Overflow wraps") instead of trapping in
                // hardware -- the one quotient sdiv cannot produce.
                if (r.data == -1 && l.data == INT64_MIN) {
                  out = {TAG_LONG, in.op == Op::Div ? INT64_MIN : 0};
                  break;
                }
                out = {TAG_LONG, in.op == Op::Div ? l.data / r.data
                                                  : l.data % r.data};
                break;
              }
              default: __builtin_unreachable();
            }
          } else if (both_num(l, r)) {
            double ld = as_double(l), rd = as_double(r);
            switch (in.op) {
              case Op::Add: out = from_double(ld + rd); break;
              case Op::Sub: out = from_double(ld - rd); break;
              case Op::Mul: out = from_double(ld * rd); break;
              case Op::Div:
              case Op::Mod: {
                if (rd == 0.0) {
                  auto [line, col] = chunk_pos_at(c, VM_PC);
                  culebra_runtime_div_zero(line, col);
                }
                out = from_double(in.op == Op::Div ? ld / rd
                                                   : std::fmod(ld, rd));
                break;
              }
              default: __builtin_unreachable();
            }
          } else {
            // d=1 (a compound step) picks the in-place twin: a Tensor lhs
            // mutates its buffer and returns itself (+1), the interp's
            // try_tensor_inplace. Mod has no in-place form.
            auto [line, col] = chunk_pos_at(c, VM_PC);
            auto lt = static_cast<int8_t>(l.tag);
            auto rt = static_cast<int8_t>(r.tag);
            switch (in.op) {
              case Op::Add:
                out = in.d ? culebra_runtime_num_inplace_add_borrow(
                                 lt, l.data, rt, r.data, line, col)
                           : culebra_runtime_num_add_borrow(lt, l.data, rt,
                                                            r.data, line, col);
                break;
              case Op::Sub:
                out = in.d ? culebra_runtime_num_inplace_sub_borrow(
                                 lt, l.data, rt, r.data, line, col)
                           : culebra_runtime_num_sub_borrow(lt, l.data, rt,
                                                            r.data, line, col);
                break;
              case Op::Mul:
                out = in.d ? culebra_runtime_num_inplace_mul_borrow(
                                 lt, l.data, rt, r.data, line, col)
                           : culebra_runtime_num_mul_borrow(lt, l.data, rt,
                                                            r.data, line, col);
                break;
              case Op::Div:
                out = in.d ? culebra_runtime_num_inplace_div_borrow(
                                 lt, l.data, rt, r.data, line, col)
                           : culebra_runtime_num_div_borrow(lt, l.data, rt,
                                                            r.data, line, col);
                break;
              case Op::Mod:
                out = culebra_runtime_num_mod_borrow(lt, l.data, rt, r.data,
                                                     line, col);
                break;
              default: __builtin_unreachable();
            }
          }
          regs[in.a] = out;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Pow:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& l = regs[in.b];
          const JitValue& r = regs[in.c];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          auto lt = static_cast<int8_t>(l.tag);
          auto rt = static_cast<int8_t>(r.tag);
          regs[in.a] =
              in.d ? culebra_runtime_num_inplace_pow_borrow(lt, l.data, rt,
                                                            r.data, line, col)
                   : culebra_runtime_num_pow_borrow(lt, l.data, rt, r.data,
                                                    line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfSame:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& cur = regs[in.a];
          if (cur.tag == TAG_TENSOR && cur.data == regs[in.c].data)
            ip = code + static_cast<size_t>(in.b);
          else
            ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MatMul:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& l = regs[in.b];
          const JitValue& r = regs[in.c];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          regs[in.a] = culebra_runtime_num_matmul_borrow(
              static_cast<int8_t>(l.tag), l.data, static_cast<int8_t>(r.tag),
              r.data, line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BitAnd:
      L_BitOr:
      L_BitXor:
      L_Shl:
      L_Shr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& l = regs[in.b];
          const JitValue& r = regs[in.c];
          if (l.tag != TAG_LONG || r.tag != TAG_LONG) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_type_error_typed(
                line, col, "Long",
                static_cast<int8_t>(l.tag != TAG_LONG ? l.tag : r.tag));
          }
          int64_t ld = l.data, rd = r.data, out;
          switch (in.op) {
            case Op::BitAnd: out = ld & rd; break;
            case Op::BitOr:  out = ld | rd; break;
            case Op::BitXor: out = ld ^ rd; break;
            // Count masked to the low 6 bits (the interp/JIT rule); `<<`
            // runs unsigned so value overflow wraps instead of being UB.
            case Op::Shl:
              out = static_cast<int64_t>(static_cast<uint64_t>(ld)
                                         << (rd & 63));
              break;
            default: out = ld >> (rd & 63); break;  // Shr (arithmetic)
          }
          regs[in.a] = JitValue{TAG_LONG, out};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BitNot:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.b];
          if (v.tag != TAG_LONG) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_type_error_typed(line, col, "Long",
                                             static_cast<int8_t>(v.tag));
          }
          regs[in.a] = JitValue{TAG_LONG, ~v.data};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Eq:
      L_Ne:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& l = regs[in.b];
          const JitValue& r = regs[in.c];
          bool eq;
          if (both_long(l, r)) {
            eq = l.data == r.data;
          } else if (promotion_exact(l, r)) {
            eq = as_double(l) == as_double(r);  // exact in this range
          } else {
            // The JIT publishes the operator position before the equality
            // helper (a user __eq__'s bool coercion throws positionless and
            // gets backfilled); the VM does the same through the same hook.
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_set_op_pos(line, col);
            eq = culebra_runtime_value_equal_borrow(
                static_cast<int8_t>(l.tag), l.data,
                static_cast<int8_t>(r.tag), r.data);
          }
          regs[in.a] = JitValue{TAG_BOOL, in.op == Op::Eq ? eq : !eq};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Lt:
      L_Le:
      L_Gt:
      L_Ge:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& l = regs[in.b];
          const JitValue& r = regs[in.c];
          bool res;
          if (both_long(l, r)) {
            switch (in.op) {
              case Op::Lt: res = l.data < r.data; break;
              case Op::Le: res = l.data <= r.data; break;
              case Op::Gt: res = l.data > r.data; break;
              default:     res = l.data >= r.data; break;
            }
          } else if (promotion_exact(l, r)) {
            // Exact in this range; false on NaN, as the helper is.
            double ld = as_double(l), rd = as_double(r);
            switch (in.op) {
              case Op::Lt: res = ld < rd; break;
              case Op::Le: res = ld <= rd; break;
              case Op::Gt: res = ld > rd; break;
              default:     res = ld >= rd; break;
            }
          } else {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            auto lt = static_cast<int8_t>(l.tag);
            auto rt = static_cast<int8_t>(r.tag);
            switch (in.op) {
              case Op::Lt:
                res = culebra_runtime_value_less_borrow(lt, l.data, rt,
                                                        r.data, line, col);
                break;
              case Op::Le:
                res = culebra_runtime_value_leq_borrow(lt, l.data, rt, r.data,
                                                       line, col);
                break;
              case Op::Gt:
                res = culebra_runtime_value_greater_borrow(lt, l.data, rt,
                                                           r.data, line, col);
                break;
              default:
                res = culebra_runtime_value_geq_borrow(lt, l.data, rt, r.data,
                                                       line, col);
                break;
            }
          }
          regs[in.a] = JitValue{TAG_BOOL, res};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArrayNew:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{
              TAG_ARRAY,
              reinterpret_cast<int64_t>(culebra_runtime_array_new())};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArrayAppend:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_array_set_or_push(
              reinterpret_cast<JitArray*>(regs[in.a].data), in.b,
              static_cast<int8_t>(regs[in.c].tag), regs[in.c].data);
          regs[in.c] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArrayPush:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_array_push(
              reinterpret_cast<JitArray*>(regs[in.a].data),
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data);
          regs[in.b] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArrayExtend:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_array_extend(
              reinterpret_cast<JitArray*>(regs[in.a].data),
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data, line,
              col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArrayResize:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& cnt = regs[in.b];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          if (cnt.tag != TAG_LONG)  // value_to_long's strict gate
            culebra_runtime_type_error_typed(line, col, "Long",
                                             static_cast<int8_t>(cnt.tag));
          int8_t dt = TAG_NIL;
          int64_t dd = 0;
          if (in.c >= 0) {
            dt = static_cast<int8_t>(regs[in.c].tag);
            dd = regs[in.c].data;
          }
          culebra_runtime_array_resize(
              reinterpret_cast<JitArray*>(regs[in.a].data), cnt.data, dt, dd,
              line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_TupleNew:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{
              TAG_TUPLE,
              reinterpret_cast<int64_t>(culebra_runtime_tuple_new(in.b))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_TuplePush:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_tuple_push(
              reinterpret_cast<JitArray*>(regs[in.a].data),
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data);
          regs[in.b] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjectNew:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{
              TAG_OBJECT,
              reinterpret_cast<int64_t>(culebra_runtime_object_new())};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjectNewShaped:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto& spec = c.object_shape_specs[in.b];
          regs[in.a] = JitValue{
              TAG_OBJECT,
              reinterpret_cast<int64_t>(culebra_runtime_object_new_shaped(
                  &spec.shape, spec.keys.data(),
                  static_cast<int64_t>(spec.keys.size())))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjectSet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // object_set consumes the value on every exit, the positionless
          // well-known-contract throw included — nil the register first so
          // the handler ladder never double-releases.
          int8_t vt = static_cast<int8_t>(regs[in.b].tag);
          int64_t vd = regs[in.b].data;
          regs[in.b] = JitValue{TAG_NIL, 0};
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_object_set(
              reinterpret_cast<JitObject*>(regs[in.a].data),
              reinterpret_cast<const char*>(c.consts[in.c].data), in.d != 0,
              vt, vd, line, col, /*is_init=*/true);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_SlotInit:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // ObjectSet's static-key form; the same nil-before-call rule.
          int8_t vt = static_cast<int8_t>(regs[in.b].tag);
          int64_t vd = regs[in.b].data;
          regs[in.b] = JitValue{TAG_NIL, 0};
          auto so = Chunk::decode_slot_init(in.d);
          culebra_runtime_object_slot_init(
              reinterpret_cast<JitObject*>(regs[in.a].data), so.index,
              reinterpret_cast<const char*>(c.consts[in.c].data), so.mut, vt,
              vd, so.key_kind);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjectSetAny:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // object_set_any consumes both the key and the value on every
          // exit (including the positionless unhashable/well-known throw)
          // — nil both registers first.
          int8_t kt = static_cast<int8_t>(regs[in.b].tag);
          int64_t kd = regs[in.b].data;
          int8_t vt = static_cast<int8_t>(regs[in.c].tag);
          int64_t vd = regs[in.c].data;
          regs[in.b] = JitValue{TAG_NIL, 0};
          regs[in.c] = JitValue{TAG_NIL, 0};
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_object_set_any(
              reinterpret_cast<JitObject*>(regs[in.a].data), kt, kd,
              in.d != 0, vt, vd, line, col, /*is_init=*/true);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjectMerge:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // object_merge borrows the source (retains each copied entry) —
          // the register keeps its +1, freed later by the statement sweep.
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_object_merge(
              reinterpret_cast<JitObject*>(regs[in.a].data),
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data, line,
              col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ModReg:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.a];
          culebra_runtime_module_register(
              reinterpret_cast<const char*>(c.consts[in.b].data),
              static_cast<int8_t>(v.tag), v.data);
          regs[in.a] = JitValue{TAG_NIL, 0};  // the table took the +1
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ModGet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          int8_t tag = TAG_NIL;
          int64_t data = 0;
          culebra_runtime_module_get(
              reinterpret_cast<const char*>(c.consts[in.b].data), &tag, &data,
              line, col);
          regs[in.a] = JitValue{tag, data};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_RangeNew:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          bool hs = in.c & 1, he = in.c & 2;
          auto* o = culebra_runtime_make_range(
              hs ? static_cast<int8_t>(regs[in.b].tag) : TAG_NIL,
              hs ? regs[in.b].data : 0,
              he ? static_cast<int8_t>(regs[in.b + 1].tag) : TAG_NIL,
              he ? regs[in.b + 1].data : 0, (in.c & 4) ? 1 : 0,
              regs[in.b + 2].data);
          regs[in.a] = JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(o)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ChkLong:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.a].tag != TAG_LONG) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_type_error_typed(
                line, col, "Long", static_cast<int8_t>(regs[in.a].tag));
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ChkNum:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.a].tag != TAG_LONG && regs[in.a].tag != TAG_FLOAT) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_type_error_typed(
                line, col, "Long or Float",
                static_cast<int8_t>(regs[in.a].tag));
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_NilChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.a].tag == TAG_NIL) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_throw_error("NilError", "`!!` applied to nil",
                                        line, col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Index:
      L_IndexWr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const JitValue& key = regs[in.c];
          const bool wr = in.op == Op::IndexWr;
          // An Array (or, read as a value, a Tuple) by an in-range Long is
          // read here, as the JIT reads it inline; everything else, and every
          // error, is culebra_runtime_index_get's.
          if ((recv.tag == TAG_ARRAY || (!wr && recv.tag == TAG_TUPLE)) &&
              key.tag == TAG_LONG && !(wr && key.data < 0)) {
            auto* arr = reinterpret_cast<JitArray*>(recv.data);
            int64_t idx = key.data;
            if (_culebra_normalize_array_index(arr, idx)) {
              const JitValue e = arr->items[idx];
              _culebra_value_retain_impl(static_cast<int8_t>(e.tag), e.data);
              regs[in.a] = e;
              ++ip;
              break;
            }
          }
          auto [line, col] = chunk_pos_at(c, VM_PC);
          regs[in.a] = culebra_runtime_index_get(
              static_cast<int8_t>(recv.tag), recv.data,
              static_cast<int8_t>(key.tag), key.data, wr, line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_PropVal:
      L_PropRaw:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const Chunk::PropSite& site = c.prop_sites[in.c];
          const char* key = site.key;
          // emit_property_get's fn_mode branch, mirrored: a Function receiver
          // answers the three signature names from its own metadata, and the
          // result is a fresh value rather than a borrowed object slot.
          if (recv.tag == TAG_FUNC && fn_introspection_name(key)) {
            regs[in.a] = culebra_runtime_fn_introspect_get(
                reinterpret_cast<JitClosure*>(recv.data), key);
            ++ip;
            break;
          }
          if (in.op == Op::PropVal && in.d == 0) {
            // emit_property_value: an own field the site's cache knows is
            // the value itself, unless it holds a Function, which prop_value
            // binds to the receiver; every other read is prop_value's.
            if (recv.tag == TAG_OBJECT) {
              auto* obj = reinterpret_cast<JitObject*>(recv.data);
              auto* hit = _ic_own_hit(obj, site.get);
              if (hit && hit->tag != TAG_FUNC) {
                _culebra_value_retain_impl(static_cast<int8_t>(hit->tag),
                                             hit->data);
                regs[in.a] = *hit;
                ++ip;
                break;
              }
            }
            auto [line, col] = chunk_pos_at(c, VM_PC);
            regs[in.a] = culebra_runtime_prop_value(
                static_cast<int8_t>(recv.tag), recv.data, key, &site.get, line,
                col);
            ++ip;
            break;
          }
          // The pc goes in by value: on GCC `ip` is pinned to a register,
          // whose address a by-reference capture would take.
          auto pos = [&c, pc = VM_PC] { return chunk_pos_at(c, pc); };
          JitValue view =
              vm_prop_get(recv, site, pos, /*as_callee=*/in.op == Op::PropRaw);
          if (in.op == Op::PropRaw) {
            // The register owns what it holds, so the borrowed view becomes a
            // +1 here; the statement sweep is its releaser.
            _culebra_value_retain_impl(static_cast<int8_t>(view.tag),
                                         view.data);
            regs[in.a] = view;
          } else {
            // The compiler read this field's type off the receiver's declared
            // class; a value that disagrees means the receiver is not the
            // instance it claimed to be. The JIT asks the same question at
            // the same point of the same read (Op::PropVal's `d`). What
            // agrees is a scalar: nothing to bind, and nothing to retain.
            if (static_cast<int8_t>(view.tag) != static_cast<int8_t>(in.d)) {
              auto [line, col] = chunk_pos_at(c, VM_PC);
              culebra_runtime_field_type_reject(static_cast<int8_t>(in.d), key,
                                                line, col);
            }
            regs[in.a] = view;
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_HasProp:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const char* key = reinterpret_cast<const char*>(c.consts[in.c].data);
          regs[in.a] = JitValue{
              TAG_BOOL, has_prop_apply(in.d, regs[in.b], key) ? 1 : 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_UfcsTakes:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& cand = regs[in.b];
          const JitValue& recv = regs[in.c];
          regs[in.a] = JitValue{
              TAG_BOOL, culebra_runtime_ufcs_takes(
                            static_cast<int8_t>(cand.tag), cand.data,
                            static_cast<int8_t>(recv.tag), recv.data)
                            ? 1
                            : 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Drop:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          culebra_runtime_explicit_drop(static_cast<int8_t>(recv.tag),
                                        recv.data);
          regs[in.a] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DropChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          regs[in.a] = JitValue{
              TAG_BOOL, culebra_runtime_takes_drop_guard(
                            static_cast<int8_t>(recv.tag), recv.data,
                            in.c != 0)
                            ? 1
                            : 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ClsParamsChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          bool use_auto = false;
          if (recv.tag == TAG_OBJECT) {
            auto* obj = reinterpret_cast<JitObject*>(recv.data);
            use_auto =
                culebra_runtime_object_is_instance(obj) &&
                !culebra_runtime_object_has_or_trait_default(obj, "parameters");
          }
          regs[in.a] = JitValue{TAG_BOOL, use_auto ? 1 : 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ClsParamsWalk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = culebra_runtime_class_parameters_walk(
              reinterpret_cast<JitObject*>(regs[in.b].data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MethGate:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const Chunk::PropSite& site = c.prop_sites[in.c];
          const char* key = site.key;
          auto pos = [&c, pc = VM_PC] { return chunk_pos_at(c, pc); };
          regs[in.a] = JitValue{TAG_NO_SELF, kBMethGateBuiltin};
          if (recv.tag == TAG_OBJECT) {
            // checkBB: the object's own read decides. A namespace raises its
            // AttributeError from inside this read (a dict-builtin name is
            // exempt there, which is why `Math.size()` reaches the built-in).
            JitValue view = vm_prop_get(recv, site, pos);
            // An own slot wins even holding a non-Function: `{size: 5}.size()`
            // is "expected Function, got Long", not the dict builtin. A Shared
            // view carries no dict builtins at all — every name it lacks is a
            // frozen-tree read, so it takes the user arm too.
            if (view.tag == TAG_FUNC ||
                culebra_runtime_object_has_own_field(TAG_OBJECT, recv.data,
                                                     key) ||
                (culebra::is_object_builtin_method_name(key) &&
                 culebra_runtime_is_shared_val(recv.data))) {
              // The register owns what it holds; the sweep is its releaser.
              _culebra_value_retain_impl(static_cast<int8_t>(view.tag),
                                           view.data);
              regs[in.a] = view;
              ++ip;
              break;
            }
          }
          // d indexes the spec row (gate fields are identical across an
          // id's arities, so this call's own row answers).
          const BMethSpec& gate = bmeth_specs()[in.d];
          bool ok = bmeth_receiver_ok(gate.recv, static_cast<int8_t>(recv.tag));
          // An iterator-protocol name resolves on an Object only when the
          // object carries the protocol; a plain dict merely lacks it.
          if (ok && recv.tag == TAG_OBJECT) {
            auto* obj = reinterpret_cast<JitObject*>(recv.data);
            if (gate.obj_iter_shaped)
              ok = gate.range_recv ? culebra_runtime_is_sequence_object(obj)
                                   : culebra_runtime_is_iterator_shaped(obj);
            // The inverse: a sequence (iterator or Range) lacks the name.
            else if (gate.obj_plain_only)
              ok = !culebra_runtime_is_sequence_object(obj);
          }
          if (!ok) {
            if (bmeth_scalar_tag(static_cast<int8_t>(recv.tag))) {
              auto [line, col] = pos();
              bmeth_miss_error(line, col, key, recv);
            }
            regs[in.a] = JitValue{TAG_NO_SELF, kBMethGateMiss};
          } else if (bmeth_publishes_call_pos(gate.id)) {
            auto [line, col] = pos();
            culebra_runtime_set_op_pos(line, col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CallRecv:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = culebra_runtime_call_receiver(
              static_cast<int8_t>(regs[in.a].tag), regs[in.a].data,
              reinterpret_cast<const char*>(c.consts[in.c].data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CbType:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.b].tag == TAG_NO_SELF &&
              regs[in.b].data == kBMethGateBuiltin) {
            // The helper reports at the callback's own argument, which it
            // reads from the site BMeth publishes later — publish it here,
            // where this check is the first reader.
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_set_callback_arg_site(line, col);
            culebra_runtime_check_callback_type(
                static_cast<int8_t>(regs[in.a].tag), regs[in.a].data,
                reinterpret_cast<const char*>(c.consts[in.c].data));
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArityChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& gate = regs[in.a];
          if (gate.tag == TAG_NO_SELF && gate.data == kBMethGateMiss) {
            const JitValue& recv = regs[in.a + 1];
            bool shaped =
                recv.tag == TAG_OBJECT &&
                culebra_runtime_is_iterator_shaped(
                    reinterpret_cast<JitObject*>(recv.data));
            auto msg = bmeth_rival_arity_message(
                bmeth_specs()[in.c], static_cast<int8_t>(recv.tag), shaped);
            if (!msg.empty()) {
              auto [line, col] = chunk_pos_at(c, VM_PC);
              culebra_runtime_throw_error("ArityError", msg.c_str(), line, col);
            }
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ChkParam:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // A user method shadowing the built-in binds by its own signature,
          // and a miss binds nothing at all. regs[b+1] is the receiver, which
          // decides whether a per-arm check applies here (BMeth's own layout).
          const BMethSpec& spec = bmeth_specs()[in.c];
          if (regs[in.b].tag == TAG_NO_SELF &&
              regs[in.b].data == kBMethGateBuiltin &&
              bmeth_param_applies(spec, in.d,
                                  static_cast<int8_t>(regs[in.b + 1].tag)) &&
              !bmeth_param_ok(spec.params[in.d],
                              static_cast<int8_t>(regs[in.a].tag))) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_throw_error(
                "TypeError", bmeth_param_message(spec, in.d).c_str(), line,
                col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BMeth:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& gate = regs[in.b];
          const BMethSpec& spec = bmeth_specs()[in.c];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          if (gate.tag == TAG_NO_SELF && gate.data == kBMethGateMiss)
            // the arguments have run by now
            bmeth_miss_error(line, col, chunk_call_name_at(c, VM_PC),
                             regs[in.b + 1]);
          if (gate.tag != TAG_NO_SELF) {
            // The shadowing user method: CallM's hand-off, one slot over —
            // the same cold probes and keyword-only guard (the JIT lowers
            // this arm through its emit_invoke).
            publish_call_site(c, VM_PC, line, col);
            JitValue self = regs[in.b + 1];
            JitHeldMethod keep;
            JitValue target = dynamic_callee(gate, keep, &regs[in.b + 1], self,
                                             spec.argc, line, col);
            JitValue r;
            try {
              // Gate (regs[b]), receiver (regs[b+1]) and args (regs[b+2..],
              // nil'd only after the return) stay in this frame's registers
              // for the call's duration; invoke_dynamic says whether the
              // callee does too.
              r = invoke_dynamic(target, keep, self, spec.argc,
                                 spec.argc ? &regs[in.b + 2] : nullptr);
            } catch (...) {
              for (int32_t i = 1; i <= spec.argc + 1; ++i)
                regs[in.b + i] = JitValue{TAG_NIL, 0};
              throw;
            }
            for (int32_t i = 1; i <= spec.argc + 1; ++i)
              regs[in.b + i] = JitValue{TAG_NIL, 0};
            regs[in.a] = r;
            ++ip;
            break;
          }
          // The built-in borrows the receiver and the arguments — every one of
          // them stays register-owned, so the statement sweep is their sole
          // releaser and a throwing helper strands nothing. The two that take
          // the arguments' `+1` are the exception: hand the values over and
          // nil the run first, so the helper is their only owner from the
          // call on (`array_insert` releases on its own throw edge).
          // A non-Function callback reports at its own argument: publish the
          // site the runtime helper's check reads.
          if (int8_t cb = bmeth_callback_arg(spec); cb >= 0) {
            if (const auto* ap = chunk_argpos_at(c, VM_PC);
                ap && cb < static_cast<int8_t>(ap->size()))
              culebra_runtime_set_callback_arg_site((*ap)[cb] >> 32,
                                                    (*ap)[cb] & 0xffffffff);
          }
          bool consumes = bmeth_consumes_args(spec.id);
          JitValue argv[2] = {JitValue{TAG_NIL, 0}, JitValue{TAG_NIL, 0}};
          for (int32_t k = 0; consumes && k < spec.nargs; ++k) {
            argv[k] = regs[in.b + 2 + k];
            regs[in.b + 2 + k] = JitValue{TAG_NIL, 0};
          }
          culebra_runtime_set_op_pos(line, col);  // as the lowering's arm
          regs[in.a] = bmeth_apply(spec.id, regs[in.b + 1],
                                   consumes ? argv : &regs[in.b + 2], line,
                                   col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BareMethChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const char* key = reinterpret_cast<const char*>(c.consts[in.c].data);
          if (regs[in.a].tag == TAG_NIL) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_bare_builtin_reject(static_cast<int8_t>(recv.tag),
                                                recv.data, key, line, col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_IndexCo:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const JitValue& key = regs[in.c];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          if (recv.tag != TAG_OBJECT) {
            // An Array's read or the type error: IndexWr's rule.
            regs[in.a] = culebra_runtime_index_get(
                static_cast<int8_t>(recv.tag), recv.data,
                static_cast<int8_t>(key.tag), key.data, /*write=*/true, line,
                col);
          } else {
            // The nc receiver-kind rejects fire ahead of the read, the
            // JIT's nc dispatch — none of the three kinds is constructible
            // in the slice, but the mirror keeps the arm 1:1.
            switch (culebra_runtime_nc_receiver_kind(recv.data)) {
              case 1:
                culebra_runtime_throw_error(
                    "TypeError",
                    "`?" "?=` is not supported on a FixedArray or BoundedArray element",
                    line, col);
                break;
              case 2:
                culebra_runtime_throw_error(
                    "ImmutableError", "Shared values are immutable", line,
                    col);
                break;
              case 3:
                culebra_runtime_throw_error(
                    "TypeError",
                    "cannot assign to a SharedBuffer element directly; "
                    "set fields via buf[i].field = value",
                    line, col);
                break;
              default:
                break;
            }
            _culebra_value_retain_impl(static_cast<int8_t>(key.tag),
                                         key.data);
            int8_t t;
            int64_t d;
            // A plain-dict miss leaves nil (found=false) — exactly the
            // write test the JumpIfNotNil that follows performs.
            culebra_runtime_object_get_for_coalesce(
                reinterpret_cast<JitObject*>(recv.data),
                static_cast<int8_t>(key.tag), key.data, &t, &d, line, col);
            regs[in.a] = JitValue{t, d};
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_IndexSet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.a];
          const JitValue& key = regs[in.b];
          const JitValue& val = regs[in.c];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          if (recv.tag == TAG_ARRAY) {
            if (key.tag != TAG_LONG)
              culebra_runtime_type_error_typed(
                  line, col, "Long", static_cast<int8_t>(key.tag));
            // The store consumes a +1; the value register keeps its own
            // (the assignment expression reads it afterwards). On the OOB
            // throw the minted +1 strands to the GC backstop, like the
            // JIT's rval.
            _culebra_value_retain_impl(static_cast<int8_t>(val.tag),
                                         val.data);
            culebra_runtime_array_set(reinterpret_cast<JitArray*>(recv.data),
                                      key.data, static_cast<int8_t>(val.tag),
                                      val.data, line, col);
          } else if (recv.tag == TAG_OBJECT) {
            // object_set_any consumes the key and the value on every path.
            _culebra_value_retain_impl(static_cast<int8_t>(key.tag),
                                         key.data);
            _culebra_value_retain_impl(static_cast<int8_t>(val.tag),
                                         val.data);
            culebra_runtime_object_set_any(
                reinterpret_cast<JitObject*>(recv.data),
                static_cast<int8_t>(key.tag), key.data, /*mut=*/true,
                static_cast<int8_t>(val.tag), val.data, line, col,
                /*is_init=*/false);
          } else {
            culebra_runtime_type_error_typed(
                line, col, "Array", static_cast<int8_t>(recv.tag));
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_NsWrChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.a];
          if (recv.tag == TAG_OBJECT) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_check_namespace_write(
                reinterpret_cast<JitObject*>(recv.data),
                reinterpret_cast<const char*>(c.consts[in.c].data), line,
                col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_PropSet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.a];
          const JitValue& val = regs[in.b];
          auto pos = [&c, pc = VM_PC] { return chunk_pos_at(c, pc); };
          vm_require_object_recv(recv, c.prop_sites[in.c].key, pos);
          // The retain feeds object_set's consuming store; the register
          // keeps its +1 so the assignment expression reads it afterwards.
          _culebra_value_retain_impl(static_cast<int8_t>(val.tag), val.data);
          // The lowering's arms: on the shape the site's cache guards on, a
          // warm update owing no name-keyed check is one call, and the rest
          // object_set_fast's, both given the entry the guard approved; a
          // miss is object_set_ic's, which primes the cache.
          const Chunk::PropSite& site = c.prop_sites[in.c];
          auto* obj = reinterpret_cast<JitObject*>(recv.data);
          auto vt = static_cast<int8_t>(val.tag);
          uint64_t entry = _ic_load(site.set.entry);
          if (_ic_matches(entry, obj->shape)) {
            if (site.key_kind == 0 &&
                culebra_runtime_object_set_update(obj, entry, vt, val.data)) {
              ++ip;
              break;
            }
            auto [line, col] = pos();
            culebra_runtime_object_set_fast(obj, site.key, &site.set, entry, vt,
                                            val.data, line, col, /*mut=*/true,
                                            /*is_init=*/false, site.key_kind);
          } else {
            auto [line, col] = pos();
            auto dot = culebra::unpack_pos(c.consts[in.d].data);
            culebra_runtime_object_set_ic(obj, site.key, &site.set,
                                          /*mut=*/true, vt, val.data, line, col,
                                          /*is_init=*/false, dot.line, dot.col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_PropWr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const Chunk::PropSite& site = c.prop_sites[in.c];
          const char* key = site.key;
          auto pos = [&c, pc = VM_PC] { return chunk_pos_at(c, pc); };
          vm_require_object_recv(recv, c.prop_sites[in.c].key, pos);
          // The lowering's read: the site cache's own answer, else the JIT's
          // cache miss, whole (prop_wr primes the cache from plain Objects
          // only; the miss anchors at the DOT node).
          auto* obj = reinterpret_cast<JitObject*>(recv.data);
          auto po = Chunk::decode_prop_wr(in.d);
          JitValue view;
          if (auto* hit = _ic_own_hit(obj, site.get)) {
            view = *hit;
          } else {
            auto [line, col] = pos();
            view = culebra_runtime_prop_wr(obj, key, &site.get, line, col,
                                           c.consts[po.pos_const].data);
          }
          // A declared field's tag, checked where PropVal checks it.
          if (po.tag != 0 && static_cast<int8_t>(view.tag) != po.tag) {
            auto [line, col] = pos();
            culebra_runtime_field_type_reject(po.tag, key, line, col);
          }
          _culebra_value_retain_impl(static_cast<int8_t>(view.tag),
                                       view.data);
          regs[in.a] = view;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_PropCo:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.b];
          const Chunk::PropSite& site = c.prop_sites[in.c];
          auto pos = [&c, pc = VM_PC] { return chunk_pos_at(c, pc); };
          vm_require_object_recv(recv, c.prop_sites[in.c].key, pos);
          // The nc receiver-kind rejects fire ahead of the read (the JIT's
          // nc DOT dispatch — only the Shared-view kind is constructible in
          // the slice, but the mirror keeps the arm 1:1).
          switch (culebra_runtime_nc_receiver_kind(recv.data)) {
            case 2: {
              auto [line, col] = pos();
              culebra_runtime_throw_error("ImmutableError",
                                          "Shared values are immutable", line,
                                          col);
              break;
            }
            case 4: {
              auto [line, col] = pos();
              culebra_runtime_throw_error(
                  "TypeError", "`?" "?=` is not supported on a packed field",
                  line, col);
              break;
            }
            default:
              break;
          }
          // A plain read: a dict miss is nil (the JumpIfNotNil write test);
          // a namespace's unknown member raises AttributeError at the DOT
          // node (consts[d]) — before the RHS ever runs.
          JitValue view = vm_prop_get(recv, site, [&] {
            return culebra::unpack_pos(c.consts[in.d].data);
          });
          _culebra_value_retain_impl(static_cast<int8_t>(view.tag),
                                       view.data);
          regs[in.a] = view;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_SeqChk:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.a];
          bool ok = v.tag == TAG_ARRAY || v.tag == TAG_TUPLE;
          if (ok) {
            int64_t n = culebra_runtime_array_size(
                reinterpret_cast<JitArray*>(v.data));
            ok = in.d ? n >= in.c : n == in.c;
          }
          if (ok) ++ip;
          else ip = code + static_cast<size_t>(in.b);
          break;
        } while (0);
        VM_NEXT();
      L_SeqGet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* arr = reinterpret_cast<JitArray*>(regs[in.b].data);
          int64_t at = in.c >= 0 ? in.c : culebra_runtime_array_size(arr) + in.c;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          int8_t t;
          int64_t d;
          culebra_runtime_array_get(arr, at, &t, &d, line, col);
          _culebra_value_retain_impl(t, d);  // array_get borrows the slot
          regs[in.a] = JitValue{t, d};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_SeqRest:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* arr = reinterpret_cast<JitArray*>(regs[in.b].data);
          auto* out = culebra_runtime_array_slice(
              arr, in.c, culebra_runtime_array_size(arr) - in.d);
          regs[in.a] = JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjGet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.c];
          const auto* key = reinterpret_cast<const char*>(c.consts[in.d].data);
          if (recv.tag != TAG_OBJECT ||
              !culebra_runtime_object_has(
                  reinterpret_cast<JitObject*>(recv.data), key)) {
            ip = code + static_cast<size_t>(in.b);
            break;
          }
          int8_t t;
          int64_t d;
          culebra_runtime_object_get(reinterpret_cast<JitObject*>(recv.data),
                                     key, &t, &d);
          _culebra_value_retain_impl(t, d);  // object_get borrows the slot
          regs[in.a] = JitValue{t, d};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjPlain:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.c];
          if (recv.tag != TAG_OBJECT ||
              !culebra_runtime_object_is_plain(
                  reinterpret_cast<JitObject*>(recv.data))) {
            ip = code + static_cast<size_t>(in.b);
            break;
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ObjRest:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* rest = culebra_runtime_object_rest(
              reinterpret_cast<JitObject*>(regs[in.c].data),
              reinterpret_cast<const char*>(c.consts[in.d].data));
          regs[in.a] = JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(rest)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DestrErr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra::throw_destructure_mismatch_at(line, col);
          break;
        } while (0);
        VM_NEXT();
      L_Jump:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          ip = code + static_cast<size_t>(in.a);
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfFalse:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (!to_bool(regs[in.a], VM_PC)) ip = code + static_cast<size_t>(in.b);
          else ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfTrue:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (to_bool(regs[in.a], VM_PC)) ip = code + static_cast<size_t>(in.b);
          else ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfNotNil:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.a].tag != TAG_NIL) ip = code + static_cast<size_t>(in.b);
          else ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfNil:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.a].tag == TAG_NIL) ip = code + static_cast<size_t>(in.b);
          else ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfTag:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.a].tag == static_cast<int64_t>(in.c))
            ip = code + static_cast<size_t>(in.b);
          else ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MakeClosure:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const Chunk& f = p.chunks[in.b];
          auto n = f.capture_src_slots.size();
          auto* mc = culebra_runtime_closure_new(
              reinterpret_cast<void*>(&trampoline), n,
              static_cast<size_t>(f.arity), chunk_closure_flags(f),
              chunk_meta(p, in.b));
          // Fill the captures from the creating frame's cell slots, each
          // retained — emit_closure_build's loop.
          for (size_t i = 0; i < n; ++i) {
            auto* cell = reinterpret_cast<JitCell*>(
                regs[f.capture_src_slots[i]].data);
            culebra_runtime_cell_retain(cell);
            mc->captures[i] = cell;
          }
          regs[in.a] = JitValue{TAG_FUNC, reinterpret_cast<int64_t>(mc)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Call:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto tgt = chunk_call_target_at(c, VM_PC);
          // A borrowed callee: the register holds the CELL and the value
          // inside it is what runs, with nothing minted for the call — the
          // cell's own reference is what keeps it alive
          // (Chunk::CallTarget::callee_in_cell).
          const JitValue& callee =
              tgt.callee_in_cell
                  ? reinterpret_cast<JitCell*>(regs[in.b].data)->value
                  : regs[in.b];
          BorrowWitness witness{tgt.callee_in_cell ? &callee : nullptr};
          auto [line, col] = chunk_pos_at(c, VM_PC);
          publish_call_site(c, VM_PC, line, col);
          JitValue target = callee;
          JitValue self{TAG_NO_SELF, 0};
          if (JitValue entered;
              tgt.chunk >= 0 &&
              resolved_entry(p, tgt, callee, &regs[in.c], in.d, entered)) {
            // The callee runs in this loop; BorrowWitness above then checks
            // nothing, and the fallback below is what it still covers.
            if (VmFrame* nf = enter_inline(p, f, tgt.chunk, entered, self,
                                           in.a, in.c, in.d, in.d, line, col)) {
              top = f = nf;
              goto reenter;
            }
            regs[in.a] = run_resolved(p, tgt.chunk, entered, self, &regs[in.c],
                                      in.d, in.d, line, col);
            ++ip;
            break;
          }
          // `obj(args)` / `C(args)`: the callable instance or the class
          // object becomes the receiver (the instance keeps a +1 on its
          // class, JitObject::cls); a plain call had none to release.
          JitHeldMethod keep;
          target = dynamic_callee(callee, keep, nullptr, self, in.d, line, col);
          JitValue r;
          try {
            // Callee (regs[b]), receiver (== callee on the __call__ path) and
            // args (regs[c..], nil'd only after the return) all stay in this
            // frame's registers for the call's duration, so a safepoint
            // collect beneath it sees them; invoke_dynamic says whether the
            // callee does too.
            r = invoke_dynamic(target, keep, self, in.d,
                               in.d ? &regs[in.c] : nullptr);
          } catch (...) {
            // The callee consumed each arg's +1 on its own unwind path too
            // (the JitFn ABI); nil the slab slots so an enclosing region's
            // release ladder cannot double-release them.
            for (int32_t i = 0; i < in.d; ++i)
              regs[in.c + i] = JitValue{TAG_NIL, 0};
            throw;
          }
          for (int32_t i = 0; i < in.d; ++i)
            regs[in.c + i] = JitValue{TAG_NIL, 0};  // callee took ownership
          regs[in.a] = r;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CallM:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& callee = regs[in.b];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          publish_call_site(c, VM_PC, line, col);
          JitValue target = callee;
          JitValue self = regs[in.c];
          auto tgt = chunk_call_target_at(c, VM_PC);
          if (JitValue entered;
              tgt.chunk >= 0 && resolved_entry(p, tgt, callee, &regs[in.c + 1],
                                               in.d, entered)) {
            if (VmFrame* nf =
                    enter_inline(p, f, tgt.chunk, entered, self, in.a, in.c,
                                 in.d + 1, in.d, line, col)) {
              top = f = nf;
              goto reenter;
            }
            regs[in.a] = run_resolved(p, tgt.chunk, entered, self, &regs[in.c],
                                      in.d + 1, in.d, line, col);
            ++ip;
            break;
          }
          // A method value that is itself a callable instance
          // (`{m: Adder.new(1)}.m(41)`) or a class object reached as a
          // member (`Canvas.Font(bytes)`) becomes both the callee and the
          // receiver, in place of the one the call started with. Where a
          // missing method lands, the property read gave nil, so this is
          // the interp's "expected Function, got Nil": the receiver and
          // args stay register-owned — nothing has been handed over yet, so
          // the enclosing ladder is still their releaser.
          JitHeldMethod keep;
          target = dynamic_callee(callee, keep, &regs[in.c], self, in.d, line,
                                  col,
                                  callee.tag == TAG_NIL
                                      ? chunk_call_name_at(c, VM_PC)
                                      : nullptr);
          // The run is receiver-then-args; the callee consumes all of it.
          // culebra_runtime_call_receiver is not mirrored: it only rewrites a
          // lowered state object's promoted body local into "no receiver",
          // and those protos come from the effects transform the slice
          // rejects outright.
          JitValue r;
          try {
            // Callee (regs[b]), receiver (regs[c]) and args (regs[c+1..],
            // nil'd only after the return) stay in this frame's registers
            // for the call's duration; invoke_dynamic says whether the
            // callee does too.
            r = invoke_dynamic(target, keep, self, in.d,
                               in.d ? &regs[in.c + 1] : nullptr);
          } catch (...) {
            for (int32_t i = 0; i <= in.d; ++i)
              regs[in.c + i] = JitValue{TAG_NIL, 0};
            throw;
          }
          for (int32_t i = 0; i <= in.d; ++i)
            regs[in.c + i] = JitValue{TAG_NIL, 0};
          regs[in.a] = r;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CallKw:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const Chunk::KwCall& kc = c.kwcalls[in.d];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          // The positionals bind by index and report at their own expression;
          // a keyword value's parameter has no entry, so it falls back to the
          // call site — the interp's own split (record_call_argpos).
          publish_call_site(c, VM_PC, line, col);
          int32_t off = kc.has_receiver ? 1 : 0;
          int32_t total = off + kc.n_pos + kc.n_kw + kc.n_splat;
          JitValue callee = regs[in.b];
          JitValue self = kc.has_receiver ? regs[in.c]
                                          : JitValue{TAG_NO_SELF, 0};
          // The same two cold probes the plain call makes, in the same order;
          // no keyword-only guard, since the resolver binds keywords itself.
          JitHeldMethod keep;
          JitValue target = probe_callee(
              callee, keep, line, col,
              callee.tag == TAG_NIL ? chunk_call_name_at(c, VM_PC) : nullptr,
              kc.has_receiver ? &regs[in.c] : nullptr);
          adopt_callee_as_self(callee, kc.has_receiver ? &regs[in.c] : nullptr,
                               self);
          callee = target;
          // Rooted: the run stays in this frame's registers across the call,
          // like the plain call's args, so a safepoint collect beneath it
          // sees them. A copy into a heap vector would sit off the scanned
          // machine stack and be swept out from under the resolver (the
          // lowering's own run is an entry-block alloca for this reason).
          // The resolver consumes the receiver and every value it is handed,
          // so the run is nil'd once it returns — on the throw path too, so
          // the frame's release ladder cannot release them a second time.
          JitValue* pos_p = regs + in.c + off;
          JitValue r;
          try {
            r = culebra_runtime_call_with_kwargs(
                reinterpret_cast<JitClosure*>(callee.data),
                static_cast<int8_t>(self.tag), self.data, kc.n_pos, pos_p,
                kc.n_kw, kc.kw_keys.data(), pos_p + kc.n_pos, kc.n_splat,
                pos_p + kc.n_pos + kc.n_kw, line, col);
          } catch (...) {
            for (int32_t i = 0; i < total; ++i)
              regs[in.c + i] = JitValue{TAG_NIL, 0};
            throw;
          }
          for (int32_t i = 0; i < total; ++i)
            regs[in.c + i] = JitValue{TAG_NIL, 0};
          regs[in.a] = r;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_RaiseErr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_throw_error(
              reinterpret_cast<const char*>(c.consts[in.b].data),
              reinterpret_cast<const char*>(c.consts[in.c].data), line, col);
          break;  // unreachable — the helper always throws
        } while (0);
        VM_NEXT();
      L_Ret:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          JitValue rv = regs[in.a];
          if (c.counts_frame) culebra_runtime_recursion_leave();
          if (!f->parent) return rv;
          top = f = leave_inline(f, rv);
          goto reenter;
        } while (0);
        VM_NEXT();
      L_CellNew:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_cell_release(
              reinterpret_cast<JitCell*>(regs[in.a].data));
          auto* cell = culebra_runtime_cell_new(
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data);
          regs[in.b] = JitValue{TAG_NIL, 0};
          regs[in.a] = JitValue{TAG_LONG, reinterpret_cast<int64_t>(cell)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CellGet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* cell = reinterpret_cast<JitCell*>(regs[in.b].data);
          regs[in.a] = cell->value;
          _culebra_value_retain_impl(static_cast<int8_t>(regs[in.a].tag),
                                       regs[in.a].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CellSet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* cell = reinterpret_cast<JitCell*>(regs[in.a].data);
          JitValue v = regs[in.b];
          regs[in.b] = JitValue{TAG_NIL, 0};
          _jit_replace_value(cell->value, static_cast<int8_t>(v.tag), v.data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_CellRelease:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_cell_release(
              reinterpret_cast<JitCell*>(regs[in.a].data));
          regs[in.a] = JitValue{TAG_NIL, 0};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BindCapture:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // Borrowed: no retain, and the slot's frame-teardown Release is a
          // no-op.
          regs[in.a] = JitValue{
              TAG_LONG, reinterpret_cast<int64_t>(f->cls->captures[in.b])};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ImmutErr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_immutable_assign(
              reinterpret_cast<const char*>(c.consts[in.a].data), line, col);
          break;  // unreachable — the helper always throws
        } while (0);
        VM_NEXT();
      L_UnboundErr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if ((in.c ? reinterpret_cast<JitCell*>(regs[in.a].data)->value
                    : regs[in.a])
                  .tag == TAG_NO_SELF) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            auto* nm = reinterpret_cast<const char*>(c.consts[in.b].data);
            culebra_runtime_throw_error(
                "NameError",
                culebra::format("undefined variable '{}'", nm).c_str(),
                line, col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MultifnReg:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const Chunk& f = p.chunks[in.d];
          // The overload's signature straight off the callee chunk: declared
          // types (null where untyped) drive type dispatch, `required` is the
          // arity floor a defaulted tail opens up, and the stable param-name
          // storage covers kwargs (unused in the slice).
          // Only the REGULAR parameters take part in dispatch: a keyword-only
          // slot and the `**rest` catch-all are never filled positionally, so
          // an overload's positional arity stops where they begin.
          auto regular_end = static_cast<size_t>(
              f.first_kw_only_idx >= 0     ? f.first_kw_only_idx
              : f.kwargs_rest_idx >= 0     ? f.kwargs_rest_idx
                                           : f.arity);
          std::vector<const char*> names;
          std::vector<const char*> types;
          names.reserve(regular_end);
          types.reserve(regular_end);
          int64_t min_arity = 0;
          for (size_t k = 0; k < regular_end; ++k) {
            names.push_back(f.param_names[k].c_str());
            types.push_back(f.param_types[k].empty() ? nullptr
                                                     : f.param_types[k].c_str());
            if (k >= f.param_has_default.size() || !f.param_has_default[k])
              min_arity++;
          }
          auto n = static_cast<int64_t>(names.size());
          auto* disp = culebra_runtime_multifn_register_and_install(
              f.multifn_name.c_str(),
              in.c >= 0 ? reinterpret_cast<JitClosure*>(regs[in.c].data)
                        : nullptr,
              reinterpret_cast<JitClosure*>(regs[in.b].data),
              n ? types.data() : nullptr, n, f.variadic ? 1 : 0,
              /*min_arity=*/min_arity, n ? names.data() : nullptr);
          regs[in.b] = JitValue{TAG_NIL, 0};  // the registry took the +1
          regs[in.a] = JitValue{TAG_FUNC, reinterpret_cast<int64_t>(disp)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MfSelf:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = culebra_runtime_multifn_self(f->cls);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ClsSelf:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = culebra_runtime_class_self(
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_WkErr:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_wk_contract_error(
              reinterpret_cast<const char*>(c.consts[in.a].data));
          break;  // unreachable — the helper always throws
        } while (0);
        VM_NEXT();
      L_ClassMeta:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // Cold path (once per declaration): the names table lives in the
          // chunk, so the array of c_str()s is built here.
          const auto& tbl = c.name_tables[in.d];
          std::vector<const char*> names;
          names.reserve(tbl.size());
          for (const auto& n : tbl) names.push_back(n.c_str());
          auto n_methods = static_cast<int64_t>(in.c);
          // The run is handed over in place: a copy into a heap vector
          // would be invisible to the conservative stack scan, and the
          // first allocation inside build_class_meta would collect every
          // method closure out from under it. object_set consumes each +1
          // — on the contract throw too, where the helper releases the
          // not-yet-bound tail itself — so the registers are emptied only
          // once the call is past, on both edges.
          JitObject* meta;
          try {
            meta = culebra_runtime_build_class_meta(
                c.name_table_class[in.d].c_str(), names.data(), &regs[in.b],
                n_methods, c.name_table_flags[in.d],
                &p.class_decls[c.name_table_decl[in.d]]);
          } catch (...) {
            for (int32_t i = 0; i < in.c; ++i)
              regs[in.b + i] = JitValue{TAG_NIL, 0};
            throw;
          }
          for (int32_t i = 0; i < in.c; ++i)
            regs[in.b + i] = JitValue{TAG_NIL, 0};
          regs[in.a] = JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(meta)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DeriveFn:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* cl = culebra_runtime_make_derived_method(in.b);
          regs[in.a] = JitValue{TAG_FUNC, reinterpret_cast<int64_t>(cl)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_RegPack:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (in.d)
            culebra_runtime_register_packable_enum(
                reinterpret_cast<const char*>(c.consts[in.a].data),
                reinterpret_cast<const char*>(c.consts[in.b].data));
          else
            culebra_runtime_register_packable(
                reinterpret_cast<const char*>(c.consts[in.a].data),
                reinterpret_cast<const char*>(c.consts[in.b].data),
                reinterpret_cast<JitObject*>(regs[in.c].data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_EnumVariant:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const char* variant =
              reinterpret_cast<const char*>(c.consts[in.c].data);
          const char* en = reinterpret_cast<const char*>(c.consts[in.d].data);
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_enum_define_variant(
              reinterpret_cast<JitObject*>(regs[in.a].data), variant, en, in.b,
              line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_TypeMatch:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.a];
          auto* name = reinterpret_cast<const char*>(c.consts[in.c].data);
          auto t = static_cast<int8_t>(v.tag);
          if (in.d ? culebra_runtime_ctor_matches(t, v.data, name)
                   : culebra_runtime_type_matches(t, v.data, name))
            ++ip;
          else
            ip = code + static_cast<size_t>(in.b);
          break;
        } while (0);
        VM_NEXT();
      L_DeclMatch:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.a];
          if (culebra_runtime_is_of_decl(static_cast<int8_t>(v.tag), v.data,
                                         &p.class_decls[in.c], in.d))
            ++ip;
          else
            ip = code + static_cast<size_t>(in.b);
          break;
        } while (0);
        VM_NEXT();
      L_ClassObj:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* o = culebra_runtime_object_new();
          culebra_runtime_mark_class(
              o, reinterpret_cast<JitObject*>(regs[in.b].data));
          regs[in.b] = JitValue{TAG_NIL, 0};
          regs[in.a] = JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(o)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BindStatic:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_object_bind_static(
              reinterpret_cast<JitObject*>(regs[in.a].data),
              reinterpret_cast<const char*>(c.consts[in.b].data),
              static_cast<int8_t>(regs[in.c].tag), regs[in.c].data);
          regs[in.c] = JitValue{TAG_NIL, 0};  // the slot absorbed the +1
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_MakeInst:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& meta = regs[in.b];
          const JitValue& finit = regs[in.b + 1];
          const JitValue& body = regs[in.b + 2];
          // The frame's own arguments, forwarded: the helper consumes each
          // +1 on every exit (the `new` body's ABI, its field-init guard,
          // or its own release loop when there is no user `new`).
          regs[in.a] = culebra_runtime_build_class_instance(
              reinterpret_cast<const char*>(c.consts[in.c].data),
              reinterpret_cast<JitObject*>(meta.data),
              static_cast<int8_t>(regs[in.d].tag), regs[in.d].data,
              static_cast<int8_t>(finit.tag), finit.data,
              static_cast<int8_t>(body.tag), body.data, f->n_args, f->args);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ValueBox:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto& spec = c.value_box_specs[in.c];
          regs[in.a] = culebra_runtime_materialize_value(
              &spec.shape, spec.keys.data(),
              static_cast<int64_t>(spec.keys.size()),
              reinterpret_cast<JitObject*>(regs[in.d].data), &regs[in.b]);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_PropPeek:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& recv = regs[in.d];
          const Chunk::PropSite& site = c.prop_sites[in.c];
          JitValue* hit =
              recv.tag == TAG_OBJECT
                  ? culebra_runtime_prop_peek(
                        reinterpret_cast<JitObject*>(recv.data), site.key,
                        &site.get)
                  : nullptr;
          if (!hit) {
            ip = code + static_cast<size_t>(in.b);
            break;
          }
          _culebra_value_retain_impl(static_cast<int8_t>(hit->tag), hit->data);
          regs[in.a] = *hit;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ValueUnbox:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* obj = reinterpret_cast<JitObject*>(regs[in.b].data);
          assert(obj->slots.size() == static_cast<size_t>(in.c) &&
                 "a DeclMatch vouched for the declaration's flat layout");
          for (int32_t k = 0; k < in.c; ++k)
            regs[in.a + k] = obj->slots[static_cast<size_t>(k)].value;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ValueStore:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const auto& s = c.value_store_specs[in.d];
          const Chunk::PropSite& site = c.prop_sites[in.c];
          auto [line, col] = chunk_pos_at(c, VM_PC);
          auto dot = culebra::unpack_pos(s.dot);
          regs[in.a] = culebra_runtime_value_store(
              reinterpret_cast<JitObject*>(regs[s.recv].data), site.key,
              &site.set, reinterpret_cast<JitObject*>(regs[s.box].data),
              &regs[in.b], line, col, dot.line, dot.col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_FieldsInit:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto& spec = c.field_layout_specs[in.b];
          culebra_runtime_object_fields_init(
              reinterpret_cast<JitObject*>(regs[in.a].data), &spec.shape,
              spec.keys.data(), static_cast<int64_t>(spec.keys.size()),
              spec.zeros.data(), spec.types.data(), spec.annotations.data());
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_FieldInit:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_run_field_init(
              reinterpret_cast<JitClosure*>(regs[in.a].data),
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_SelfMerge:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The raw slot keeps what the call delivered (a receiver, or the
          // sentinel); the merge is a +1 of its own.
          regs[in.a] = culebra_runtime_self_merge(
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data,
              reinterpret_cast<JitCell*>(regs[in.c].data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_TraitReset:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_trait_defaults_reset(
              reinterpret_cast<const char*>(c.consts[in.a].data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_TraitDefault:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          JitValue fn = regs[in.c];
          regs[in.c] = JitValue{TAG_NIL, 0};  // the registry takes the +1
          culebra_runtime_register_trait_default(
              reinterpret_cast<const char*>(c.consts[in.a].data),
              reinterpret_cast<const char*>(c.consts[in.b].data),
              reinterpret_cast<JitClosure*>(fn.data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_TraitReg:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_register_trait(
              reinterpret_cast<const char*>(c.consts[in.a].data),
              reinterpret_cast<const char*>(c.consts[in.b].data),
              reinterpret_cast<const char*>(c.consts[in.c].data));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_PosSnap:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          int64_t def = c.consts[in.b].data;
          regs[in.a] = JitValue{
              TAG_LONG, culebra_runtime_param_pos(in.c, def >> 32,
                                                  def & 0xffffffff)};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ChkTypeAt:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          if (in.d >= 0) {
            auto pos = _jit_unpack_pos(regs[in.d].data);
            line = pos.line;
            col = pos.col;
          }
          const JitValue& v = regs[in.a];
          _culebra_type_check(
              *c.type_sites[in.b], static_cast<int8_t>(v.tag), v.data,
              reinterpret_cast<const char*>(c.consts[in.c].data), line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ChkArg:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          const JitValue& v = regs[in.a];
          _culebra_type_check_param(
              *c.type_sites[in.b], static_cast<int8_t>(v.tag), v.data,
              reinterpret_cast<const char*>(c.consts[in.c].data), in.d, line,
              col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ArgTag:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The value already carries one of these tags — the check the
          // emitter put above it is what says so. Only the JIT has something
          // to gain (the constants it substitutes); here the assert is the
          // whole instruction, and it is compiled out of a release build.
          assert(_culebra_tag_set_has(static_cast<CulebraTagSet>(in.b),
                                      static_cast<int8_t>(regs[in.a].tag)) &&
                 "ArgTag past a check that did not settle the tag");
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_JumpIfFilled:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          ip = regs[in.a].tag == TAG_UNFILLED ? ip + 1 : code + in.b;
          break;
        } while (0);
        VM_NEXT();
      L_ArgsRest:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The caller's `+1` on each overflow argument moves into the
          // Array; run_frame left them alone for this chunk.
          int64_t from = c.arity;
          if (c.kwargs_rest_idx >= 0 &&
              !(c.kwargs_rest_idx < f->n_args &&
                f->args[c.kwargs_rest_idx].tag == TAG_KWREST))
            from = c.first_kw_only_idx >= 0 ? c.first_kw_only_idx
                                            : c.kwargs_rest_idx;
          regs[in.a] = JitValue{
              TAG_ARRAY, reinterpret_cast<int64_t>(
                             culebra_runtime_args_slice_to_array(
                                 f->args, from, f->n_args))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_KwRest:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The marked Object arrives already owned by this slot; anything
          // else means no keyword content reached the call.
          regs[in.a] =
              regs[in.a].tag == TAG_KWREST
                  ? JitValue{TAG_OBJECT, regs[in.a].data}
                  : JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(
                                             culebra_runtime_object_new())};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_RecEnter:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          int64_t d = culebra_runtime_recursion_enter();
          if (in.a) f->frame_depth = d;
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_RecLeave:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_recursion_leave();
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_NsGet:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          int8_t tag;
          int64_t data;
          try {
            culebra_runtime_namespace_get(
                reinterpret_cast<const char*>(c.consts[in.b].data), &tag,
                &data);
          } catch (culebra::CulebraError&) {
            // A library module's builder, which no call entered, failed (a
            // namespace an AOT binary did not link): this reference is its
            // site. The lowering's NsGet names only what the binary links.
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_reanchor(_jit_pack_pos(line, col));
            throw;
          }
          regs[in.a] = JitValue{tag, data};  // the resolver's +1
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_SetOpPos:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_set_op_pos(line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BoundPos:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_set_call_boundary(line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Disp:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (regs[in.b].tag == TAG_OBJECT) {  // a __str__'s entry site
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_set_op_pos(line, col);
          }
          regs[in.a] = JitValue{
              TAG_STRING,
              reinterpret_cast<int64_t>(culebra_runtime_value_to_display(
                  static_cast<int8_t>(regs[in.b].tag), regs[in.b].data))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Fmt:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          const char* spec = reinterpret_cast<const char*>(
              in.d ? regs[in.c].data : c.consts[in.c].data);
          regs[in.a] = JitValue{
              TAG_STRING,
              reinterpret_cast<int64_t>(culebra_runtime_format_value(
                  static_cast<int8_t>(regs[in.b].tag), regs[in.b].data, spec,
                  line, col))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_StrCat:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{
              TAG_STRING,
              reinterpret_cast<int64_t>(culebra_runtime_str_concat(
                  reinterpret_cast<const char*>(regs[in.b].data),
                  reinterpret_cast<const char*>(regs[in.c].data)))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Throw:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          JitValue v = regs[in.a];
          regs[in.a] = JitValue{TAG_NIL, 0};  // the +1 rides the carrier now
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_throw(static_cast<int8_t>(v.tag), v.data, line, col);
          break;  // unreachable — throw never returns
        } while (0);
        VM_NEXT();
      L_Rethrow:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          JitValue v = regs[in.a];
          regs[in.a] = JitValue{TAG_NIL, 0};  // the +1 leaves with the raise
          culebra_runtime_rethrow_caught(static_cast<int8_t>(v.tag), v.data,
                                         regs[in.b].data);
          break;  // unreachable
        } while (0);
        VM_NEXT();
      L_CaughtPos:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{TAG_LONG, culebra_runtime_get_thrown_pos()};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DeferMark:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = JitValue{TAG_LONG, culebra_runtime_defer_mark()};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DeferPush:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // Borrow: the runtime retains, the frame keeps its +1 (the
          // statement temp's sweep drops it).
          culebra_runtime_defer_push(static_cast<int8_t>(regs[in.a].tag),
                                     regs[in.a].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DeferRunTo:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_defer_run_to(regs[in.a].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ForOpen:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          for_open(regs + in.a, line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ForNext:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // A step raises positionless (a `has_next()` answer with no
          // truthiness, a protocol lost mid-walk); the interpreter reports
          // those at the statement it was running — baked into c/d at
          // compile time.
          culebra_runtime_set_op_pos(in.c, in.d);
          if (for_next(regs + in.a)) ++ip;
          else ip = code + static_cast<size_t>(in.b);
          break;
        } while (0);
        VM_NEXT();
      L_ForDispose:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          for_dispose(regs + in.a, in.d != 0, line, col);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ForPrep:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          int64_t step = regs[in.a + 2].data;
          if (step == 0) {
            // The runtime helper is the sole owner of this diagnostic
            // (rt_iter.inc.h); routing through it keeps the lanes identical.
            auto [line, col] = chunk_pos_at(c, VM_PC);
            culebra_runtime_range_step_check(step, line, col);
          }
          regs[in.a + 3] = JitValue{TAG_LONG, 0};
          ip = code + static_cast<size_t>(in.b);
          break;
        } while (0);
        VM_NEXT();
      L_ForLoop:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          RangeBounds rb{regs[in.a].data, regs[in.a + 1].data,
                         regs[in.a + 2].data, in.d != 0,
                         regs[in.a + 3].data != 0};
          if (rb.done()) {
            ++ip;
            break;
          }
          int64_t v = rb.take();
          regs[in.a] = JitValue{TAG_LONG, rb.cur};
          regs[in.a + 3] = JitValue{TAG_LONG, rb.exhausted ? 1 : 0};
          _culebra_value_release_impl(static_cast<int8_t>(regs[in.c].tag),
                                        regs[in.c].data);
          regs[in.c] = JitValue{TAG_LONG, v};
          ip = code + static_cast<size_t>(in.b);
          break;
        } while (0);
        VM_NEXT();
      L_Println:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The str walker inside raises a positionless ValueError on a
          // too-deep value; publish this row's position so the boundary
          // backfill lands there (the JIT's emit_output_call order).
          auto [line, col] = chunk_pos_at(c, VM_PC);
          culebra_runtime_set_op_pos(line, col);
          culebra_runtime_println(static_cast<int8_t>(regs[in.a].tag),
                                  regs[in.a].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ToFloat:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& v = regs[in.b];
          if (v.tag == TAG_FLOAT) {
            regs[in.a] = v;
          } else if (v.tag == TAG_LONG) {
            regs[in.a] = {TAG_FLOAT, _culebra_double_to_bits(
                                         static_cast<double>(v.data))};
          } else {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            regs[in.a] = culebra_runtime_to_float_any(
                static_cast<int8_t>(v.tag), v.data, line, col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_NsCall:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The position only on the throw path: every error the dispatch
          // raises is positioned by the line/col it is handed, so a
          // positionless call plus the backfill reports the same thing
          // without a positions-table search per call.
          try {
            regs[in.a] =
                culebra_runtime_ns_call(in.c, &regs[in.b], in.d, 0, 0);
          } catch (culebra::CulebraError& e) {
            auto [line, col] = chunk_pos_at(c, VM_PC);
            _jit_backfill_error_pos(e, line, col);
            throw;
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_Safepoint:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          if (culebra_g_wake.load(std::memory_order_relaxed))
            culebra::throw_if_interrupted();
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DropSuppress:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_set_drop_suppressed(static_cast<int8_t>(in.a));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_BArity:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          const JitValue& r = regs[in.a];
          for (const auto& arm : c.arity_checks[in.b]) {
            bool hit;
            if (arm.tag >= 0) {
              hit = r.tag == arm.tag;
            } else {
              auto* o = reinterpret_cast<JitObject*>(r.data);
              // A member of the receiver's own — a trait default included,
              // as a method of its class — binds the call by its own
              // signature, so the built-in's arity is not its business.
              hit = r.tag == TAG_OBJECT && object_takes_builtin_table(o) &&
                    !culebra_runtime_object_has_or_trait_default(
                        o, reinterpret_cast<const char*>(
                               c.consts[arm.name_k].data)) &&
                    (arm.tag == Chunk::kArityObj ||
                     culebra_runtime_is_iterator_shaped(o));
            }
            if (!hit) continue;
            culebra_runtime_throw_error(
                reinterpret_cast<const char*>(c.consts[arm.kind_k].data),
                reinterpret_cast<const char*>(c.consts[arm.msg_k].data),
                arm.line, arm.col);
          }
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_LazyNsReg:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          culebra_runtime_lazy_ns_register(
              reinterpret_cast<const char*>(c.consts[in.c].data),
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_FnHandle:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          regs[in.a] = culebra_runtime_fn_handle(
              static_cast<int8_t>(regs[in.b].tag), regs[in.b].data,
              reinterpret_cast<JitClosure*>(regs[in.c].data), &regs[in.d]);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_OwnedMark:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          f->marks[in.a] = owned_next_id();
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_OwnedExit:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          // The JIT's inline empty-region check (emit_owned_scope_exit).
          if (owned_hot().top_stamp > static_cast<uint64_t>(f->marks[in.a]))
            culebra_runtime_owned_scope_exit(f->marks[in.a]);
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ReplCell:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* nm = reinterpret_cast<const char*>(c.consts[in.b].data);
          regs[in.a] = JitValue{
              TAG_LONG,
              reinterpret_cast<int64_t>(repl_session().cell(nm))};
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_ReplBind:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto* nm = reinterpret_cast<const char*>(c.consts[in.b].data);
          repl_bind(nm, static_cast<ReplBindMode>(in.a), in.c != 0,
                    chunk_pos_at(c, VM_PC));
          ++ip;
          break;
        } while (0);
        VM_NEXT();
      L_DbgStmt:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          auto [line, col] = chunk_pos_at(c, VM_PC);
          auto& st = dbg_state();
          if (st.tracking && !st.frames.empty()) {
            auto& f = st.frames.back();
            f.pc = VM_PC;
            f.line = line;
            f.col = col;
          }
          ++ip;
          f->ip = ip;  // the hook may throw, and it runs past this statement
          if (st.hook) {
            st.hook(in.a != 0, line, col);
          } else if (in.a) {
            // Plain `--debug`, no session: the minimal break the JIT's
            // `debugger` compiles to (show the source, any input resumes).
            culebra_runtime_debugger_break(p.source_path.c_str(), line, col);
          }
          break;
        } while (0);
        VM_NEXT();
      L_Halt:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          return JitValue{TAG_NIL, 0};
        } while (0);
        VM_NEXT();
      L_GenStart:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          JitGenFrame* g =
              _jit_gen_frame_new(f->cls, c.gen_owned.data(), &gen_resume);
          g->regs.assign(regs, regs + c.num_slots);
          g->marks.assign(f->marks, f->marks + c.owned_depths);
          g->defer_base = culebra_runtime_defer_mark();
          g->jit.state = in.c;
          g->prog = &p;
          g->chunk = f->chunk_idx;
          g->pc = VM_PC + 1;
          // The values moved: nothing of them is this window's any more,
          // and the frame object is what the collector reads them through.
          std::memset(regs, 0,
                      static_cast<size_t>(c.num_slots) * sizeof(JitValue));
          JitValue rv = _jit_gen_iterator(g);
          if (c.counts_frame) culebra_runtime_recursion_leave();
          if (!f->parent) return rv;
          top = f = leave_inline(f, rv);
          goto reenter;
        } while (0);
        VM_NEXT();
      L_Yield:
        do {
          [[maybe_unused]] const Insn& in = *ip;
          JitValue rv = regs[in.a];
          regs[in.a] = JitValue{TAG_NIL, 0};
          ++ip;
          f->ip = ip;
          f->yielded = true;
          if (c.counts_frame) culebra_runtime_recursion_leave();
          return rv;
        } while (0);
        VM_NEXT();
#undef VM_PC
    }
#undef VM_NEXT
  }
};

// The executor lane for a loader's module list: what `--vm` runs, and the
// twin of run_modules_via_llvm (vm_lowering.h) for the consumer that only
// wants the program run. A consumer whose closures outlive the run compiles
// it itself and keeps it (RetainedProgram below, `culebra dap --vm`).
inline void run_modules(const std::vector<LoadedModule>& modules,
                        Debug dbg = Debug::Off) {
  if (modules.empty()) return;
  auto prog = Compiler::compile_modules(modules, dbg);
  Exec::run(prog);
}

// A program and everything its compilation read. Chunks intern their own
// string constants, but a closure the program built reaches its bytecode
// through a descriptor pointing into the program, so a session that can call
// the closure later must keep the program — and the source and AST it was
// compiled from — alive too.
struct RetainedProgram {
  std::shared_ptr<std::string> source;  // null when the AST has no file
  std::shared_ptr<peg::Ast> ast;
  std::unique_ptr<VmProgram> prog;
};

// The session-lifetime owner of retained programs: every program a line
// compiled stays alive until no retained closure can be called again.
class RetainedRuns {
 public:
  RetainedProgram& keep(std::shared_ptr<std::string> source,
                        std::shared_ptr<peg::Ast> ast,
                        std::unique_ptr<VmProgram> prog) {
    return runs_.emplace_back(
        RetainedProgram{std::move(source), std::move(ast), std::move(prog)});
  }

  bool holds(const VmProgram* p) const {
    return std::ranges::any_of(
        runs_, [p](const RetainedProgram& r) { return r.prog.get() == p; });
  }

 private:
  std::deque<RetainedProgram> runs_;
};

}  // namespace culebra::vm
