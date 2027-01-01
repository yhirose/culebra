#pragma once

// Core extern "C" runtime both compiled lanes call — the executor directly,
// the LLVM lowering through emitted calls: printing, errors,
// throw/defer machinery, type checks, numeric / array / set / tuple /
// tensor / object runtime, and @packable SharedBuffer views.
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.

// Bitcast the i64 payload of a Float JitValue back to double.
inline double _culebra_float_to_double(int64_t data) {
  double d;
  std::memcpy(&d, &data, sizeof(d));
  return d;
}

inline int64_t _culebra_double_to_bits(double d) {
  int64_t i;
  std::memcpy(&i, &d, sizeof(i));
  return i;
}

// Coerce a numeric JitValue (Long or Float) to double. Any other tag
// throws a terse TypeError — callers that have the operator + both tags
// (the arithmetic helpers below) should guard with `_arith_guard_numeric`
// first so the user sees the detailed `cannot apply 'op' to L and R`.
inline double _culebra_coerce_num(int8_t tag, int64_t data, int64_t line = 0,
                                  int64_t col = 0) {
  if (tag == TAG_LONG) return static_cast<double>(data);
  if (tag == TAG_FLOAT) return _culebra_float_to_double(data);
  culebra::throw_type_mismatch("Long or Float", _culebra_tag_name(tag), line,
                               col);
}

// A Long above this lands on a double unchanged, so promoting it is exact and
// the fast arms both engines keep may answer the pair themselves.
inline constexpr int64_t _culebra_promotion_exact_max = int64_t(1) << 53;

// Whether promoting to double answers this pair exactly: two Floats, or a
// Long inside the window above. The fast arm of each engine's comparison asks
// this, so the two arms cannot drift apart.
inline bool _culebra_promotion_exact(int8_t t1, int64_t d1, int8_t t2,
                                     int64_t d2) {
  if (t1 == TAG_FLOAT && t2 == TAG_FLOAT) return true;
  const bool long_left = t1 == TAG_LONG && t2 == TAG_FLOAT;
  const bool long_right = t1 == TAG_FLOAT && t2 == TAG_LONG;
  if (!long_left && !long_right) return false;
  const int64_t i = long_left ? d1 : d2;
  return i <= _culebra_promotion_exact_max &&
         i >= -_culebra_promotion_exact_max;
}

// A Long against a Float, exactly, as a sign: -1/0/+1 for i<d, i==d, i>d, and
// the NaN itself when d is one, which makes every comparison against it false
// the way IEEE does. Promoting the Long instead loses the bits past 2^53 that
// tell two Longs apart, which costs `==` its transitivity -- 2^53 and 2^53+1
// promote onto the same double, so both equal it while differing.
inline double _culebra_long_cmp_double(int64_t i, double d) {
  if (culebra::double_fits_long(d)) {
    const int64_t ti = static_cast<int64_t>(d);  // toward zero; in range: exact
    if (i != ti) return i < ti ? -1.0 : 1.0;
    const double td = static_cast<double>(ti);  // past 2^53 d has no fraction
    return d == td ? 0.0 : (d > td ? -1.0 : 1.0);
  }
  if (d != d) return d;                 // NaN, off the common path
  return d < 0 ? 1.0 : -1.0;            // an infinity, or past int64's range
}

// The same for a mixed pair given as two tagged values, oriented left to
// right. One side is the Long: the tags differ and both are numeric.
inline double _culebra_num_cross_cmp(int8_t t1, int64_t d1, int8_t t2,
                                     int64_t d2) {
  const bool long_left = t1 == TAG_LONG;
  const double c = _culebra_long_cmp_double(
      long_left ? d1 : d2, _culebra_float_to_double(long_left ? d2 : d1));
  return long_left ? c : -c;
}

// Throw the canonical `cannot apply 'op' to L and R` when either operand
// is non-numeric, after special-method dispatch has already declined.
// Single source for every arithmetic helper's type error, with location.
// Borrow-contract: never touches the operands' refs — each caller arms a
// `JitUnwindRelease` over its whole body, which is the sole releaser of the
// codegen-owned operand temps on this throw (callee-cleans-on-throw).
inline void _arith_guard_numeric(const char* op, int8_t lt, int8_t rt,
                                 int64_t line, int64_t col) {
  bool ln = (lt == TAG_LONG || lt == TAG_FLOAT);
  bool rn = (rt == TAG_LONG || rt == TAG_FLOAT);
  if (ln && rn) return;
  culebra::throw_arith_type_error(op, _culebra_tag_name(lt),
                                  _culebra_tag_name(rt), line, col);
}

// A Function the runtime calls (or keeps for a walk) without the caller's
// `+1`: a method it looked up by name or protocol, a callback it was handed.
// The rule (docs/internals/vm.md §5.3) is CPython's for a borrowed reference:
// whoever calls or keeps a Function it does not own a count of takes one,
// unless what holds it can neither change nor die under the call. A method
// replaced in its own slot while it runs, or a trait default whose trait is
// declared again, lives exactly as long as this handle.
//
// Three ways in, named for where the Function comes from:
//   adopt(fn) — the `+1` is already ours (a probe answered it, a callback was
//               handed over); released here.
//   hold(fn)  — borrowed from a holder that can change under the call (an
//               instance's own slot, the trait default table, a user array);
//               retained here.
//   lend(fn)  — borrowed from a holder that cannot (a class meta: its methods
//               are fixed once declared, and the call's own `self` keeps the
//               instance, and so the meta, alive until the call returns).
// There is no implicit conversion from a temporary: `auto* f = lookup(...)`
// would let the count go at the end of the statement.
class JitHeldMethod {
 public:
  JitHeldMethod() = default;
  static JitHeldMethod adopt(JitClosure* fn) { return JitHeldMethod(fn, true); }
  static JitHeldMethod hold(JitClosure* fn) {
    if (fn) culebra_runtime_value_retain(TAG_FUNC, reinterpret_cast<int64_t>(fn));
    return JitHeldMethod(fn, true);
  }
  static JitHeldMethod lend(JitClosure* fn) { return JitHeldMethod(fn, false); }
  JitHeldMethod(JitHeldMethod&& o) noexcept : fn_(o.fn_), owned_(o.owned_) {
    o.owned_ = false;
  }
  JitHeldMethod& operator=(JitHeldMethod&& o) noexcept {
    if (this != &o) {
      reset();
      fn_ = o.fn_;
      owned_ = o.owned_;
      o.owned_ = false;
    }
    return *this;
  }
  JitHeldMethod(const JitHeldMethod&) = delete;
  JitHeldMethod& operator=(const JitHeldMethod&) = delete;
  ~JitHeldMethod() { reset(); }

  JitClosure* get() const& { return fn_; }
  JitClosure* get() const&& = delete;
  JitClosure* operator->() const { return fn_; }
  operator JitClosure*() const& { return fn_; }
  operator JitClosure*() const&& = delete;
  explicit operator bool() const { return fn_ != nullptr; }
  // Whether this handle keeps a count: only a lent Function is reachable from
  // something else (its meta) while the call runs.
  bool holds() const { return owned_; }
  // A +1 for whoever keeps the Function past this handle (a cell, a cursor
  // slot that releases it later): ours handed on, or a fresh one for a lent
  // Function. The handle is empty afterwards.
  JitClosure* take() {
    if (fn_ && !owned_)
      culebra_runtime_value_retain(TAG_FUNC, reinterpret_cast<int64_t>(fn_));
    owned_ = false;
    return std::exchange(fn_, nullptr);
  }
  // take() as a value: the Function at +1, or nil for an empty handle.
  JitValue take_value() {
    if (!fn_) return {TAG_NIL, 0};
    return {TAG_FUNC, reinterpret_cast<int64_t>(take())};
  }

 private:
  JitHeldMethod(JitClosure* fn, bool owned) : fn_(fn), owned_(fn && owned) {}
  void reset() {
    if (!owned_) return;
    owned_ = false;
    _culebra_value_release_impl(TAG_FUNC, reinterpret_cast<int64_t>(fn_));
  }
  JitClosure* fn_ = nullptr;
  bool owned_ = false;
};

// Whether comparing this value can run user code (a Set member's `eq`, an
// entry value's `==`): an Object can define it, and a container can hold one.
inline bool _member_reaches_user_code(int8_t tag) {
  return tag == TAG_OBJECT || tag == TAG_ARRAY || tag == TAG_TUPLE ||
         tag == TAG_SET;
}

// Whether `pred` holds for every member of `s` (with the hash it is stored
// under), stopping at the first that it does not. The walk is by index, since
// a user `eq` run by the probe may grow the vector, and holds a member such a
// probe could drop the set's own ref to.
template <class Pred>
inline bool _set_all(JitSet* s, Pred&& pred) {
  for (size_t i = 0; i < s->members.size(); i++) {
    JitHashedKey m = s->members[i];
    auto held = _member_reaches_user_code(m.value().tag)
                    ? JitOwnedVal::from_borrowed(m.value())
                    : JitOwnedVal(TAG_NIL, 0);
    if (!pred(m)) return false;
  }
  return true;
}

template <class F>
inline void _set_walk(JitSet* s, F&& f) {
  _set_all(s, [&](const JitHashedKey& m) {
    f(m);
    return true;
  });
}

// `==`'s one rule (_culebra_value_equal, with the walk behind it, further
// down — past the helpers it dispatches through). The definition sits inside
// this file's `extern "C"` block, so the declaration carries that linkage too.
extern "C" {
[[gnu::always_inline]] inline bool _culebra_value_equal(int8_t t1, int64_t d1,
                                                        int8_t t2, int64_t d2);
}

// The four ordering operators, as the one parameter of `<`'s rule
// (_culebra_value_order, further down — past the helpers it dispatches
// through).
enum class Ord : uint8_t { Lt, Le, Gt, Ge };

// What `op` answers for two doubles — false for all four with a NaN on either
// side — and, against 0.0, for a three-way result.
[[gnu::always_inline]] inline bool _ord_holds(Ord op, double a, double b) {
  switch (op) {
    case Ord::Lt: return a < b;
    case Ord::Le: return a <= b;
    case Ord::Gt: return a > b;
    default:      return a >= b;
  }
}

// The last step of the rule: two values with no parts. Nil is a special case:
// `nil op nil` always returns false (ordering on `nil` is not defined).
// Cross-type numeric (Long↔Float) is answered exactly, not through a
// promotion. Only _culebra_value_order calls this.
[[gnu::always_inline]] inline bool _culebra_scalar_order(
    Ord op, int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line,
    int64_t col) {
  // Two strings order by bytes, either flavor against either, as `==`
  // compares them.
  auto str_order = [&] {
    auto c = _culebra_str_view(t1, d1).compare(_culebra_str_view(t2, d2));
    return _ord_holds(op, double(c), 0.0);
  };
  // Cross-type (other than Long/Float and String/StringView) and
  // same-type-unorderable (Array/Set/...) both raise the canonical "cannot
  // compare L and R". == stays structural on its own path.
  if (t1 != t2) {
    if ((t1 == TAG_LONG || t1 == TAG_FLOAT) &&
        (t2 == TAG_LONG || t2 == TAG_FLOAT)) {
      return _ord_holds(op, _culebra_num_cross_cmp(t1, d1, t2, d2), 0.0);
    }
    if ((t1 == TAG_STRING || t1 == TAG_STRINGVIEW) &&
        (t2 == TAG_STRING || t2 == TAG_STRINGVIEW))
      return str_order();
    culebra::throw_compare_type_error(_culebra_tag_name(t1),
                                      _culebra_tag_name(t2), line, col);
  }
  switch (t1) {
    case TAG_NIL: return false;
    case TAG_BOOL: return _ord_holds(op, double(d1 != 0), double(d2 != 0));
    case TAG_LONG:
      // Exact: past 2^53 two Longs a unit apart round to one double.
      return _ord_holds(op, double((d1 > d2) - (d1 < d2)), 0.0);
    case TAG_FLOAT:
      return _ord_holds(op, _culebra_float_to_double(d1),
                        _culebra_float_to_double(d2));
    case TAG_STRING:
    case TAG_STRINGVIEW: return str_order();
    default:
      culebra::throw_compare_type_error(_culebra_tag_name(t1),
                                        _culebra_tag_name(t2), line, col);
  }
}

// The namespace functions a direct `Math.f(args)` compiles to Op::NsCall
// (vm.h's nsfn_specs names them, stdlib_rt.h's culebra_runtime_ns_call
// dispatches over them, jit.h's emit_ns_call inlines the Float family).
// Declared here, on the layer every consumer includes.
enum class NsFn : uint8_t {
  MathAbs,
  MathMin,
  MathMax,
  MathPow,
  MathSign,
  MathClamp,
  MathWrap,
  MathLog,
  MathExp,
  MathSqrt,
  MathSin,
  MathCos,
  MathTan,
  MathAsin,
  MathAcos,
  MathAtan,
  MathAtan2,
  MathFloor,
  MathCeil,
  MathRound,
  MathF32,
  MathLog2,
};

// Stamp a position onto a still-positionless error. Re-notes the pending
// carrier, which is what a catch pad reads for the error Object's line/col.
// (_jit_backfill_op_pos below is the same rule against the published op
// position, minus the re-note — its consumers are the exception boundaries.)
inline void _jit_backfill_error_pos(culebra::CulebraError& e, int64_t line,
                                    int64_t col) {
  if (e.line != 0 || e.col != 0) return;
  e.line = line;
  e.col = col;
  culebra::culebra_note_pending_error(e);
}

// Run `op` and give whatever positionless error it raises the position (line,
// col). The interpreter backfills at its eval boundary; compiled code has no
// such boundary, so a call class whose helpers throw with no location (hashing,
// a native handle method) wraps itself here instead. (Templates need C++
// linkage, so this sits outside the extern "C" block below.)
template <class F>
inline auto _jit_at_pos(int64_t line, int64_t col, F&& op) -> decltype(op()) {
  try {
    return op();
  } catch (culebra::CulebraError& e) {
    _jit_backfill_error_pos(e, line, col);
    throw;
  }
}

// Per-argument source positions for an indirect (as-value) ns-method call.
// 64 covers any realistic positional arity; args past the cap fall back to
// the call-site position (a known, deterministic divergence from interp,
// which has no cap — see the typed-param position notes).
inline constexpr int _JIT_ARGPOS_MAX = 64;

// What a call frame publishes and counts, in ONE thread-local object rather
// than one variable each.
//
// Mach-O has no initial-exec TLS model, so every `thread_local` an entry
// touches is its own _tlv_get_addr call into dyld — and set_call_positions,
// which runs on every call that has arguments, used to reach twelve of them.
// Measured on a one-line function called in a loop, that was 42% of the whole
// 64 ns call; the recursion counter and the other publishers added more. One
// object is one lookup, and it took the call to 40 ns without changing a
// single value any of these fields holds.
//
// constinit is load-bearing, not decoration: a thread_local with dynamic
// initialization emits a "TLS init function" in every TU that declares it —
// a duplicate definition to PE's ld, and a reference lld's COFF link resolved
// to zero when a feature archive borrowed one (check_rt_archive_tls.sh).
struct JitOwnedStack;
struct JitThreadState {
  // Culebra frames open on this thread — the recursion guard's counter
  // (the current Runtime's recursion_limit is the bound). Here rather than
  // beside the limit because the prologue that increments it has just
  // published the call site above, and one object is one lookup.
  int64_t depth = 0;
  // The depth below which a frame's entry needs no other check: the current
  // Runtime's limit, capped at the default, past which a frame also asks the
  // native stack (_jit_recursion_check). Zero until the first frame on this
  // thread, and again after every Runtime switch, so that frame computes it.
  // Right after `depth`, so the prologue reads the two with one load pair
  // (AArch64 ldp; x86 folds the load into the compare) and the check costs
  // the instructions a constant limit did.
  int64_t depth_gate = 0;
  // The current Runtime's owned-resource stack (rt_owned.inc.h), cached so a
  // frame's scope entry and exit read it through this object rather than
  // through the Runtime's own thread-local. Null until the first frame on
  // this thread asks, and again after every Runtime switch
  // (culebra_runtime_thread_state below re-resolves it).
  JitOwnedStack* owned = nullptr;

  // The operation currently executing, published by the JIT right before a
  // fallible runtime call whose helper raises a *positionless* CulebraError
  // (the value-neutral lib helpers in tensor.h / regex.h / ... throw with no
  // line/col). This is the JIT/AOT mirror of the interpreter's eval()
  // boundary, which stamps the location of the node it evaluates: the interp
  // walks nodes so position is implicit, whereas compiled code must publish
  // it. The three points where a runtime error leaves compiled control —
  // `culebra_runtime_try_translate` (caught), `JIT::exec` (--jit uncaught),
  // and `culebra_aot_bootstrap` (AOT uncaught) — backfill a positionless
  // error from here, so a helper that forgets to carry a location still comes
  // out symmetric instead of position-less. New fallible call classes opt in
  // by publishing here (see `emit_set_op_pos`); the consume side is universal.
  int64_t op_line = 0, op_col = 0;

  // The call site (set_call_site below).
  int64_t call_line = 0, call_col = 0;

  // The call's BOUNDARY position — where the interp's eval() would stamp a
  // positionless error escaping this call: the call's own chain node. For a
  // direct or through-value call that IS the call site, so set_call_site
  // defaults it there; a UFCS site publishes the chain head as a pending
  // override first (set_call_boundary), which the next set_call_site
  // consumes. The ns dispatch's final positionless backfill reads this pair
  // instead of the call site — its explicit errors (arity, param types) keep
  // reporting at the call site, interp's two-channel split.
  int64_t boundary_line = 0, boundary_col = 0;
  int64_t pending_boundary_line = 0, pending_boundary_col = 0;

  // The FIRST argument of an indirect closure call, stored just before the
  // call (alongside the call site). A stdlib method used as a value
  // (`let f = FS.read; f(5)`) reaches its arg0 type check through the closure
  // ABI, which carries no per-arg position; the ns-method dispatch reads this
  // so the error points at the argument like the interp binder, not at the
  // call site. Set on every indirect call (defaults to the call site when
  // there is no argument), so it is never stale.
  int64_t arg0_line = 0, arg0_col = 0;

  // A higher-order call's callback ARGUMENT, stored by the JIT right before a
  // HOF runtime call (after the argument is evaluated). A non-Function
  // callback is reported here, matching the interp's typed-param check, which
  // attributes "parameter '<name>' expects Function" to the argument's
  // location — distinct from the call site, which carries the HOF *call* site
  // for a callback's own per-element throw.
  int64_t callback_line = 0, callback_col = 0;

  // Per-argument positions, threaded by the indirect-call codegen so a
  // wrong-typed argument is rejected at that argument's position with the
  // interp binder's wording ("parameter '<name>' expects <T>"), exactly like
  // a direct call. `argpos_n` is the count; 0 means "no per-arg positions" —
  // a HOF callback path, where set_call_site reset it and the dispatch's
  // body-coercion arg0 check runs instead (matching interp's callback
  // wording).
  int argpos_n = 0;
  int64_t argpos_line[_JIT_ARGPOS_MAX] = {};
  int64_t argpos_col[_JIT_ARGPOS_MAX] = {};

  // The last answer culebra_runtime_multifn_self gave: a recursive body asks
  // the same question on every call. The current Runtime's uplink table is
  // the truth; every write to it drops this (_jit_multifn_uplink_set/erase),
  // and so does a Runtime switch, since the table is per Runtime.
  JitClosure* mf_body = nullptr;
  JitClosure* mf_dispatcher = nullptr;

  // The innermost `==` walk open on this thread (JitEqWalk).
  struct JitEqWalk* eq_walk = nullptr;

  // Open while a message's rebuild puts a key in (JitDeCtx::put_member,
  // conc/sendable.h): key equality then asks no program code.
  int keys_distinct = 0;
};
inline constinit thread_local JitThreadState _jit_thread;

inline bool _jit_keys_distinct() { return _jit_thread.keys_distinct > 0; }
static_assert(offsetof(JitThreadState, depth) == 0 &&
                  offsetof(JitThreadState, depth_gate) == 8 &&
                  offsetof(JitThreadState, owned) == 16,
              "compiled code GEPs these three fields directly; the "
              "prologue's depth check reads the first two as one pair");

extern "C" {
// The frame's one thread-local lookup. A compiled function fetches this
// pointer in its prologue and reaches the recursion counter, the owned
// stack's hot fields and the call-site publishers through it, where each of
// those used to be its own runtime call and its own _tlv_get_addr. The
// owned-stack cache is dropped on every Runtime switch (RuntimeTls::on_switch)
// and re-resolved here, on the next frame's entry.
inline void _jit_thread_forget_runtime() {
  _jit_thread.owned = nullptr;
  _jit_thread.mf_body = nullptr;
  _jit_thread.depth_gate = 0;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitThreadState* culebra_runtime_thread_state() {
  auto& ts = _jit_thread;
  if (!ts.owned) {
    ts.owned = &_jit_owned_stack();
    culebra::_culebra_rt.on_switch = &_jit_thread_forget_runtime;
  }
  return &ts;
}

// Publish the current op's source position: for the positionless-error
// backfill (see `_jit_thread.op_line`), and as the site of a closure the
// runtime enters on its own below it (JitBorrowedCallSite).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_op_pos(
    int64_t line, int64_t col) {
  _jit_thread.op_line = line;
  _jit_thread.op_col = col;
}
}  // extern "C"

// An error's position as a catch pad or an engine boundary reports it: a
// positionless one takes the published op position, after the fact, so a
// library one is none — the frame that published it may have returned long
// before the error arrived (vm.md §6.2).
inline culebra::LineCol _jit_backfilled_op_pos(int64_t line, int64_t col) {
  if (line != 0 || col != 0) return {line, col};
  if (culebra::is_library_line(_jit_thread.op_line)) return {0, 0};
  return {_jit_thread.op_line, _jit_thread.op_col};
}

// Stamp the published op position onto a positionless runtime error. Shared by
// the three exception boundaries above.
inline void _jit_backfill_op_pos(culebra::CulebraError& e) {
  auto [line, col] = _jit_backfilled_op_pos(e.line, e.col);
  e.line = line;
  e.col = col;
}

// culebra::pack_pos, under the names the runtime uses: a runtime call's
// return (param_pos), a rodata entry (the codegen's .argpos array). (C++
// aggregate return, so outside the extern "C" block below; JIT'd code never calls these.)
using _JitPos = culebra::LineCol;
inline int64_t _jit_pack_pos(int64_t line, int64_t col) {
  return culebra::pack_pos(line, col);
}
inline _JitPos _jit_unpack_pos(int64_t packed) {
  return culebra::unpack_pos(packed);
}

// The call being made: where a native method reports, and what an iterator it
// makes reports its steps at.
inline _JitPos _jit_call_site() {
  return {_jit_thread.call_line, _jit_thread.call_col};
}

// Where a positional parameter's type error points: the argument's own
// position when the call site published one, the first argument's when it is
// argument zero of an indirect call, and the call site otherwise. The native
// thunks and the wrap.h binder both answer it this way.
inline _JitPos _jit_arg_pos(int i) {
  if (i >= 0 && i < _jit_thread.argpos_n)
    return {_jit_thread.argpos_line[i], _jit_thread.argpos_col[i]};
  if (i == 0) return {_jit_thread.arg0_line, _jit_thread.arg0_col};
  return _jit_call_site();
}

// Trait-conformance arity for a method slot: the widest overload if `cls`
// is a multimethod dispatcher, else its own arity. Defined after the
// multimethod registry below; declared here (outside the extern "C" block)
// for the conformance walk, which needs it before that definition.
inline size_t _jit_dispatcher_max_arity(JitClosure* cls);

extern "C" {

// Forward decl; the `__str__` dispatcher lives alongside the other
// special-method helpers further down (it returns std::optional<std::string>,
// so it needs full C++ linkage — can't be declared inside the
// enclosing extern "C" block).
inline std::optional<std::string> _try_str_special(int8_t type, int64_t data);

// Forward decls used by `culebra_runtime_hash_any` and the
// `_jit_object_user_*` helpers (defined alongside the other special-
// method helpers further down).
inline std::optional<JitValue> _try_special_unary(int8_t t, int64_t d,
                                                  Special s, int64_t line = 0,
                                                  int64_t col = 0);
inline const JitObjectEntry* _find_property(JitObject* obj,
                                            JitKeyName key);

// The `inspect` repr (top-level strings quoted) as a binary-safe string — no
// trailing newline. Shared by IO.inspect (→ stdout) and IO.einspect
// (→ stderr) so the two format identically.
inline std::string _culebra_inspect_repr(int8_t type, int64_t data) {
  if (auto s = _try_str_special(type, data)) return *s;
  switch (type) {
    case TAG_NIL:  return "nil";
    case TAG_BOOL: return data ? "true" : "false";
    case TAG_LONG: return std::to_string(data);
    case TAG_STRING: {
      auto* p = reinterpret_cast<const char*>(data);
      std::string r = "'";
      r.append(p, _str_len(p));
      return r += "'";
    }
    case TAG_STRINGVIEW: {
      auto* v = reinterpret_cast<const JitStringView*>(data);
      std::string r = "'";
      r.append(v->ptr, v->len);
      return r += "'";
    }
    case TAG_ARRAY:
    case TAG_OBJECT:
    case TAG_FLOAT:
    case TAG_TENSOR:
    case TAG_TUPLE:
    case TAG_SET:
    case TAG_FUNC:
      return _culebra_value_to_str_impl(type, data);
    default:
      return "[unknown]";
  }
}

inline void _culebra_inspect_to(std::ostream& os, int8_t type, int64_t data) {
  auto r = _culebra_inspect_repr(type, data);
  os.write(r.data(), static_cast<std::streamsize>(r.size()));
  os << std::endl;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_inspect(int8_t type,
                                                       int64_t data) {
  _culebra_inspect_to(culebra::program_out(), type, data);
}

// `IO.einspect` — inspect to stderr.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_einspect(int8_t type,
                                                             int64_t data) {
  _culebra_inspect_to(std::cerr, type, data);
}

// str_display equivalent for an uncaught throw value: a top-level String /
// StringView prints raw (it's the error message), everything else uses the
// repr form. Matches the interp's `Value::str_display` (raw string, else
// `str()`), so `throw "boom"` → `uncaught: boom` on both backends. Note it
// does NOT honor `__str__` — the interp's uncaught path uses plain
// str_display, not the _with_special variant, so value_to_display (which
// does honor __str__) is deliberately not reused here.
inline std::string _culebra_uncaught_display(int8_t type, int64_t data) {
  if (type == TAG_STRING) {
    auto* p = reinterpret_cast<const char*>(data);
    return std::string(p, _str_len(p));
  }
  if (type == TAG_STRINGVIEW) {
    auto* v = reinterpret_cast<const JitStringView*>(data);
    return std::string(v->ptr, v->len);
  }
  return _culebra_value_to_str_impl(type, data);
}

// For interpolation / print / to_string: strings unquoted, Objects
// with `__str__` return their custom form.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_value_to_display(
    int8_t type, int64_t data) {
  if (auto s = _try_str_special(type, data)) return _culebra_heap_str(*s);
  if (type == TAG_STRING) return reinterpret_cast<const char*>(data);
  if (type == TAG_STRINGVIEW) {
    auto* v = reinterpret_cast<const JitStringView*>(data);
    return _culebra_heap_str(std::string_view(v->ptr, v->len));
  }
  return _culebra_heap_str(_culebra_value_to_str_impl(type, data));
}

// `IO.eprint` — print (raw display, no newline) to stderr. Defined after
// value_to_display since it reuses that display formatting.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_eprint(int8_t type,
                                                              int64_t data) {
  std::cerr << culebra_runtime_value_to_display(type, data);
}

// `IO.eprintln` — print (raw display) + newline to stderr.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_eprintln(int8_t type,
                                                                int64_t data) {
  std::cerr << culebra_runtime_value_to_display(type, data) << std::endl;
}

// `"{x:spec}"` interpolation format. Mirrors interp's apply_format_spec:
// numeric values honor the spec's type char, everything else formats its
// display string. Returns a heap string (leaked for program lifetime,
// like other interpolation pieces).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_format_value(
    int8_t type, int64_t data, const char* spec_cstr, int64_t line,
    int64_t col) {
  culebra_runtime_set_op_pos(line, col);  // a __str__'s entry site
  std::string_view spec(spec_cstr);
  if (spec.empty()) return culebra_runtime_value_to_display(type, data);
  if (type == TAG_LONG) {
    if (culebra::format_spec_wants_float(spec))
      return _culebra_heap_str(culebra::format_value_double(
          static_cast<double>(data), spec, line, col));
    return _culebra_heap_str(culebra::format_value_long(data, spec, line, col));
  }
  if (type == TAG_FLOAT) {
    double d;
    std::memcpy(&d, &data, sizeof d);
    if (culebra::format_spec_wants_int(spec))
      return _culebra_heap_str(culebra::format_value_long(
          culebra::double_to_long(d, line, col), spec, line, col));
    return _culebra_heap_str(culebra::format_value_double(d, spec, line, col));
  }
  return _culebra_heap_str(culebra::format_value_string(
      culebra_runtime_value_to_display(type, data), spec, line, col));
}

// A Long-valued own slot, or nullopt when absent / not a Long.
inline std::optional<int64_t> _jit_long_slot(const JitObject* obj,
                                             JitKeyName name) {
  auto v = _jit_slot_or_nil(obj, name);
  if (v.tag != TAG_LONG) return std::nullopt;
  return v.data;
}
// A String-valued own slot, or nullopt when absent / not a String.
inline std::optional<std::string_view> _jit_string_slot(const JitObject* obj,
                                                        JitKeyName name) {
  auto v = _jit_slot_or_nil(obj, name);
  if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW) return std::nullopt;
  return _culebra_str_view(v.tag, v.data);
}
// The two names an instance answers to, both read from the meta it reaches
// through `proto`: the class (empty when the object has none) and, on a
// variant only, its parent enum (nullopt for anything else). Nothing derives
// either from an own slot any more, which is what makes them unforgeable —
// an object cannot be given a meta by writing to it.
inline std::string_view _jit_derived_class_tag(JitObject* obj) {
  const char* meta = _jit_meta_class_name(obj);
  return meta ? std::string_view(meta) : std::string_view{};
}
inline std::optional<std::string_view> _jit_enum_name(JitObject* obj) {
  const char* meta = _jit_meta_enum_name(obj);
  if (!meta) return std::nullopt;
  return std::string_view(meta);
}
// Whether `name` is one of those two names.
inline bool _jit_answers_to(JitObject* obj, std::string_view name) {
  auto cls = _jit_derived_class_tag(obj);
  auto en = _jit_enum_name(obj);
  return (!cls.empty() && cls == name) || (en && *en == name);
}

// `hash(v)` builtin runtime entry. Routes Object to a user-defined
// `hash()` method (Hashable + Eq structural conformance) or a variant's
// derived hash; primitives go through JitHashedKey::of — the hash Object and
// Set keys are stored with. Throws on unhashable inputs (Array / Set / Function /
// Tensor, Object without `hash`). Returns a raw int64 (Long payload).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_hash_any(
    int8_t type, int64_t data, int64_t line, int64_t col) {
  if (_jit_is_desc(type, data)) {
    JitValue x = _jit_desc_value(data);
    return culebra_runtime_hash_any(x.tag, x.data, line, col);
  }
  if (type == TAG_OBJECT) {
    culebra_runtime_set_op_pos(line, col);  // a `hash()`'s entry site
    auto r = _try_special_unary(type, data, Special::Hash);
    if (!r) {
      if (auto h = _jit_enum_variant_hash(reinterpret_cast<JitObject*>(data)))
        return *h;
      _jit_throw_unhashable({type, data}, line, col);
    }
    if (r->tag != TAG_LONG) {
      _culebra_value_release_impl(r->tag, r->data);
      throw culebra::CulebraError("TypeError",
                                  "hash() must return Long",
                                  static_cast<int>(line),
                                  static_cast<int>(col));
    }
    return r->data;
  }
  // Primitives go through the same hash that JitObject's AnyKeyMap uses;
  // unhashable inputs (Array / Set / Function / Tensor) throw there — but
  // positionless, since the container use has no call site. Backfill the
  // call-site line/col so `hash([1,2])` and `[1,2].hash()` carry a position
  // like the interp.
  return _jit_at_pos(line, col, [&] {
    return static_cast<int64_t>(JitHashedKey::of(JitValue{type, data}).hash());
  });
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_concat(
    const char* a, const char* b) {
  auto la = _str_len(a);
  auto lb = _str_len(b);
  char* r = _str_alloc(la + lb);
  std::memcpy(r, a, la);
  std::memcpy(r + la, b, lb);
  return r;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_str_eq(const char* a,
                                                         const char* b) {
  uint64_t la = _str_len(a), lb = _str_len(b);
  return la == lb && std::memcmp(a, b, la) == 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int32_t culebra_runtime_str_cmp(const char* a,
                                                             const char* b) {
  // Lexicographic over min length, then shorter-first — matches
  // std::string_view::compare and the interpreter's std::string ordering.
  return static_cast<int32_t>(_str_sv(a).compare(_str_sv(b)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_destructure_mismatch(int64_t line, int64_t col) {
  culebra::throw_destructure_mismatch_at(line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_immutable_assign(const char* name, int64_t line, int64_t col) {
  culebra::throw_immutable_assign_at(name ? name : "", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_unknown_kwarg(const char* name, int64_t line, int64_t col) {
  culebra::throw_unknown_kwarg_at(name ? name : "", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_missing_required_arg(const char* name, int64_t line, int64_t col) {
  culebra::throw_missing_required_arg_at(name ? name : "", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_throw_error(const char* kind, const char* msg,
                             int64_t line, int64_t col) {
  culebra::throw_runtime_error_at(kind ? kind : "", msg ? msg : "",
                                   line, col);
}

// Loop safepoint slow path. The JIT/AOT loop backedge inlines a relaxed load of
// `culebra_g_wake` and calls this only when it is set. `throw_if_interrupted`
// consults the per-thread interrupt flag: a real Ctrl+C is consumed and throws
// "interrupted"; an isolate's cancel throws the sticky "isolate cancelled"; a
// false wake (set for another thread) just returns. The interpreter's poll
// (check_interrupt) mirrors the same decision. Unwinds via the same path as any
// runtime error — the loop's enclosing function carries a personality
// (scan_eh_defer flags loops as has_eh).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_safepoint() {
  culebra::throw_if_interrupted();
}

// JIT module table — keyed by absolute module path, value is the
// module's export Object packed into a JitValue. Lives in the active
// Runtime so it dies with the Runtime (releasing each held +1) rather
// than persisting as thread-local state across embedding sessions.
struct _JitModuleTable {
  std::unordered_map<std::string, JitValue> entries;
  // The export Objects of the modules still loading (JitObject::
  // module_loading): the module's path and the names it exports, which are
  // what a read of a member not there yet is told apart by.
  struct Loading {
    std::string path;
    std::vector<std::string> exports;
  };
  std::unordered_map<const JitObject*, Loading> loading;
  ~_JitModuleTable() {
    // Runtime teardown: what a module exported goes the way of the entry's
    // own top-level bindings (docs §17) — released without `drop`, whose
    // body would otherwise run on a Runtime that is half gone.
    bool was = _jit_drop_suppressed();
    _jit_drop_suppressed() = true;
    for (auto& [_, v] : entries) _culebra_value_release_impl(v.tag, v.data);
    _jit_drop_suppressed() = was;
  }
};
inline _JitModuleTable& _jit_modules() {
  return culebra::runtime_substate<_JitModuleTable>(
      culebra::kSlotJitModuleTable);
}
inline std::unordered_map<std::string, JitValue>& _jit_module_table() {
  return _jit_modules().entries;
}

// `loading_exports` (the names, space-separated) registers the export
// Object of a module that is imported before it finishes, a circular
// import: open to the module's own stores until the module ends, when the
// same Object is registered again without them and frozen.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_module_register(const char* path, int8_t tag, int64_t data,
                                const char* loading_exports) {
  auto& t = _jit_module_table();
  auto key = std::string(path ? path : "");
  auto it = t.find(key);
  if (it != t.end()) {
    // Replace: drop the old entry's +1 before overwriting so the slot
    // never holds two refs at once.
    culebra_runtime_value_release(it->second.tag, it->second.data);
    it->second = JitValue{tag, data};
  } else {
    t.emplace(std::move(key), JitValue{tag, data});
  }
  // Unless still loading, frozen from here on: an importer reads each member
  // it names once, as it imports (module_members.h), which only a namespace
  // that cannot change makes the same as reading it at each use.
  if (tag == TAG_OBJECT) {
    auto* o = reinterpret_cast<JitObject*>(data);
    o->is_module = true;
    if (loading_exports) {
      o->module_loading = true;
      auto& entry = _jit_modules().loading[o];
      entry.path = path ? path : "";
      std::string_view names(loading_exports);
      while (!names.empty()) {
        auto end = names.find(' ');
        entry.exports.emplace_back(names.substr(0, end));
        names = end == names.npos ? std::string_view{} : names.substr(end + 1);
      }
      return;
    }
    o->frozen = true;
    if (o->module_loading) {
      o->module_loading = false;
      _jit_modules().loading.erase(o);
    }
  }
}

// A read of `key` that the export Object of a module still loading does not
// hold: an ImportError when the module exports that name, since it is read
// before the module bound it (a circular import read too early); nil, as on
// any module, when it does not.
inline void _jit_module_loading_miss(const JitObject* obj, const char* key,
                                     int64_t line, int64_t col) {
  auto& loading = _jit_modules().loading;
  auto it = loading.find(obj);
  if (it == loading.end() ||
      std::ranges::find(it->second.exports, std::string_view(key)) ==
          it->second.exports.end())
    return;
  culebra::throw_runtime_error_at(
      "ImportError",
      culebra::format("circular import: '{}' is read from '{}' before that "
                      "module defines it",
                      key, it->second.path),
      line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_module_get(const char* path, int8_t* out_tag,
                            int64_t* out_data, int64_t line, int64_t col) {
  auto& t = _jit_module_table();
  auto it = t.find(std::string(path ? path : ""));
  if (it == t.end()) {
    culebra::throw_runtime_error_at(
        "ImportError",
        culebra::format("module '{}' was not loaded — `import` statements "
                        "must be reachable from the entry point's "
                        "dependency graph", path ? path : ""),
        line, col);
  }
  // Hand the caller a fresh +1 so the importing scope owns its own
  // reference (table retains the original).
  culebra_runtime_value_retain(it->second.tag, it->second.data);
  *out_tag = it->second.tag;
  *out_data = it->second.data;
}

// Like type_error but includes "expected X, got Y" — caller passes the
// expected type as a string-literal global and the runtime tag of the
// actual value. Used by leaf JIT accessors (value_to_long etc.) where
// both pieces of context are statically available at the throw site.
[[noreturn]] CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_type_error_typed(int64_t line, int64_t col,
                                 const char* expected, int8_t got_tag) {
  const char* got = "?";
  switch (got_tag) {
    case TAG_NIL:    got = "Nil";      break;
    case TAG_BOOL:   got = "Bool";     break;
    case TAG_LONG:   got = "Long";     break;
    case TAG_FLOAT:  got = "Float";    break;
    case TAG_STRING: got = "String";   break;
    case TAG_ARRAY:  got = "Array";    break;
    case TAG_OBJECT: got = "Object";   break;
    case TAG_FUNC:   got = "Function"; break;
    case TAG_TENSOR: got = "Tensor";   break;
    case TAG_TUPLE:  got = "Tuple";    break;
    case TAG_SET:    got = "Set";      break;
    case TAG_STRINGVIEW: got = "StringView"; break;
  }
  throw culebra::CulebraError("TypeError",
      culebra::type_mismatch_message(expected, got), line, col);
}

// Run `op`, backfilling a positionless error from the published call site.
// The entry-catch idiom for native thunks, whose ABI carries no line/col
// (handle methods, derived-method thunks, ns adapters). A template needs
// C++ linkage, so the extern "C" block pauses around it. JitBorrowedCallSite
// below needs C++ linkage for the same reason and rides the same pause.
}  // extern "C" (resumed below)
template <class F>
inline auto _jit_at_call_site(F&& op) -> decltype(op()) {
  return _jit_at_pos(_jit_thread.call_line, _jit_thread.call_col,
                     std::forward<F>(op));
}

// The call site of a closure the runtime enters on its own (a dunder, a key's
// `hash`/`eq`, a getter, an iterator's `next`): by default the published op
// position (docs/internals/vm.md §6.2). Argument positions are cleared, and
// the op position is restored with the rest, so a second entry after the
// first one's body ran lends the same op.
struct JitBorrowedCallSite {
  // Held, not looked up again at the restore: one thread-local fetch a scope.
  JitThreadState& t = _jit_thread;
  int64_t line, col, bline, bcol, oline, ocol;
  int argn;
  JitBorrowedCallSite()
      : JitBorrowedCallSite(_jit_thread.op_line, _jit_thread.op_col) {}
  JitBorrowedCallSite(int64_t l, int64_t c)
      : line(t.call_line), col(t.call_col), bline(t.boundary_line),
        bcol(t.boundary_col), oline(t.op_line), ocol(t.op_col),
        argn(t.argpos_n) {
    t.call_line = l;
    t.call_col = c;
    t.boundary_line = l;
    t.boundary_col = c;
    t.argpos_n = 0;
  }
  ~JitBorrowedCallSite() {
    t.call_line = line;
    t.call_col = col;
    t.boundary_line = bline;
    t.boundary_col = bcol;
    t.op_line = oline;
    t.op_col = ocol;
    t.argpos_n = argn;
  }
};

// --- An error's trace, read off the stack (culebra::ErrorTrace) ---
//
// No call writes down who it is on its way in: the calls open where an error
// is raised are read, then, off what the engines keep anyway. The executor's
// frames are on the heap with their pcs (Exec::trace_runs, vm.h). Compiled
// code's are on the machine stack, where a return address names its calls
// through the line table the code was compiled with (TraceCode), the way a
// debugger's backtrace does. A call costs nothing for it; a raise pays the
// walk (docs/internals/vm.md §6.2).

// The calls of a trace in the order a walk meets them, innermost first, and
// what the trace shows of each. `names` null: library code, which the trace
// leaves out but which is still a call, so the frame below it shows where it
// called it from. The innermost call shown has the error's own position
// (ErrorTrace::Frame), whether or not the walk met library calls inside it:
// the executor's does, and compiled code's passes over the baked preambles.
// `continues`: a `defer` body's, which runs on top of the
// frame it is written in and stands in that frame's place: that one is passed
// over, and the frame below it shows where it called it from. One nested in
// another body stands in for that body's frame as well.
class TraceBuilder {
 public:
  void call(const culebra::TraceNames* names, int64_t line, int64_t col,
            bool continues) {
    if (skipping_) {
      skipping_ = names && continues;
      return;
    }
    if (!names) return;
    if (frames_.empty() || !culebra::is_user_line(line)) line = col = 0;
    frames_.push_back({names, line, col});
    skipping_ = continues;
  }
  culebra::ErrorTracePtr finish() {
    if (frames_.empty()) return nullptr;
    auto out = std::make_shared<culebra::ErrorTrace>();
    out->frames = std::move(frames_);
    return out;
  }

 private:
  std::vector<culebra::ErrorTrace::Frame> frames_;
  bool skipping_ = false;
};

// The entry of `v` (sorted by start, disjoint) whose [start, end) holds
// `pc`, or null.
template <class T>
inline T* trace_range_at(std::vector<T>& v, uintptr_t pc) {
  auto it = std::upper_bound(
      v.begin(), v.end(), pc,
      [](uintptr_t p, const T& e) { return p < e.start; });
  if (it == v.begin() || pc >= (--it)->end) return nullptr;
  return &*it;
}

// Compiled code that names the calls at its return addresses: a JIT run's
// objects (trace_dwarf::TraceObject), an AOT binary's program
// (TraceTableCode). Read only when an error is raised.
struct TraceCode {
  struct Call {
    const culebra::TraceNames* names;  // null: library code
    int64_t line, col;
    bool continues;
  };
  // A call in code with no line table: library code.
  static constexpr Call kLibraryCall{nullptr, 0, 0, false};
  virtual ~TraceCode() = default;
  // The calls the instruction at `pc` runs in, innermost first, onto `out`:
  // more than one where the compiler inlined calls, one with no names in
  // code that has no line table (library code), none in code that runs
  // before its function counts as a call (a prologue's parameter checks).
  virtual void calls_at(uintptr_t pc, std::vector<Call>& out) = 0;
  // Where the code is, for code placed with TraceCodeMap::add_later.
  virtual std::vector<std::pair<uintptr_t, uintptr_t>> ranges() { return {}; }
};

// Where compiled code is, for the machine stack's walk: ranges of addresses,
// each with the code that names its calls. Process-wide, as code addresses
// are; a code's ranges come and go with its memory.
class TraceCodeMap {
 public:
  static TraceCodeMap& get() {
    static auto* map = new TraceCodeMap();  // raises may outlive statics
    return *map;
  }
  void add(TraceCode* code, uintptr_t start, uintptr_t end);
  // Code whose ranges are worked out at the first walk (TraceCode::ranges):
  // an AOT binary's, placed before main by a program that may never raise.
  void add_later(TraceCode* code);
  void remove(const TraceCode* code) {
    std::lock_guard lock(mu_);
    std::erase_if(ranges_, [&](const Range& r) { return r.code == code; });
    any_.store(!ranges_.empty(), std::memory_order_relaxed);
  }
  // The calls the machine stack's return addresses stand for, innermost
  // first: one call with no names for an address in code with no line table,
  // none for one outside compiled code. No walk while none is placed.
  void walk_stack(TraceBuilder& tb) {
#ifndef __EMSCRIPTEN__
    if (!any_.load(std::memory_order_relaxed)) return;
    // The return addresses, from the unwinder: compiled code keeps no frame
    // pointer chain.
    std::vector<uintptr_t> ras;
    _Unwind_Backtrace(
        [](_Unwind_Context* ctx, void* arg) {
          static_cast<std::vector<uintptr_t>*>(arg)->push_back(
              static_cast<uintptr_t>(_Unwind_GetIP(ctx)));
          return _URC_NO_REASON;
        },
        &ras);
    walk(ras, tb);
#else
    (void)tb;
#endif
  }

 private:
  // Each return address of `ras` looked up, as walk_stack says.
  void walk(const std::vector<uintptr_t>& ras, TraceBuilder& tb) {
    std::vector<TraceCode::Call> calls;
    std::lock_guard lock(mu_);
    for (TraceCode* code : later_)
      for (auto [start, end] : code->ranges()) insert({start, end, code});
    later_.clear();
    for (uintptr_t ra : ras) {
      // The call's own instruction: a return address may be the first of
      // the next line, or past the function's end.
      const uintptr_t pc = ra - 1;
      const Range* r = trace_range_at(ranges_, pc);
      if (!r) continue;
      calls.clear();
      r->code->calls_at(pc, calls);
      for (const auto& c : calls) tb.call(c.names, c.line, c.col, c.continues);
    }
  }
  struct Range {
    uintptr_t start, end;
    TraceCode* code;
  };
  void insert(const Range& r) {
    ranges_.insert(std::upper_bound(ranges_.begin(), ranges_.end(), r,
                                    [](const Range& a, const Range& b) {
                                      return a.start < b.start;
                                    }),
                   r);
  }
  std::mutex mu_;
  std::vector<Range> ranges_;  // sorted by start, disjoint
  std::vector<TraceCode*> later_;
  std::atomic<bool> any_{false};
};

// The executor's part of a trace, installed by it (Exec::prepare): false when
// no frame of it is open on this thread.
inline constinit std::atomic<bool (*)(TraceBuilder&)> _trace_vm_walk{nullptr};

inline culebra::ErrorTracePtr _trace_capture() {
  TraceBuilder tb;
  auto* vm = _trace_vm_walk.load(std::memory_order_relaxed);
  if (!(vm && vm(tb))) TraceCodeMap::get().walk_stack(tb);
  return tb.finish();
}

// Every error from here on takes its trace from the stack.
inline void _trace_install() {
  culebra::culebra_trace_capture_hook.store(&_trace_capture,
                                            std::memory_order_relaxed);
}

inline void TraceCodeMap::add(TraceCode* code, uintptr_t start,
                              uintptr_t end) {
  _trace_install();
  std::lock_guard lock(mu_);
  insert({start, end, code});
  any_.store(true, std::memory_order_relaxed);
}
inline void TraceCodeMap::add_later(TraceCode* code) {
  _trace_install();
  std::lock_guard lock(mu_);
  later_.push_back(code);
  any_.store(true, std::memory_order_relaxed);
}

// An AOT binary's program, as `culebra build --error-trace` read its line
// table (trace_dwarf::trace_table, jit/jit.h). A row is where a function's
// code changes what a return address stands for, and there are about as many
// as calls in the program, so a row is two small steps from the row before
// and what it stands for is written once however many rows name it.
struct TraceTable {
  // A function of the program's objects. No blocks up to the next one's: a
  // function with no line table.
  struct Fn {
    uint32_t size, block;  // block: its first
  };
  // Up to kBlockRows rows of one function, which are read in order: `offset`,
  // where in the function the block starts; `rows`, where in the row bytes.
  // Each row is two LEB128 numbers, the step to its offset and the step to its
  // call (zigzag, from 0 at a block's start).
  struct Block {
    uint32_t offset, rows;
  };
  static constexpr uint32_t kBlockRows = 64;
  // A call and the one it is inlined in, `caller`. Calls are numbered from 1:
  // 0 is no call. `col_flag`: the column, doubled, + 1 where it continues.
  struct Call {
    uint32_t names, line, col_flag, caller;
    friend auto operator<=>(const Call&, const Call&) = default;
  };
  static constexpr uint32_t kNoNames = UINT32_MAX;  // Call::names: library code
  struct Names {
    uint32_t file, function;  // offsets into `strings`
    friend auto operator<=>(const Names&, const Names&) = default;
  };

  // Of each function: an array per object (`__culebra_trace_fns.<n>`), which a
  // null ends, in the order of `fns`.
  const void* const* const* addrs;
  const Fn* fns;             // n_fns, and one more that ends the last's blocks
  const Block* blocks;       // and one more that ends the last's rows
  const uint8_t* rows;
  const Call* calls;
  const Names* names;
  const char* strings;
  uint32_t n_fns, n_names;
};
class TraceTableCode final : public TraceCode {
 public:
  explicit TraceTableCode(const TraceTable& t) : t_(t) {}

  std::vector<std::pair<uintptr_t, uintptr_t>> ranges() override {
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    uint32_t i = 0;
    for (auto* object = t_.addrs; i < t_.n_fns; ++object)
      for (auto* fn = *object; *fn; ++fn, ++i) {
        auto at = reinterpret_cast<uintptr_t>(*fn);
        by_addr_.push_back({at, at + t_.fns[i].size, i});
        lo = std::min(lo, at);
        hi = std::max(hi, at + t_.fns[i].size);
      }
    // qsort, not std::sort, whose instances for one call cost a binary 6 KB.
    std::qsort(by_addr_.data(), by_addr_.size(), sizeof(Fn),
               [](const void* a, const void* b) {
                 const uintptr_t x = static_cast<const Fn*>(a)->start;
                 const uintptr_t y = static_cast<const Fn*>(b)->start;
                 return (x > y) - (x < y);
               });
    if (lo >= hi) return {};
    return {{lo, hi}};
  }

  void calls_at(uintptr_t pc, std::vector<Call>& out) override {
    const Fn* f = trace_range_at(by_addr_, pc);
    const TraceTable::Fn* fn = f ? t_.fns + f->fn : nullptr;
    if (!fn || fn[0].block == fn[1].block) {
      out.push_back(kLibraryCall);  // no line table
      return;
    }
    const TraceTable::Block* first = t_.blocks + fn[0].block;
    const TraceTable::Block* last = t_.blocks + fn[1].block;
    const uint64_t offset = pc - f->start;
    // The last block that starts at or before the offset, and in it the last
    // row that does.
    const auto* block = std::upper_bound(
        first, last, offset,
        [](uint64_t o, const TraceTable::Block& b) { return o < b.offset; });
    if (block == first) return;
    --block;
    uint32_t call = 0;
    uint64_t at = block->offset;
    const uint8_t* end = t_.rows + block[1].rows;
    for (const uint8_t* p = t_.rows + block->rows; p < end;) {
      at += leb128(p);
      if (at > offset) break;
      const uint32_t step = leb128(p);
      call += (step >> 1) ^ (0 - (step & 1));
    }
    while (call) {
      const TraceTable::Call& c = t_.calls[call - 1];
      out.push_back(c.names == TraceTable::kNoNames
                        ? kLibraryCall
                        : Call{names(c.names), c.line, c.col_flag >> 1,
                               (c.col_flag & 1) != 0});
      call = c.caller;
    }
  }

 private:
  static uint32_t leb128(const uint8_t*& p) {
    uint32_t v = 0;
    for (int shift = 0;; shift += 7) {
      const uint8_t b = *p++;
      v |= uint32_t{b & 0x7fu} << shift;
      if (b < 0x80) return v;
    }
  }
  // Interned at the first raise that shows them.
  const culebra::TraceNames* names(uint32_t i) {
    if (!names_)
      names_ = std::make_unique<const culebra::TraceNames*[]>(t_.n_names);
    if (!names_[i])
      names_[i] = culebra::intern_trace_names(t_.strings + t_.names[i].file,
                                              t_.strings + t_.names[i].function);
    return names_[i];
  }

  TraceTable t_;
  struct Fn {
    uintptr_t start, end;
    uint32_t fn;
  };
  std::vector<Fn> by_addr_;  // sorted by start
  std::unique_ptr<const culebra::TraceNames*[]> names_;  // by TraceTable::names
};

// A frame's entry at or past the gate: refresh the gate from the current
// Runtime, then check the limit and, past the default, the native stack
// (shared.h's kCulebraRecursionLimit says why). Reports at the call site the
// caller published.
[[gnu::cold]] inline void _jit_recursion_check(JitThreadState& t) {
  culebra::_culebra_rt.on_switch = &_jit_thread_forget_runtime;
  const int64_t limit = culebra::current_runtime().recursion_limit;
  t.depth_gate = std::min(limit, culebra::kCulebraRecursionLimit);
  if (t.depth < t.depth_gate) return;
  if (t.depth >= limit)
    culebra::throw_recursion_limit(limit, t.call_line, t.call_col);
  auto sp = reinterpret_cast<uintptr_t>(culebra::gc::stack_pointer());
  if (sp - culebra::gc::stack_limit() < culebra::kCulebraStackReserve)
    culebra::throw_recursion_stack_full(t.depth, t.call_line, t.call_col);
}

// The recursion guard on a thread state already in hand, for a runtime entry
// that makes several of these steps (a generator's resume). The extern "C"
// pair below is these on `_jit_thread`.
inline int64_t _jit_recursion_enter(JitThreadState& t) {
  if (t.depth >= t.depth_gate) _jit_recursion_check(t);
  return ++t.depth;
}

extern "C" {

// Recursion guard, compiled-code side. The counter is `_jit_thread.depth`;
// shared.h owns the bound and the message. `enter` sits in every user-body
// prologue (after the param type checks — a TypeError there outranks
// RecursionError, interp order); `leave` on the normal return paths.
// Unwinding skips the leaves, so cleanup pads and catch entries `restore` to
// an absolute depth snapshot instead — by the time a catch body (or an
// unwinding frame's defers) runs, the count agrees with the frame's own.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_recursion_enter() {
  // Reports at the call site the caller published (set_call_site), which is
  // what the interp reads back out of `__LINE__`/`__COLUMN__`. Returns the
  // new depth so the prologue can stash it for its cleanup pads.
  return _jit_recursion_enter(_jit_thread);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_recursion_leave() {
  --_jit_thread.depth;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_recursion_depth() {
  return _jit_thread.depth;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_recursion_restore(
    int64_t depth) {
  // A negative depth is the prologue's "never entered" sentinel: the frame's
  // slot is pre-set to -1 and only overwritten once `enter` succeeded, so a
  // RecursionError thrown by the enter itself unwinds through the frame's
  // own cleanup pad without touching the count.
  if (depth >= 0) _jit_thread.depth = depth;
}

// The constructor `culebra build --error-trace` emits beside the program
// (Lowering::build_trace_object) hands its table here, before main.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_register_trace_table(
    const TraceTable* table) {
  TraceCodeMap::get().add_later(new TraceTableCode(*table));
}

// Name-aware arity error: callee passes its declared parameter name
// table (a const char* array, NUL-terminated entries) and the runtime
// throws "missing required argument 'X'" where X is the first slot
// that wasn't filled. Matches interp's eval-time message exactly so
// `e.message.contains('missing required')` works on both backends.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_arity_missing(const char* const* names, int64_t got,
                               int64_t line, int64_t col) {
  const char* missing = (names && names[got]) ? names[got] : "";
  // The prologue bakes its own def position; interp reports a missing required
  // argument at the CALL site, which set_call_site published before the
  // invocation. Use it when set, falling back to the passed def position.
  int64_t l = _jit_thread.call_line ? _jit_thread.call_line : line;
  int64_t c = _jit_thread.call_line ? _jit_thread.call_col : col;
  culebra::throw_missing_required_arg_at(missing, l, c);
}

// C++ exception thrown by `culebra_runtime_throw` when user code runs
// `throw expr`. The payload (tag + data) is NOT read via this object
// in JITed code — that would require exposing the typeinfo symbol
// (`_ZTI16CulebraException`) to the JIT linker, which is fragile
// across platforms. Instead, landingpads use catch-all and read the
// `culebra_thrown_*` globals below. The member fields are read only by
// the host-side handlers that name this type.
//
// Not a std::exception, as Interrupted is not (shared.h): the handler native
// code reads a library's failure with, `catch (const std::exception&)`, cannot
// take a thrown value and report it under this type's name. It passes through
// to the program's `catch`, or to a host that names it.
class CulebraException {
 public:
  int8_t tag;
  int64_t data;
  // Where the `throw` was written, so an uncaught one reports like every
  // other error. 0:0 where no source position applies — a value re-thrown
  // across an isolate boundary carries none, since the throw that produced
  // it ran on another thread.
  int64_t line = 0, col = 0;
  // The calls open at the `throw` (culebra::ErrorTrace), or those of the
  // throw a `catch` passed on.
  culebra::ErrorTracePtr trace;
  CulebraException(int8_t t, int64_t d, int64_t ln = 0, int64_t cl = 0,
                   culebra::ErrorTracePtr tr = nullptr)
      : tag(t), data(d), line(ln), col(cl), trace(std::move(tr)) {}
};

// A script-thrown value as a host reports it: an Object's `kind`/`message`
// slots when present, the display form otherwise. The Error Object a catch
// built for a runtime error (is_error), thrown again, is that error, so it
// also brings the position it was raised at (its slots are immutable); any
// other value leaves line/col 0 for the host to fill. The one reading of a
// thrown value — the uncaught printer below, the test host (test_engine.h),
// a guest crossing (codegen.h), and a host's call that goes on with an error
// (culebra_runtime_call_from_host).
struct ThrownReport {
  std::string kind, message;
  int64_t line = 0, col = 0;
  culebra::ErrorTracePtr trace;  // an error Object's own, or null
};
inline ThrownReport describe_thrown_value(JitValue v) {
  ThrownReport r;
  if (v.tag == TAG_OBJECT) {
    auto* o = reinterpret_cast<const JitObject*>(v.data);
    r.kind = _jit_string_slot(o, "kind").value_or("");
    r.message = _jit_string_slot(o, "message").value_or("");
    if (o->is_error) {
      // Only a Long is a position: the program may have set anything there.
      r.line = _jit_long_slot(o, "line").value_or(0);
      r.col = _jit_long_slot(o, "col").value_or(0);
      if (auto* et = o->error_trace_of()) r.trace = et->trace;
    }
  }
  if (r.message.empty()) r.message = _culebra_uncaught_display(v.tag, v.data);
  return r;
}
// A thrown value as it left: its calls are an error Object's own, where the
// error was raised, else the `throw`'s.
inline ThrownReport describe_thrown_exception(const CulebraException& e) {
  auto r = describe_thrown_value(JitValue{e.tag, e.data});
  if (!r.trace) r.trace = e.trace;
  return r;
}

// The one spelling of an uncaught user throw. The three engine boundaries
// (JIT::exec, the VM's run_prepared, the AOT bootstrap) each print this, and
// used to compose it by hand with a comment asking the next editor to keep
// them identical. The caller consumes the carrier's reference AFTER calling
// this — formatting reads the payload.
inline std::string format_uncaught_throw(const CulebraException& e) {
  if (e.tag == TAG_OBJECT &&
      reinterpret_cast<const JitObject*>(e.data)->is_error) {
    auto r = describe_thrown_exception(e);
    return culebra::format_error_report(r.kind, r.message, r.trace.get(),
                                        r.line, r.col);
  }
  return culebra::format_error_report(
      "uncaught", _culebra_uncaught_display(e.tag, e.data), e.trace.get(),
      e.line, e.col);
}

CULEBRA_RT_KEEP void culebra_runtime_value_retain(int8_t tag,
                                                        int64_t data);

// Culebra is single-threaded, so plain globals are fine. Populated
// by `culebra_runtime_throw` and read by try/catch landingpads to
// distinguish user throws (`culebra_is_throw == 1`) from internal
// runtime errors (`std::runtime_error` etc., which re-raise).
// JIT IR reaches the carriers through these accessors — ORC's emutls
// can't resolve `__emutls_v.*` from JIT modules, so a regular call
// into C++ (where Runtime lookup just works) is the portable path.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_get_is_throw() {
  return culebra::current_runtime().is_throw;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_clear_is_throw() {
  culebra::current_runtime().is_throw = 0;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_get_thrown_tag() {
  return culebra::current_runtime().thrown_tag;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_get_thrown_data() {
  return culebra::current_runtime().thrown_data;
}
// What a handler notes of the value it just received (Op::CaughtPos), for the
// `catch` none of whose clauses takes it: where a user throw was raised,
// packed line<<32|col, or kCaughtEngineError when the pad itself made the
// value out of an engine error. A packed position is never negative.
inline constexpr int64_t kCaughtEngineError = -1;
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_get_thrown_pos() {
  auto& rt = culebra::current_runtime();
  if (rt.caught_engine_error) return kCaughtEngineError;
  return _jit_pack_pos(rt.thrown_line, rt.thrown_col);
}

// A host boundary that stops a user throw is its catch: it takes over the
// reference the carrier holds (culebra_runtime_throw) and empties the carrier,
// as a compiled `catch` does. Left set, the next catch pad to run — a top-level
// defer's, or the next call into the same Runtime — would bind this spent
// payload instead of translating its own error.
inline void culebra_runtime_consume_throw(const CulebraException& e) {
  culebra_runtime_clear_is_throw();
  _culebra_value_release_impl(e.tag, e.data);
}

// The error Object a handler that declined an engine error hands on with it.
// The error goes on as a CulebraError (culebra_runtime_rethrow_caught), which
// carries text; the Object waits here, and the handler that takes the error
// next receives it — the very Object the last one saw, what a guard wrote on
// it included — where it would otherwise make a second from the text.
//
// The Runtime owns it, not the exception: an error that leaves culebra code
// can outlive the heap its Object is in. `Runtime::pending_passed` says the
// Object belongs to the pending error, and whatever ends that error ends the
// hold: the handler that takes it, a cleanup whose throw replaces it (its
// snapshot goes), the boundary it leaves culebra code through
// (culebra_runtime_release_passed_error). An Object some other path left
// here goes at the next handler, the next pass, or with the Runtime.
//
// Off every scanned stack, here and in a snapshot, so both are GC roots
// (_jit_gc_enumerate_roots).
struct _PassedError {
  JitObject* obj = nullptr;

  _PassedError() = default;
  _PassedError(_PassedError&& o) noexcept : obj(o.take()) {}
  _PassedError& operator=(_PassedError&& o) noexcept {
    reset(o.take());
    return *this;
  }
  ~_PassedError() { reset(); }

  JitObject* take() { return std::exchange(obj, nullptr); }
  // The slot holds `next` before the old Object is released: a `drop` that
  // release reaches may come back through here.
  void reset(JitObject* next = nullptr) {
    auto* old = std::exchange(obj, next);
    if (old) _culebra_value_release_impl(TAG_OBJECT, reinterpret_cast<int64_t>(old));
  }
};
inline _PassedError& _passed_error(culebra::Runtime& rt) {
  return culebra::runtime_substate<_PassedError>(rt, culebra::kSlotPassedError);
}


// A host boundary an engine error leaves culebra code through is the last
// that could have taken the Object passed on with it. The hold ends here,
// before the report — where a resource hung on a thrown value is dropped
// too (culebra_runtime_consume_throw).
inline void culebra_runtime_release_passed_error() {
  auto& rt = culebra::current_runtime();
  rt.pending_passed = 0;
  _passed_error(rt).reset();
}

// What Sys.on_uncaught set: the function, held and pinned (_jit_keep_closure),
// and what calls it. Only the setter names `tell`'s code, so a binary that
// never sets one does not carry it.
struct _OnUncaught {
  std::shared_ptr<JitClosure> fn;
  void (*tell)(_OnUncaught&, const std::string& report) = nullptr;
};

// A call a host makes into culebra code and whose failure it ends itself — a
// worker's element, a server's handler, an embedder's call — in place of the
// two boundaries above: what leaves it holds nothing in the Runtime. A thrown
// value leaves as the CulebraError a host reports (describe_thrown_value,
// read before its reference is given up), so the C++ around the call reads
// one kind of failure. That one, like a CulebraError, leaves without a library
// position (drop_library_pos); anything else leaves as it was.
extern "C++" {  // a template cannot have C linkage
template <class Call>
auto culebra_runtime_call_from_host(Call&& call) -> decltype(call()) {
  try {
    return call();
  } catch (const CulebraException& e) {
    auto r = describe_thrown_exception(e);
    culebra_runtime_consume_throw(e);
    culebra::CulebraError out(r.kind.empty() ? "RuntimeError" : r.kind,
                              r.message, r.line, r.col, std::move(r.trace));
    culebra::drop_library_pos(out);
    throw out;
  } catch (culebra::CulebraError& e) {
    culebra_runtime_release_passed_error();
    culebra::drop_library_pos(e);
    throw;
  } catch (...) {
    culebra_runtime_release_passed_error();
    throw;
  }
}

// _OnUncaught's `tell`. The function is taken out of the Runtime first, so it
// is called once, whatever it does. What it leaves uncaught is reported and
// dropped: the program ends on the error it was told of.
inline void _call_on_uncaught(_OnUncaught& on, const std::string& report) {
  auto fn = std::exchange(on.fn, nullptr);
  if (!fn) return;
  try {
    JitOwnedVal result(culebra_runtime_call_from_host([&] {
      return _culebra_invoke1(
          fn.get(), JitValue{TAG_STRING, reinterpret_cast<int64_t>(
                                             _culebra_heap_str(report))});
    }));
  } catch (const culebra::Interrupted&) {
    // interrupt: the program is already ending; the press asks for no more.
  } catch (const culebra::CulebraError& e) {
    std::fprintf(stderr, "in Sys.on_uncaught's function: %s\n",
                 culebra::uncaught_report(e).line.c_str());
  }
}

// Hand Sys.on_uncaught's function, if one was set, the report the program is
// about to end on.
inline void culebra_runtime_tell_uncaught(const std::string& report) {
  auto* on = static_cast<_OnUncaught*>(
      culebra::current_runtime().substate[culebra::kSlotOnUncaught]);
  if (on) on->tell(*on, report);
}

// Run a program whose host reports what it leaves uncaught as
// culebra::uncaught_report words it, and tell Sys.on_uncaught's function
// before that leaves: the program's code is still there to run. An exception
// that is not culebra's is the root's (base/root_guard.h).
template <class Run>
void culebra_runtime_run_telling_uncaught(Run&& run) {
  auto tell = [](const auto& e) {
    culebra_runtime_tell_uncaught(culebra::uncaught_report(e).line);
  };
  try {
    run();
  } catch (const culebra::Interrupted& e) {
    tell(e);
    throw;
  } catch (const culebra::CulebraError& e) {
    tell(e);
    throw;
  } catch (const std::exception& e) {
    tell(e);
    throw;
  }
}
}  // extern "C++"

// Save / restore the thrown-value carrier across a cleanup call whose own
// exception is swallowed (a for-in iterator's dispose() on the unwind /
// early-return paths). The carrier is a plain global, so a culebra throw from
// the cleanup overwrites it — swallowing the cleanup's C++ exception alone
// still leaves the wrong payload for the outer catch to read. `save` snapshots
// (retaining the payload so it survives the cleanup); `restore` runs on both
// the normal and the swallowed paths: if the cleanup replaced the payload,
// release the replacement and put the snapshot back (the save's retain
// transfers into the carrier); otherwise just drop the snapshot's retain.
// LIFO stack of pending-error snapshots, paired with save/restore below. A
// runtime error in flight lives only in the pending carrier (is_throw is still
// 0 until a catch pad materializes it), so a swallowed dispose() that throws its
// own CulebraError would overwrite it — the pending analogue of the thrown-value
// clobber the save/restore was written for. The interpreter needs no such thing:
// its in-flight error is a distinct C++ exception object, untouched by dispose's.
struct _PendingSnapshot {
  int8_t error;
  std::string kind, msg;
  int64_t line, col;
  culebra::ErrorTracePtr trace;
  int64_t thrown_line, thrown_col;
  culebra::ErrorTracePtr thrown_trace;
  int8_t passed;
  _PassedError passed_object;
};
// A Runtime substate (not an independent thread_local): a drop() body can
// still push here while ~Runtime itself is tearing down the module table,
// so this must share ~Runtime's null-after-delete + revival protocol rather
// than risk being destroyed ahead of it by unrelated thread_local teardown
// order (see kSlotPendingSaveStack).
inline std::vector<_PendingSnapshot>& _pending_save_stack() {
  return culebra::runtime_substate<std::vector<_PendingSnapshot>>(
      culebra::kSlotPendingSaveStack);
}
// Off the stack before anything it owns is released: the passed Object's
// release can reach a `drop`, whose own save pushes here.
inline _PendingSnapshot _pending_save_pop() {
  auto& stack = _pending_save_stack();
  auto s = std::move(stack.back());
  stack.pop_back();
  return s;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_save_thrown(
    int8_t* out_flag, int8_t* out_tag, int64_t* out_data) {
  auto& rt = culebra::current_runtime();
  *out_flag = rt.is_throw;
  *out_tag = rt.thrown_tag;
  *out_data = rt.thrown_data;
  if (rt.is_throw) culebra_runtime_value_retain(rt.thrown_tag, rt.thrown_data);
  _pending_save_stack().push_back({rt.pending_error, rt.pending_kind,
                                   rt.pending_msg, rt.pending_line,
                                   rt.pending_col, rt.pending_trace,
                                   rt.thrown_line, rt.thrown_col,
                                   rt.thrown_trace, rt.pending_passed,
                                   std::move(_passed_error(rt))});
  // The guarded call runs over an *empty* carrier. A stale is_throw makes
  // try_translate hand a handler inside the callee the in-flight payload
  // instead of the callee's own trap; a stale pending_error leaks the outer
  // trap into it. The snapshot owns both until the restore.
  rt.is_throw = 0;
  rt.pending_error = 0;
  rt.pending_passed = 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_restore_thrown(
    int8_t flag, int8_t tag, int64_t data) {
  auto& rt = culebra::current_runtime();
  bool unchanged =
      flag && rt.is_throw && rt.thrown_tag == tag && rt.thrown_data == data;
  if (rt.is_throw && !unchanged) {
    // The cleanup threw its own culebra payload (now swallowed): we are its
    // catch handler, so release the retain culebra_runtime_throw took.
    _culebra_value_release_impl(rt.thrown_tag, rt.thrown_data);
  }
  // Drop the snapshot's retain in every case: the original throw's retain
  // (consumed by the eventual catch handler) was never touched by the
  // overwrite, so the snapshot only needed to bridge the cleanup call.
  if (flag) _culebra_value_release_impl(tag, data);
  rt.thrown_tag = tag;
  rt.thrown_data = data;
  rt.is_throw = flag;
  // Restore the pending carrier the swallowed cleanup may have overwritten
  // (paired push in save above; LIFO across nested disposes).
  if (!_pending_save_stack().empty()) {
    auto s = _pending_save_pop();
    rt.pending_error = s.error;
    rt.pending_kind = std::move(s.kind);
    rt.pending_msg = std::move(s.msg);
    rt.pending_line = s.line;
    rt.pending_col = s.col;
    rt.pending_trace = std::move(s.trace);
    rt.thrown_line = s.thrown_line;
    rt.thrown_col = s.thrown_col;
    rt.thrown_trace = std::move(s.thrown_trace);
    rt.pending_passed = s.passed;
    _passed_error(rt) = std::move(s.passed_object);
  }
}

// A user throw's carrier, with the calls it was raised under: a `throw`'s
// own, or for a `catch` passing it on (culebra_runtime_rethrow_caught) the
// ones it first had. The callers throw it themselves, after the full expression that made `trace`
// is gone: a frame that throws with nothing to destroy is passed over by the
// unwinder without a landing pad, and a user throw that is caught at once
// is the cost of a try/catch used to leave a loop.
inline void _jit_note_thrown(int8_t tag, int64_t data, int64_t line,
                             int64_t col, culebra::ErrorTracePtr trace) {
  auto& rt = culebra::current_runtime();
  rt.thrown_tag = tag;
  rt.thrown_data = data;
  rt.is_throw = 1;
  rt.thrown_line = line;
  rt.thrown_col = col;
  rt.thrown_trace = std::move(trace);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_throw(int8_t tag,
                                                        int64_t data,
                                                        int64_t line,
                                                        int64_t col) {
  // The caller hands the payload +1-owned (compile() result / a fresh
  // deserialize) and the carrier takes that reference over; it keeps the
  // payload alive through unwinding and is consumed exactly once by the
  // matching catch (the `catch e` binding absorbs it) or the uncaught path
  // (exec / aot_bootstrap release it). A retain here on top of the caller's
  // +1 double-counted the payload: it could never reach refcount 0, so a
  // caught heap payload leaked and its drop() never fired.
  _jit_note_thrown(tag, data, line, col, culebra::capture_error_trace());
  throw CulebraException(tag, data, line, col,
                         culebra::current_runtime().thrown_trace);
}

// A `catch` none of whose clauses took the value passes it on as it was
// raised (Op::Rethrow), taking over the payload's `+1`. What that means is
// decided by how the value arrived (`raised_at`, from CaughtPos), not by its
// shape — an error Object is both what the pad makes of an engine error and
// what `throw e` of a caught one throws:
//   - a user throw goes on as the same value, at the position it was raised;
//   - an engine error goes on as that error, raised again from the fields
//     of the Object this handler received: a boundary that tells a
//     CulebraError from a user throw (a worker's, a host's) sees what it
//     would have without this `catch`, and an interrupt is an interrupt
//     again, where a press that passed a `catch Timeout` would otherwise end
//     the program as a failure. The Object goes on beside it (_PassedError),
//     so the next handler receives the one this handler's guards saw.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_rethrow_caught(
    int8_t tag, int64_t data, int64_t raised_at) {
  if (raised_at != kCaughtEngineError) {
    auto at = _jit_unpack_pos(raised_at);
    // The carrier still describes the throw this handler received, unless a
    // guard threw and caught one of its own since. Then its calls are gone,
    // and the value goes on with none rather than with this handler's.
    auto& rt = culebra::current_runtime();
    bool same = rt.thrown_tag == tag && rt.thrown_data == data &&
                rt.thrown_line == at.line && rt.thrown_col == at.col;
    _jit_note_thrown(tag, data, at.line, at.col,
                     same ? rt.thrown_trace : nullptr);
    throw CulebraException(tag, data, at.line, at.col, rt.thrown_trace);
  }
  auto r = describe_thrown_value({tag, data});
  // The next pad fills a positionless error from the published op position,
  // which this handler's own ops have moved since the error was raised.
  culebra_runtime_set_op_pos(r.line, r.col);
  // The handler's reference to the Object goes to the Runtime.
  _passed_error(culebra::current_runtime())
      .reset(reinterpret_cast<JitObject*>(data));
  try {
    if (r.kind == culebra::kInterruptedKind)
      throw culebra::Interrupted(std::move(r.message));
    throw culebra::CulebraError(r.kind, r.message, r.line, r.col,
                                std::move(r.trace));
  } catch (...) {
    // Constructed and published as the pending error by now, which is what
    // the Object is named after: constructing it cleared the name.
    culebra::current_runtime().pending_passed = 1;
    throw;
  }
}

// A library frame's exit step (docs/internals/vm.md §6.2): an error at no line
// of the user's — still at a library position, or at none — moves to the user
// site that entered the frame, by replacing the in-flight exception from the
// carriers, as a throwing defer does. The thrown payload's reference stays
// with the carrier.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_reanchor(int64_t site) {
  auto [line, col] = _jit_unpack_pos(site);
  if (!culebra::is_user_line(line)) return;
  auto& rt = culebra::current_runtime();
  if (rt.is_throw) {
    // A caught error thrown again by library code carries its position in
    // the Object too, which is what a report of it reads.
    if (rt.thrown_tag == TAG_OBJECT) {
      // An Error is an Object the program may have rewritten: only a `line`
      // and `col` still the Longs the runtime put there are moved.
      auto* o = reinterpret_cast<JitObject*>(rt.thrown_data);
      auto at = o->is_error ? _jit_long_slot(o, "line") : std::nullopt;
      if (at && !culebra::is_user_line(*at) &&
          _jit_long_slot(o, "col").has_value()) {
        o->slots[o->find_slot("line")].value = JitValue{TAG_LONG, line};
        o->slots[o->find_slot("col")].value = JitValue{TAG_LONG, col};
      }
    }
    if (!culebra::is_user_line(rt.thrown_line))
      culebra_runtime_throw(rt.thrown_tag, rt.thrown_data, line, col);
    return;
  }
  // An interrupt has no position to move, and stays the interrupt it is.
  if (rt.pending_error && !culebra::is_user_line(rt.pending_line) &&
      rt.pending_kind != culebra::kInterruptedKind)
    throw culebra::CulebraError(rt.pending_kind, rt.pending_msg, line, col);
}

// Re-throw the currently-in-flight exception. Used by cleanup
// landingpads to let the exception keep unwinding after running
// deferred work, while still allowing the JIT to choose the next
// landingpad via an `invoke` unwind edge (LLVM's `resume` alone
// abandons the current function, skipping outer landingpads in the
// same function).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_rethrow() {
  throw;
}

// --- Defer stack (JIT side) ---
//
// Culebra is single-threaded, so a single global LIFO stack of retained
// closure Values is sufficient. Each lexical scope records a "mark"
// (the stack size) on entry and, on every exit path (fall-through,
// return, throw), unwinds the stack back to that mark — running each
// popped closure as a 0-arg call.
inline std::vector<JitValue>& _culebra_defer_stack() {
  return culebra::runtime_substate<std::vector<JitValue>>(
      culebra::kSlotDeferStack);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_defer_mark() {
  return static_cast<int64_t>(_culebra_defer_stack().size());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_defer_push(int8_t tag,
                                                             int64_t data) {
  // Retain: stack owns a reference until run_to drops it.
  culebra_runtime_value_retain(tag, data);
  _culebra_defer_stack().push_back(JitValue{tag, data});
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_defer_run_to(int64_t mark) {
  auto& s = _culebra_defer_stack();
  if (static_cast<int64_t>(s.size()) <= mark) return;
  // This may be the unwind path's defer run, with an exception in flight.
  // The carrier is a plain global, so a defer body that throws and catches
  // internally would consume the in-flight payload -- the outer handler then
  // reads an empty carrier and a caught throw degrades to "foreign",
  // surfacing as uncaught. Snapshot around the whole run, exactly like the
  // for-in dispose save/restore above (and with its machinery).
  int8_t sflag, stag;
  int64_t sdata;
  culebra_runtime_save_thrown(&sflag, &stag, &sdata);
  // A defer always runs, whatever the ones registered after it did: a throw
  // out of one is held while the rest of the scope's defers run, and the last
  // of them is what leaves.
  std::exception_ptr replaced;
  while (static_cast<int64_t>(s.size()) > mark) {
    auto v = s.back();
    s.pop_back();
    auto* c = reinterpret_cast<JitClosure*>(v.data);
    try {
      // No site of its own: an error leaving a library defer is re-anchored
      // by the library frame that declared it.
      JitBorrowedCallSite site{0, 0};
      auto r = _culebra_invoke0(c);
      _culebra_value_release_impl(r.tag, r.data);
    } catch (const culebra::Interrupted&) {
      // interrupt: a press is not a program's throw. It carries no payload to
      // replace the one in flight, and it is one-shot -- held here, no later
      // safepoint would raise it again -- so it leaves at once, over the
      // defers still pending, and the carrier goes back as it was.
      culebra_runtime_restore_thrown(sflag, stag, sdata);
      _culebra_value_release_impl(v.tag, v.data);
      throw;
    } catch (...) {
      // thrown value: kept in `replaced` and thrown again, as it is, once the
      // remaining defers have run.
      // The defer's own throw replaces the in-flight payload: abandon the
      // snapshot (drop its retain, pop its pending frame) rather than
      // restoring it over the replacement. No catch will ever consume the
      // payload it replaced, so the reference its throw handed the carrier
      // ends here too.
      if (sflag) {
        _culebra_value_release_impl(stag, sdata);
        _culebra_value_release_impl(stag, sdata);
      }
      _pending_save_pop();
      // The replacement is what is in flight for the defers still to run.
      replaced = std::current_exception();
      culebra_runtime_save_thrown(&sflag, &stag, &sdata);
    }
    _culebra_value_release_impl(v.tag, v.data);
  }
  culebra_runtime_restore_thrown(sflag, stag, sdata);
  if (replaced) std::rethrow_exception(replaced);
}

// The error kind a classless Object carries, when it is one a type name
// stands for (culebra::is_error_kind_name); empty otherwise. The caller has
// established that `obj` is not an instance of a class: an instance is what
// its class says, whatever it keeps in a field named `kind`.
inline std::string_view _jit_error_kind(const JitObject* obj) {
  auto kind = _jit_string_slot(obj, "kind").value_or("");
  return culebra::is_error_kind_name(kind) ? kind : std::string_view{};
}

inline const char* _culebra_tag_name(int8_t tag) {
  switch (tag) {
    case TAG_NIL:    return "Nil";
    case TAG_BOOL:   return "Bool";
    case TAG_LONG:   return "Long";
    case TAG_FUNC:   return "Function";
    case TAG_STRING: return "String";
    case TAG_ARRAY:  return "Array";
    case TAG_OBJECT: return "Object";
    case TAG_FLOAT:  return "Float";
    case TAG_TENSOR: return "Tensor";
    case TAG_TUPLE:  return "Tuple";
    case TAG_SET:    return "Set";
    case TAG_STRINGVIEW: return "StringView";
  }
  return "Unknown";
}

inline JitHeldMethod _lookup_special(int8_t tag, int64_t data, Special s);
inline bool _has_special(int8_t tag, int64_t data, Special s);

// The `__call__` a class instance answers a call with (its own, or a trait
// default it inherits), or null: what the adapter in _culebra_expect_callback
// and a call on an instance call. A plain dict holding a "__call__" key is
// not callable.
inline JitHeldMethod _culebra_call_operator(int8_t fn_tag, int64_t fn_data) {
  if (fn_tag != TAG_OBJECT) return {};
  if (!reinterpret_cast<JitObject*>(fn_data)->proto()) return {};
  return _lookup_special(fn_tag, fn_data, Special::Call);
}
// Whether the value is callable that way: the structural-callable rule
// (Option A) the type check below and the callback prechecks read. Asks
// without calling, so a `__call__` two traits supply is callable here and
// raises where it is called.
inline bool _culebra_has_call_operator(int8_t fn_tag, int64_t fn_data) {
  return fn_tag == TAG_OBJECT &&
         reinterpret_cast<JitObject*>(fn_data)->proto() &&
         _has_special(fn_tag, fn_data, Special::Call);
}

// Whether a class instance's traits are its own rather than its class's: it
// holds a function in a field, which a call reaches ahead of the class's
// methods. Every class-wide table (conformance, inherited specials) is then
// bypassed for it and filled only from instances this answers false for.
inline bool _jit_answers_for_itself(JitObject* obj) {
  for (size_t i = 0; i < obj->prop_size(); i++)
    if (obj->slots[i].value.tag == TAG_FUNC)
      return !_jit_enum_name(obj);  // a variant's traits are fixed
  return false;
}

// Whether a value conforms to the registered trait `name` (false when no
// trait has that name): a primitive or a bare Object literal by the built-in
// table, a variant or a `desc` by what its kind fixes, a class instance by
// the methods it answers a call with (matching arity): its class's, cached on
// the class, and the functions it holds in its own fields, which come first.
// What an annotation naming a trait asks, and what a trait's default method
// asks of its receiver, whatever the trait is called.
inline bool _jit_conforms_to_trait(int8_t tag, int64_t data,
                                   std::string_view name) {
  auto* trait = culebra::lookup_trait(name);
  if (!trait) return false;
  if (tag != TAG_OBJECT)
    return culebra::builtin_conforms_to_trait(_culebra_tag_name(tag), name);
  auto* obj = reinterpret_cast<JitObject*>(data);
  // Bare Object literal — ObjectValue::builtins() provides defaults (e.g.
  // `iter()` for Iterable) so the built-in table answers.
  if (_jit_derived_class_tag(obj).empty())
    return culebra::builtin_conforms_to_trait("Object", name);
  std::unordered_map<std::string, size_t> methods;
  auto add_methods = [&](JitObject* o) {
    if (!o || !o->shape) return;
    for (size_t i = 0; i < o->prop_size(); i++) {
      const auto& slot = o->slots[i];
      if (slot.value.tag != TAG_FUNC) continue;
      auto* cls = reinterpret_cast<JitClosure*>(slot.value.data);
      // JitClosure::arity counts user-visible params (excluding __cls__
      // and `self`); for an overloaded method (a dispatcher) report the
      // widest overload so conformance sees the real arities. Helper is
      // defined after the multimethod registry.
      methods.emplace(o->prop_name(i), _jit_dispatcher_max_arity(cls));
    }
  };
  if (_jit_answers_for_itself(obj)) {
    add_methods(obj);
    add_methods(obj->proto());
    return culebra::class_conforms_to_trait(methods, *trait);
  }
  std::string trait_name(name);
  // A class name comes from the meta, so the meta is there to answer from.
  auto& cache = *_jit_meta_conformance(obj);
  std::unique_lock lock(culebra::trait_mutex());
  if (cache.gen != culebra::trait_generation()) {
    cache.by_trait.clear();
    cache.gen = culebra::trait_generation();
  }
  auto& by_trait = cache.by_trait;
  auto it = by_trait.find(trait_name);
  if (it != by_trait.end()) return it->second;
  // A variant has no method table; what it conforms to is fixed.
  if (_jit_enum_name(obj))
    return by_trait[trait_name] = culebra::enum_variant_conforms_to_trait(name);
  // Nor has a `desc(x)`, whatever `x` is.
  if (_jit_is_desc(tag, data))
    return by_trait[trait_name] = culebra::desc_conforms_to_trait(name);
  add_methods(obj->proto());
  return by_trait[trait_name] =
             culebra::class_conforms_to_trait(methods, *trait);
}

// Whether the value at (tag, data) satisfies one non-Union type name ("Any"
// matches everything): a built-in type's name by the tag alone (`Function`
// also by `__call__`), any other name by the class, variant or enum that
// built an Object, an error's kind, or a trait's conformance.
// _culebra_value_matches_type calls it once per Union alternative.
inline bool _culebra_type_matches_single(int8_t tag, int64_t data,
                                          std::string_view expected) {
  if (expected == "Any") return true;
  // Function type `fn(...) -> R`: structural callable match.
  // Params/return are documentation in the MVP, so a closure (TAG_FUNC) or
  // a class instance with an own, class or trait-default `__call__`
  // satisfies it. Checked before the `?` sugar so `fn(A) -> B?` (optional
  // return) isn't misread as an optional function.
  if (culebra::is_fn_type(expected))
    return tag == TAG_FUNC || _culebra_has_call_operator(tag, data);
  // Composite bound (`A + B`) — all-of: conform to every part.
  if (culebra::has_toplevel_plus(expected)) {
    for (auto part : culebra::split_intersection_types(expected)) {
      if (!_culebra_type_matches_single(tag, data, part)) return false;
    }
    return true;
  }
  // `T?` Optional sugar = `T | Nil`: trailing `?` accepts Nil, else
  // checks the base.
  if (!expected.empty() && expected.back() == '?') {
    if (tag == TAG_NIL) return true;
    return _culebra_type_matches_single(tag, data,
                                        expected.substr(0, expected.size() - 1));
  }
  // Generic outer-match: `Array<Long>` checks `Array` only. Element
  // type is documentation in the MVP.
  if (expected.find('<') != std::string_view::npos) {
    expected = culebra::parse_generic_head(expected).outer;
  }
  // A built-in type's name means that type, whatever a program calls its own
  // classes, enums, variants or traits: only its tags pass, as a typed
  // field's check has it and as an annotated parameter's ArgTag tells the
  // code after the check. `Function` also takes a callable instance (Option
  // A: structural callable, proto-gated so a dict is not one).
  if (auto t = _culebra_type_tags(expected))
    return t.has(tag) ||
           (t.has(TAG_FUNC) && _culebra_has_call_operator(tag, data));
  // `Enum.Variant`: both halves, so nothing but that enum's variant
  // satisfies it. Reached from an annotation and, through
  // culebra_runtime_ctor_matches, from a constructor pattern alike.
  if (auto q = culebra::parse_qualified_variant(expected);
      !q.enum_name.empty()) {
    if (tag != TAG_OBJECT) return false;
    auto* obj = reinterpret_cast<JitObject*>(data);
    auto en = _jit_enum_name(obj);
    return en && *en == q.enum_name &&
           _jit_derived_class_tag(obj) == q.variant;
  }
  if (tag == TAG_OBJECT) {
    auto* obj = reinterpret_cast<JitObject*>(data);
    // Its class or variant, or a variant's parent enum, so `r: Result`
    // accepts any `Result.*` variant.
    if (_jit_answers_to(obj, expected)) return true;
    // An error carries its kind rather than a class: the kind's name is the
    // type that takes a classless Object carrying it. The name is tested
    // first, so a check against any other type reads no slot here; a
    // program's trait of that name is answered as a trait, below.
    if (_jit_derived_class_tag(obj).empty() &&
        culebra::is_error_kind_name(expected) &&
        !culebra::lookup_trait(expected) &&
        _jit_string_slot(obj, "kind") == expected)
      return true;
  }
  return _jit_conforms_to_trait(tag, data, expected);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_type_matches(
    int8_t tag, int64_t data, const char* expected) {
  return _culebra_type_matches_single(tag, data, std::string_view(expected));
}

// A constructor pattern's head (`Ok(x)`, `Point(x, y)`, `Result.Ok(x)`): the
// class, variant or enum that built an Object, as an annotation reads those
// names. No constructor builds anything else. A built-in type's name, which
// no Object satisfies as a type, still names the class or variant a program
// declared under it (`Long(n)` of `enum Json { Long(Long) }`).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_ctor_matches(
    int8_t tag, int64_t data, const char* name) {
  if (tag != TAG_OBJECT) return false;
  std::string_view n(name);
  if (_culebra_type_tags(n))
    return _jit_answers_to(reinterpret_cast<JitObject*>(data), n);
  return _culebra_type_matches_single(tag, data, n);
}

// Whether a value satisfies a (possibly Union) type annotation. Empty / "Any"
// matches anything; a top-level `A | B` is any-of. Shared by the throwing
// `culebra_runtime_type_check` and the ns-method-as-value arg check so both
// decide membership identically.
inline bool _culebra_value_matches_type(int8_t tag, int64_t data,
                                        std::string_view expected) {
  if (expected.empty() || expected == "Any") return true;
  // Depth-aware gate so `Array<Long | Float>`'s inner `|` doesn't trigger a
  // Union split that's then never used.
  if (culebra::has_toplevel_pipe(expected)) {
    for (auto cand : culebra::split_union_types(expected))
      if (_culebra_type_matches_single(tag, data, cand)) return true;
    return false;
  }
  return _culebra_type_matches_single(tag, data, expected);
}

// _culebra_value_matches_type's answer, read off the interned annotation.
inline bool _culebra_annotation_admits(const culebra::TypeAnnotation& a,
                                       int8_t tag, int64_t data) {
  return _culebra_annotation_decides(a, tag, data, [&] {
    return _culebra_value_matches_type(tag, data, a.text);
  });
}

// A check site's interned annotation. The executor's sites are interned when
// compiled; a lowered one cannot carry the address (an AOT binary is another
// process), so it starts null and interns `text` on its first check.
inline const culebra::TypeAnnotation& _culebra_site_annotation(
    const culebra::TypeAnnotation** site, const char* text) {
  std::atomic_ref<const culebra::TypeAnnotation*> ref(*site);
  auto* a = ref.load(std::memory_order_acquire);
  if (!a) {
    a = culebra::shape_registry().intern_annotation(text);
    ref.store(a, std::memory_order_release);
  }
  return *a;
}

inline void _culebra_type_check(const culebra::TypeAnnotation& a, int8_t tag,
                                int64_t data, const char* context,
                                int64_t line, int64_t col) {
  if (_culebra_annotation_admits(a, tag, data)) return;
  throw culebra::CulebraError("TypeError", culebra::format(
      "{} expects {}", context, a.text), line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_type_check(
    int8_t tag, int64_t data, const culebra::TypeAnnotation** site,
    const char* expected, const char* context, int64_t line, int64_t col) {
  _culebra_type_check(_culebra_site_annotation(site, expected), tag, data,
                      context, line, col);
}

// Forward declaration — defined with the call-site thread-locals below.
CULEBRA_RT_KEEP int64_t culebra_runtime_param_pos(int64_t idx,
                                                  int64_t def_line,
                                                  int64_t def_col);

// Typed-parameter check for the user-fn prologue: identical hot path to
// culebra_runtime_type_check, but the report position resolves on the
// FAILURE path only (interp-binder style: positional arg → its own
// expression via set_arg_pos, kwarg-/default-filled → the call site via
// set_call_site, def position as last resort). Keeping the resolution
// cold leaves the success path at exactly one runtime call per typed
// param — the pre-existing cost. Only valid while the thread-locals are
// still the caller's; params at/after the first default snapshot eagerly
// instead (see the prologue).
inline void _culebra_type_check_param(const culebra::TypeAnnotation& a,
                                      int8_t tag, int64_t data,
                                      const char* context, int64_t idx,
                                      int64_t def_line, int64_t def_col) {
  if (_culebra_annotation_admits(a, tag, data)) return;
  auto pos = _jit_unpack_pos(culebra_runtime_param_pos(idx, def_line, def_col));
  throw culebra::CulebraError("TypeError", culebra::format(
      "{} expects {}", context, a.text),
      pos.line, pos.col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_type_check_param(
    int8_t tag, int64_t data, const culebra::TypeAnnotation** site,
    const char* expected, const char* context, int64_t idx, int64_t def_line,
    int64_t def_col) {
  _culebra_type_check_param(_culebra_site_annotation(site, expected), tag,
                            data, context, idx, def_line, def_col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_div_zero(int64_t line,
                                                           int64_t col) {
  throw culebra::CulebraError("ZeroDivisionError", "divide by 0 error",
                              line, col);
}

// --- Numeric runtime helpers (Float-aware arithmetic slow paths) ---
//
// The binary-op step / power algorithm both engines fixed on. The JIT
// emits an inline "both Long" fast path and only calls these when at
// least one operand is Float or the types are mixed.

// Releases its values IFF the enclosing scope exits via C++ exception unwind
// (std::uncaught_exceptions grew since construction) — the single RAII form of
// the callee-cleans-on-throw convention.
// Arm it over the helper's whole body, user dispatch included: the invoke
// helpers only borrow what they are handed (they mint the callee's own +1), so
// a dispatch throw strands the caller's temps exactly like a direct error does
// and this guard is the one releaser for both. A value that needs no cleanup
// on some path is passed as nil
// (releasing nil is a no-op), which models conditional-ownership gates like
// `own_receiver`. Values release in list order.
struct JitUnwindRelease {
  JitValue v[3];
  int n = 0;
  int exc = 0;
  // Only a refcounted value is worth guarding; a guard holding none (the
  // borrowed-receiver form of a helper, say) asks nothing of the exception
  // state — uncaught_exceptions() is a thread-local read, and the helpers
  // that construct one of these sit on the property-read and call paths.
  JitUnwindRelease(std::initializer_list<JitValue> vals) {
    assert(vals.size() <= 3);
    for (auto& x : vals)
      if (_is_refcounted_value(x)) v[n++] = x;
    if (n) exc = std::uncaught_exceptions();
  }
  JitUnwindRelease(const JitUnwindRelease&) = delete;
  JitUnwindRelease& operator=(const JitUnwindRelease&) = delete;
  // The values are handed on to a callee that consumes them on every exit.
  void disarm() { n = 0; }
  ~JitUnwindRelease() {
    if (n == 0 || std::uncaught_exceptions() <= exc) return;
    for (int i = 0; i < n; i++)
      culebra_runtime_value_release(v[i].tag, v[i].data);
  }
};

// Invoke a method closure with an explicit `self`. Returns the +1 result.
//
// The values passed in are BORROWED: each helper mints the +1 the
// callee-consumes ABI requires, and the callee consumes it on EVERY exit — a
// compiled frame releases its slots on a normal return and through its
// fn-level cleanup pad on a throw, and native endpoints hold theirs in RAII
// (see _jit_bound_method_thunk). So these helpers are refcount-neutral on both
// paths, and a caller may hand them elements it only borrows (an array's slots
// during a sort, a dict's stored keys during a lookup) without the user body's
// throw corrupting the owner's refcounts. A caller holding a `+1` temp of its
// own releases that temp itself on the unwind edge.
//
// Each is an implicit entry (a dunder, a protocol method), so it lends the
// published op position as the call site (JitBorrowedCallSite).

inline JitValue _culebra_invoke_method1(JitClosure* cls, JitValue self,
                                        JitValue arg) {
  culebra_runtime_value_retain(self.tag, self.data);
  culebra_runtime_value_retain(arg.tag, arg.data);
  JitValue args[1] = {arg};
  JitBorrowedCallSite site;
  return _jit_invoke(cls, self, 1, args);
}

inline JitValue _culebra_invoke_method0(JitClosure* cls, JitValue self) {
  culebra_runtime_value_retain(self.tag, self.data);
  JitBorrowedCallSite site;
  return _jit_invoke(cls, self, 0, nullptr);
}

inline JitValue _culebra_invoke_method2(JitClosure* cls, JitValue self,
                                        JitValue a1, JitValue a2) {
  culebra_runtime_value_retain(self.tag, self.data);
  culebra_runtime_value_retain(a1.tag, a1.data);
  culebra_runtime_value_retain(a2.tag, a2.data);
  JitValue args[2] = {a1, a2};
  JitBorrowedCallSite site;
  return _jit_invoke(cls, self, 2, args);
}

// The protocol member `obj` carries under one of the well-known names
// (`__drop__` / `iter` / `has_next` / `next`), or null: a Function there is a
// member, anything else is data that happens to use the name (a parsed
// `{"next": "…"}`). The ONE place that question is answered — every
// protocol consumer asks here (or one of the two named questions below)
// rather than probing for the key, which is what lets the binding contract
// constrain Functions alone (_culebra_check_well_known_prop);
// check_protocol_member_door.sh holds it.
//
// The answer is held (JitHeldMethod) for as long as the caller keeps it: an
// own slot or a plain proto can be written under the call, a class meta's
// method cannot (the instance keeps its meta alive), so only that is lent.
// A caller that only asks whether the member is there uses
// _has_protocol_member.
inline JitHeldMethod _protocol_member(JitObject* obj, JitKeyName name) {
  JitObject* holder = obj;
  auto idx = obj->find_slot(name);
  if (idx == static_cast<size_t>(-1) && obj->proto()) {
    holder = obj->proto();
    idx = holder->find_slot(name);
  }
  if (idx == static_cast<size_t>(-1)) return {};
  const JitValue& v = holder->slots[idx].value;
  if (v.tag != TAG_FUNC) return {};
  auto* fn = reinterpret_cast<JitClosure*>(v.data);
  if (!holder->is_class_meta) return JitHeldMethod::hold(fn);
  assert(holder->specials && holder->specials->sealed);
  return JitHeldMethod::lend(fn);
}
inline bool _has_protocol_member(JitObject* obj, JitKeyName name) {
  auto* entry = _find_property(obj, name);
  return entry && entry->value.tag == TAG_FUNC;
}

inline void _culebra_eq_walks_hold();

// Run a user equality method — `__eq__` or `eq`, the operator's step or a
// key probe's. The containers a walk is holding are pinned first: the method
// may drop the last reference to either. The return is coerced via `to_bool`
// semantics (Bool/Long/Float), matching the interpreter's `_invoke_user_eq`
// so a non-Bool `eq` agrees across backends (and, like interp, throws on a
// non-coercible return).
inline bool _culebra_ask_equal(JitClosure* cls, JitValue self, JitValue other) {
  _culebra_eq_walks_hold();
  return _extract_bool_and_release(_culebra_invoke_method1(cls, self, other));
}

// The `eq` both Objects state (a derived one states none), asked of the
// pair; nullopt when either has none.
inline std::optional<bool> _jit_object_user_eq(JitObject* a, JitObject* b) {
  // Through the special table: this runs for every pair of Objects a
  // container comparison or a key probe meets, most of which carry no `eq`.
  const JitValue va{TAG_OBJECT, reinterpret_cast<int64_t>(a)};
  const JitValue vb{TAG_OBJECT, reinterpret_cast<int64_t>(b)};
  auto cls = _lookup_special(va.tag, va.data, Special::EqTrait);
  if (!cls || !_lookup_special(vb.tag, vb.data, Special::EqTrait))
    return std::nullopt;
  return _culebra_ask_equal(cls, va, vb);
}

// Look up a Function-typed property on a JitObject by name.
// Walk own props then (optionally) the proto chain (one level) for a
// matching property. Returns nullptr if absent. Shared helper for
// every property reader on the JIT side; keeps the proto-fallthrough
// rule in a single place.
inline const JitObjectEntry* _find_property(JitObject* obj,
                                             JitKeyName key) {
  auto idx = obj->find_slot(key);
  if (idx != static_cast<size_t>(-1)) return &obj->slots[idx];
  if (obj->proto()) {
    idx = obj->proto()->find_slot(key);
    if (idx != static_cast<size_t>(-1)) return &obj->proto()->slots[idx];
  }
  return nullptr;
}

// Whether a method is one `@derive` supplied. The one reader of
// JIT_CLOSURE_DERIVED.
inline bool _derived_method(const JitClosure* fn) {
  return fn->flags & JIT_CLOSURE_DERIVED;
}

// An Object key's hash (Hashable structural conformance): its hand-written
// `hash()`, or the field walk a derived one and an enum variant share — so a
// field with no hash answers nullopt, with it in `*unhashable`, rather than
// raising. Nullopt with the object itself when it has neither. A `hash()`
// that returns no Long raises as the builtin does (positionless: the
// caller's op position anchors it).
inline std::optional<size_t> _jit_try_object_hash(JitObject* obj,
                                                  JitValue* unhashable) {
  if (_jit_is_desc(TAG_OBJECT, reinterpret_cast<int64_t>(obj)))
    return _jit_try_hash(_jit_desc_value(reinterpret_cast<int64_t>(obj)),
                         unhashable);
  auto cls = _lookup_special(TAG_OBJECT, reinterpret_cast<int64_t>(obj),
                            Special::Hash);
  if (cls && !_derived_method(cls)) {
    auto r = _culebra_invoke_method0(
        cls, {TAG_OBJECT, reinterpret_cast<int64_t>(obj)});
    if (r.tag != TAG_LONG) {
      _culebra_value_release_impl(r.tag, r.data);
      throw culebra::CulebraError("TypeError", "hash() must return Long");
    }
    return std::hash<int64_t>{}(r.data);
  }
  if (cls || _jit_enum_name(obj)) {
    auto h = _jit_try_derived_hash(obj, unhashable);
    if (!h) return std::nullopt;
    return std::hash<int64_t>{}(*h);
  }
  *unhashable = {TAG_OBJECT, reinterpret_cast<int64_t>(obj)};
  return std::nullopt;
}

// The closure that fills special slot `s` on `obj`, or null — one answer for
// the class table (_jit_fill_specials) and for the by-name lookup an instance
// with a special-named slot of its own takes. A derived `eq` fills none: it
// states no equality (JitSpecialTable::eq_by_fields).
inline JitHeldMethod _special_closure(JitObject* obj, Special s) {
  auto fn = _protocol_member(obj, special_key(s));
  if (fn && s == Special::EqTrait && _derived_method(fn)) return {};
  return fn;
}

// What a lookup of a trait default asks: the method, to call it (a worker
// rebuilds one it was shipped, and two traits that supply it raise the
// ambiguity), or only what is there (neither happens).
enum class JitDefaultAsk : uint8_t { Resolve, Peek };
struct JitTraitDefault {
  // Found: `fn`, owned by its trait's table. Ambiguous and Pending only come
  // back to a Peek: two traits supply it, or a shipped one is not rebuilt.
  enum Kind : uint8_t { None, Found, Ambiguous, Pending };
  Kind kind = None;
  JitClosure* fn = nullptr;
  explicit operator bool() const { return kind != None; }
};
inline JitTraitDefault _jit_find_trait_default(JitObject* obj, const char* key,
                                               JitDefaultAsk ask);
// Bit per Special: a trait default of its name is registered or shipped.
inline uint32_t _jit_defaulted_specials();

// Whether `o` (its own slots, then its class's) answers `s`'s question
// itself, so that no trait default of `s`'s group (special_group) answers
// it: a member of the name `s`, data included (a field shadows a default as
// it does a method), or a method of another name in the group (a derived
// `eq`, which fills no special slot, too).
inline bool _jit_states_group(JitObject* o, Special s) {
  if (_find_property(o, special_key(s))) return true;
  const uint32_t others =
      special_group(s) & ~(uint32_t{1} << static_cast<size_t>(s));
  for (uint32_t g = others; g; g &= g - 1) {
    const auto t = static_cast<Special>(std::countr_zero(g));
    if (_has_protocol_member(o, special_key(t))) return true;
  }
  return false;
}

// `meta`'s table (an instance `obj` of it asking) filled with the trait
// defaults the class inherits: each special whose group the class has no
// member of (_jit_states_group) takes the default of its name, if one. Only
// peeked: a clash, or a default a worker was shipped and has not rebuilt, is
// left to the by-name lookup, which raises the one and rebuilds the other
// where the name is asked for — so a worker rebuilds only what it calls.
// Stamped with the generation read first, so a default installed meanwhile
// is picked up by the next fill.
inline void _jit_fill_inherited_specials(JitObject* obj, JitObject* meta) {
  assert(!_jit_answers_for_itself(obj) &&
         "a class's table is filled only from an instance answering as it");
  auto& t = *meta->specials;
  const uint64_t gen =
      culebra::trait_default_generation().load(std::memory_order_relaxed);
  uint32_t inherited = 0, by_name = 0;
  for (size_t i = 0; i < static_cast<size_t>(Special::Count); i++) {
    const auto s = static_cast<Special>(i);
    auto own = _special_closure(meta, s);  // the meta's own: lent
    JitClosure* fn = own.get();
    if (!fn && !_jit_states_group(meta, s)) {
      auto d = _jit_find_trait_default(obj, special_name(s),
                                       JitDefaultAsk::Peek);
      if (d.kind == JitTraitDefault::Found) {
        fn = d.fn;
        inherited |= uint32_t{1} << i;
      } else if (d) {
        by_name |= uint32_t{1} << i;
      }
    }
    t.fn[i] = fn;
  }
  t.inherited = inherited;
  t.by_name = by_name;
  t.defaulted = _jit_defaulted_specials();
  t.defaults_gen = gen;
}

// `meta`'s table with the defaults it inherits as of now: filled again first
// once a trait or a default has changed anywhere.
inline bool _jit_specials_stale(JitObject* meta) {
  return meta->specials->defaults_gen !=
         culebra::trait_default_generation().load(std::memory_order_relaxed);
}
inline const JitSpecialTable& _jit_fresh_specials(JitObject* obj,
                                                  JitObject* meta) {
  if (_jit_specials_stale(meta)) [[unlikely]]
    _jit_fill_inherited_specials(obj, meta);
  return *meta->specials;
}

// The two questions the executor and compiled code ask about an Object's
// shape, by name — so no well-known key is spelled outside this file's
// protocol code. `next` is what shapes an iterator (it resolves the lazy
// method set); `iter` makes an Object drive itself in a `for`, where a plain
// one is walked by its keys.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool
culebra_runtime_is_iterator_shaped(JitObject* obj) {
  return _has_protocol_member(obj, "next");
}
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool
culebra_runtime_has_iter_method(JitObject* obj) {
  return _has_special(TAG_OBJECT, reinterpret_cast<int64_t>(obj),
                      Special::Iter);
}

// Where a value keeps its special methods, decided once: a class instance
// answers from its meta's table (one load), which holds the trait defaults
// the class inherits as well (filled again here once a trait or a default has
// changed), unless its own shape carries a special name, which is the only way
// an own slot could shadow the class's method — then, as for a plain object,
// the name lookup runs (own slots first, the proto after: _find_property's
// rule), and a class instance's trait default after them. Asking for two
// names (`==` wants `__eq__` and `eq`) then walks the shapes once. A name the
// table leaves to the by-name lookup (JitSpecialTable::by_name) is asked for
// by name either way, and so is a trait default an instance whose traits are
// its own (_jit_answers_for_itself) asks for.
//
// `s(...)` answers the method, to call it; `has(...)` only whether there is
// one — so a type test or a `for` head asking whether a value drives itself
// rebuilds no shipped default and raises no ambiguity; calling it does.
struct SpecialLookup {
  JitObject* obj = nullptr;                // null: nothing to look up
  const JitSpecialTable* table = nullptr;  // non-null: read the slot
  JitHeldMethod operator()(Special s) const {
    return find(s, JitDefaultAsk::Resolve).method;
  }
  bool has(Special s) const { return find(s, JitDefaultAsk::Peek).there; }

 private:
  struct Found {
    JitHeldMethod method;
    bool there = false;
  };
  static Found inherited(JitObject* obj, Special s, JitDefaultAsk ask) {
    auto d = _jit_find_trait_default(obj, special_name(s), ask);
    return {JitHeldMethod::hold(d.fn), static_cast<bool>(d)};
  }
  // `t`'s slot for `s`: the class's own method is lent (its meta cannot
  // change); one it inherits is its trait's, which a re-declaration
  // releases: held.
  Found slot(const JitSpecialTable& t, Special s, JitDefaultAsk ask) const {
    const auto i = static_cast<size_t>(s);
    if (t.by_name >> i & 1) return inherited(obj, s, ask);
    JitClosure* fn = t.fn[i];
    // The class's own method answers every instance alike; a default, or
    // none, rests on conformance, which may be this instance's own.
    bool own = fn && !(t.inherited >> i & 1);
    if (!own && (t.defaulted >> i & 1) && _jit_answers_for_itself(obj))
      return inherited(obj, s, ask);
    if (!fn) return {};
    if (!own) return {JitHeldMethod::hold(fn), true};
    // A class's own method is only ever here once the table is sealed.
    assert(t.sealed);
    return {JitHeldMethod::lend(fn), true};
  }
  Found find(Special s, JitDefaultAsk ask) const {
    if (table) return slot(*table, s, ask);
    if (!obj) return {};
    if (auto fn = _special_closure(obj, s)) return {std::move(fn), true};
    // Only a class instance inherits, and only where neither it nor its
    // class answers the question: its class's table then holds the answer.
    auto* meta = obj->proto();
    if (!meta || !meta->is_class_meta || _jit_states_group(obj, s)) return {};
    if (_jit_answers_for_itself(obj)) return inherited(obj, s, ask);
    return slot(_jit_fresh_specials(obj, meta), s, ask);
  }
};

inline SpecialLookup _special_lookup(int8_t tag, int64_t data) {
  if (tag != TAG_OBJECT) return {};
  auto* obj = reinterpret_cast<JitObject*>(data);
  auto* meta = obj->proto();
  if (meta && meta->is_class_meta && !obj->is_dict &&
      !(obj->shape && obj->shape->any_special)) {
    // A stale table is filled again only from an instance whose answers are
    // its class's; any other asks by name this once.
    if (_jit_specials_stale(meta)) [[unlikely]] {
      if (_jit_answers_for_itself(obj)) return {obj, nullptr};
      _jit_fill_inherited_specials(obj, meta);
    }
    return {obj, meta->specials};
  }
  // A plain shaped Object whose shape never took a special name has none to
  // find (a dict's names are not in its shape, so it takes the lookup).
  if (!meta && !obj->is_dict && obj->shape && !obj->shape->any_special)
    return {};
  return {obj, nullptr};
}

// The special method `s` an operator or protocol reaches on `tag:data`, or
// null.
inline JitHeldMethod _lookup_special(int8_t tag, int64_t data, Special s) {
  return _special_lookup(tag, data)(s);
}
// Whether `tag:data` has the special method `s`, without calling it.
inline bool _has_special(int8_t tag, int64_t data, Special s) {
  return _special_lookup(tag, data).has(s);
}

// Invoke a special method `recv.<name>(arg)`. Returns the +1 result
// or std::nullopt.
// `line`, when given, is the operator's own position, published before the
// lookup (which can raise an ambiguous default) and for the dunder's entry;
// a caller with none has published it already.
inline std::optional<JitValue> _try_special_binop(int8_t rt, int64_t rd,
                                                 int8_t at, int64_t ad,
                                                 Special s, int64_t line = 0,
                                                 int64_t col = 0) {
  if (rt != TAG_OBJECT) return std::nullopt;
  if (line) culebra_runtime_set_op_pos(line, col);
  auto cls = _lookup_special(rt, rd, s);
  if (!cls) return std::nullopt;
  return _culebra_invoke_method1(cls, {rt, rd}, {at, ad});
}

inline std::optional<JitValue> _try_special_unary(int8_t t, int64_t d,
                                                 Special s, int64_t line,
                                                 int64_t col) {
  if (t != TAG_OBJECT) return std::nullopt;
  if (line) culebra_runtime_set_op_pos(line, col);
  auto cls = _lookup_special(t, d, s);
  if (!cls) return std::nullopt;
  return _culebra_invoke_method0(cls, {t, d});
}

// Invoke `__str__` on an Object, copying the returned String into an
// owned std::string and releasing the method's +1 return. Returns
// nullopt for non-Objects or Objects without `__str__`; throws on
// non-String returns so a buggy method fails loudly.
inline std::optional<std::string> _try_str_special(int8_t type, int64_t data) {
  auto r = _try_special_unary(type, data, Special::Str);
  if (!r) return std::nullopt;
  if (r->tag != TAG_STRING && r->tag != TAG_STRINGVIEW) {
    _culebra_value_release_impl(r->tag, r->data);
    throw culebra::CulebraError("TypeError",
                                "__str__ must return a String");
  }
  std::string out(_culebra_str_view(r->tag, r->data));
  _culebra_value_release_impl(r->tag, r->data);
  return out;
}

// Arithmetic binop `lhs OP rhs` (`s` one of `Add`..`Matmul`) through the
// operands' methods, the first that is there, in arith_asks' order. A
// method is picked by its name, so one that does not take the other
// operand raises (its parameter's TypeError, or DispatchError among
// overloads) rather than passing on. Callers fall back to the numeric path
// otherwise.
inline std::optional<JitValue> _dispatch_arith_special(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, Special s, int64_t line,
    int64_t col) {
  for (auto [right, m] : arith_asks(s))
    if (auto r = right ? _try_special_binop(rt, rd, lt, ld, m, line, col)
                       : _try_special_binop(lt, ld, rt, rd, m, line, col))
      return r;
  return std::nullopt;
}

// Forward decl — body is further down with the other Tensor runtime entries.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_binop(
    int8_t lt, int64_t ld, int8_t rt_, int64_t rd, int64_t op_id);

// Routes binop through the Tensor runtime when either operand is a
// Tensor. M2.0 requires both operands to be Tensor; scalar broadcast
// lands in M2.1.
inline std::optional<JitValue> _try_tensor_binop(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, int op_id, const char* op,
    int64_t line, int64_t col) {
  if (lt != TAG_TENSOR && rt != TAG_TENSOR) return std::nullopt;
  // Only Tensor and numeric operands lift. Anything else is the same
  // canonical arithmetic type error the interp reports, not the terse one
  // `_culebra_coerce_num` would raise from inside the lift.
  auto liftable = [](int8_t t) {
    return t == TAG_TENSOR || t == TAG_LONG || t == TAG_FLOAT;
  };
  if (!liftable(lt) || !liftable(rt)) {
    culebra::throw_arith_type_error(op, _culebra_tag_name(lt),
                                    _culebra_tag_name(rt), line, col);
  }
  auto* t = culebra_runtime_tensor_binop(lt, ld, rt, rd, op_id);
  return JitValue{TAG_TENSOR, reinterpret_cast<int64_t>(t)};
}

// `culebra_runtime_num_<name>_borrow` is the full semantics WITHOUT
// touching the operands' refs — the lowering's contract, where operands
// stay owned by the frame's registers and a try handler's release ladder
// is the one releaser.
#define CUL_NUM_BINOP(name, opstr, method, expr, op_id)                 \
  CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue                            \
  culebra_runtime_num_##name##_borrow(                                  \
      int8_t lt, int64_t ld, int8_t rt, int64_t rd,                     \
      int64_t line, int64_t col) {                                      \
    if (auto r = _try_tensor_binop(lt, ld, rt, rd, op_id, opstr, line,  \
                                   col))                                \
      return *r;                                                        \
    if (auto r = _dispatch_arith_special(lt, ld, rt, rd, method, line,  \
                                         col))                          \
      return *r;                                                        \
    _arith_guard_numeric(opstr, lt, rt, line, col);                     \
    auto a = _culebra_coerce_num(lt, ld);                               \
    auto b = _culebra_coerce_num(rt, rd);                               \
    return {TAG_FLOAT, _culebra_double_to_bits(expr)};                  \
  }
CUL_NUM_BINOP(sub, "-", Special::Sub, a - b, static_cast<int>(culebra::Op::Sub))
CUL_NUM_BINOP(mul, "*", Special::Mul, a * b, static_cast<int>(culebra::Op::Mul))
#undef CUL_NUM_BINOP

// Forward decl — body is further down with the other Array runtime entries.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_concat(
    JitArray* a, JitArray* b);

// `+` is the only arithmetic op that also concatenates, so it gets a
// hand-written body instead of CUL_NUM_BINOP. String / StringView operands on
// both sides yield a new owned String, two Arrays a new Array; mixed types
// (e.g. String + Long) fall through to _culebra_coerce_num, which throws
// TypeError — use interpolation `"{x}"` for those.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_num_add_borrow(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, int64_t line, int64_t col) {
  if (auto r = _try_tensor_binop(lt, ld, rt, rd,
                                  static_cast<int>(culebra::Op::Add), "+",
                                  line, col))
    return *r;
  if (auto r = _dispatch_arith_special(lt, ld, rt, rd, Special::Add, line,
                                       col))
    return *r;
  bool ls = (lt == TAG_STRING || lt == TAG_STRINGVIEW);
  bool rs = (rt == TAG_STRING || rt == TAG_STRINGVIEW);
  if (ls && rs) {
    return {TAG_STRING,
            reinterpret_cast<int64_t>(culebra_runtime_str_concat(
                culebra_runtime_strlike_to_cstr(lt, ld),
                culebra_runtime_strlike_to_cstr(rt, rd)))};
  }
  if (lt == TAG_ARRAY && rt == TAG_ARRAY) {
    return {TAG_ARRAY,
            reinterpret_cast<int64_t>(culebra_runtime_array_concat(
                reinterpret_cast<JitArray*>(ld),
                reinterpret_cast<JitArray*>(rd)))};
  }
  _arith_guard_numeric("+", lt, rt, line, col);
  auto a = _culebra_coerce_num(lt, ld);
  auto b = _culebra_coerce_num(rt, rd);
  return {TAG_FLOAT, _culebra_double_to_bits(a + b)};
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_num_div_borrow(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, int64_t line, int64_t col) {
  if (auto r = _try_tensor_binop(lt, ld, rt, rd,
                                  static_cast<int>(culebra::Op::Div), "/",
                                  line, col))
    return *r;
  if (auto r = _dispatch_arith_special(lt, ld, rt, rd, Special::Div, line,
                                       col))
    return *r;
  _arith_guard_numeric("/", lt, rt, line, col);
  auto a = _culebra_coerce_num(lt, ld);
  auto b = _culebra_coerce_num(rt, rd);
  if (b == 0.0) throw culebra::CulebraError("ZeroDivisionError", "divide by 0 error");
  return {TAG_FLOAT, _culebra_double_to_bits(a / b)};
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_num_mod_borrow(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, int64_t line, int64_t col) {
  if (auto r = _dispatch_arith_special(lt, ld, rt, rd, Special::Mod, line,
                                       col))
    return *r;
  _arith_guard_numeric("%", lt, rt, line, col);
  auto a = _culebra_coerce_num(lt, ld);
  auto b = _culebra_coerce_num(rt, rd);
  if (b == 0.0) throw culebra::CulebraError("ZeroDivisionError", "divide by 0 error");
  return {TAG_FLOAT, _culebra_double_to_bits(std::fmod(a, b))};
}

// `@` (matmul) has no numeric meaning: always `__matmul__` or `__rmatmul__`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_num_matmul_borrow(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, int64_t line, int64_t col) {
  if (auto r = _dispatch_arith_special(lt, ld, rt, rd, Special::Matmul, line,
                                       col))
    return *r;
  culebra::throw_arith_type_error("@", _culebra_tag_name(lt),
                                  _culebra_tag_name(rt), line, col);
}

// Extract a boolean from a special method's +1 return value and release
// the (potentially heap-backed) result. Matches `Value::to_bool`:
// accepts Bool/Long/Float and throws a TypeError on anything else, so
// a comparison method that forgets to return a boolean fails loudly.
inline bool _extract_bool_and_release(JitValue v) {
  bool b;
  if (v.tag == TAG_BOOL) b = v.data != 0;
  else if (v.tag == TAG_LONG) b = v.data != 0;
  else if (v.tag == TAG_FLOAT) b = _culebra_float_to_double(v.data) != 0.0;
  else {
    // Match interp's `Value::to_bool()` message so cross-backend
    // try/catch text comparisons stay aligned.
    auto got = std::string(_culebra_tag_name(v.tag));
    _culebra_value_release_impl(v.tag, v.data);
    throw culebra::CulebraError("TypeError",
        culebra::type_mismatch_message("Bool, Long, or Float", got));
  }
  _culebra_value_release_impl(v.tag, v.data);
  return b;
}

// extern "C" entry points for the comparison helpers. One per
// operator so the JIT can look them up by name. The `_borrow` twin never
// touches the operands' refs (the bytecode VM's contract).
// --- `==` ---
//
// One rule, answered in one place: `__eq__` on either side, then an `eq` both
// sides state, then structure. Every comparison that means "equal" asks
// _culebra_value_equal — the operator, `contains`, `index_of`, a derived
// `cmp` — and so does the structural walk for each pair of elements, which is
// what makes `[a] == [b]` agree with `a == b` (and with `a` and `b` being one
// key). check_value_equal_door.sh holds it.

// One level of a walk: the depth guard every value walker takes, and the two
// containers being walked. A user `__eq__` / `eq` met further in may drop the
// last reference to either, so they are retained once one is about to run
// (_culebra_eq_walks_hold) — and not before, which is what keeps a comparison
// that meets no such method free of refcount traffic. Linked through the C
// stack, where the collector sees them.
struct JitEqWalk {
  culebra::ValueWalkFrame depth;
  JitValue a, b;
  JitEqWalk* up;
  bool held = false;
  JitEqWalk(JitValue a_, JitValue b_)
      : a(a_), b(b_), up(_jit_thread.eq_walk) {
    _jit_thread.eq_walk = this;
  }
  ~JitEqWalk() {
    _jit_thread.eq_walk = up;
    if (!held) return;
    _culebra_value_release_impl(a.tag, a.data);
    _culebra_value_release_impl(b.tag, b.data);
  }
  JitEqWalk(const JitEqWalk&) = delete;
  JitEqWalk& operator=(const JitEqWalk&) = delete;
};

// Innermost outward, up to the first level an earlier call already held:
// everything beyond it was held by that same call.
inline void _culebra_eq_walks_hold() {
  for (auto* w = _jit_thread.eq_walk; w && !w->held; w = w->up) {
    culebra_runtime_value_retain(w->a.tag, w->a.data);
    culebra_runtime_value_retain(w->b.tag, w->b.data);
    w->held = true;
  }
}

inline bool _culebra_any_key_values_equal(JitObject* a, JitObject* b);

// An Array's or a Tuple's walk. By index, against both sizes every step: a
// user `eq` run for one pair may have resized either.
inline bool _culebra_items_equal(int8_t tag, JitArray* a, JitArray* b) {
  if (a == b) return true;
  if (a->size != b->size) return false;
  // After the size fast-fail so a mismatched probe never pays the frame.
  JitEqWalk walk({tag, reinterpret_cast<int64_t>(a)},
                 {tag, reinterpret_cast<int64_t>(b)});
  for (size_t i = 0; i < a->size && i < b->size; i++) {
    const JitValue x = a->items[i], y = b->items[i];
    if (!_culebra_value_equal(x.tag, x.data, y.tag, y.data)) return false;
  }
  return a->size == b->size;
}

// The structure of two values, their elements compared by `==`'s rule. Strings
// compare by contents; a Function by identity. Long↔Float cross-type uses
// numeric equality (`1 == 1.0`). Only _culebra_value_equal calls this.
inline bool _culebra_structure_equal(int8_t t1, int64_t d1, int8_t t2,
                                     int64_t d2) {
  if (t1 != t2) {
    // Numeric cross-type, by value and exactly.
    if ((t1 == TAG_LONG || t1 == TAG_FLOAT) &&
        (t2 == TAG_LONG || t2 == TAG_FLOAT)) {
      return _culebra_num_cross_cmp(t1, d1, t2, d2) == 0.0;
    }
    // String/StringView byte-equality across flavors.
    if ((t1 == TAG_STRING || t1 == TAG_STRINGVIEW) &&
        (t2 == TAG_STRING || t2 == TAG_STRINGVIEW)) {
      return _culebra_str_view(t1, d1) == _culebra_str_view(t2, d2);
    }
    return false;
  }
  switch (t1) {
    case TAG_NIL: return true;
    case TAG_BOOL: return (d1 != 0) == (d2 != 0);
    case TAG_LONG: return d1 == d2;
    case TAG_FLOAT:
      return _culebra_float_to_double(d1) == _culebra_float_to_double(d2);
    case TAG_STRING:
    case TAG_STRINGVIEW:
      return _culebra_str_view(t1, d1) == _culebra_str_view(t2, d2);
    case TAG_TUPLE:
    case TAG_ARRAY:
      return _culebra_items_equal(t1, reinterpret_cast<JitArray*>(d1),
                                  reinterpret_cast<JitArray*>(d2));
    case TAG_SET: {
      // Set eq: same size and every element of `a` is present in `b`'s
      // index, looked up by the hash `a` stores it under. Membership is key
      // equality (JitValueEq), and _set_all holds each member its probe
      // could drop.
      auto* a = reinterpret_cast<JitSet*>(d1);
      auto* b = reinterpret_cast<JitSet*>(d2);
      if (a == b) return true;
      if (a->members.size() != b->members.size()) return false;
      if (!b->index) return false;
      JitEqWalk walk({t1, d1}, {t2, d2});
      return _set_all(a, [&](const JitHashedKey& m) {
        return b->index->contains(m);
      });
    }
    case TAG_OBJECT: {
      // Nominal first, then structural: same class (and, for a variant, the
      // same parent enum), then the same own slots — data fields only now,
      // since methods live on the shared proto and the class tag is not a
      // slot at all. Order-independent. The names are interned, so the
      // identity test is a pointer compare, and two plain dicts pass it with
      // both null (same-class same-field instances compare equal, a Point and
      // a Circle of the same shape do not, and neither does a dict wearing an
      // instance's fields).
      auto* a = reinterpret_cast<JitObject*>(d1);
      auto* b = reinterpret_cast<JitObject*>(d2);
      if (a == b) return true;
      // A generator is where its body stands, which no slot shows.
      if (a->is_gen_frame || b->is_gen_frame) return false;
      // So is a handle where its C++ half points.
      if (a->has_handle || b->has_handle)
        return a->has_handle && b->has_handle && a->handle->same(*b->handle);
      if (_jit_meta_class_name(a) != _jit_meta_class_name(b)) return false;
      if (_jit_meta_enum_name(a) != _jit_meta_enum_name(b)) return false;
      if (a->prop_size() != b->prop_size()) return false;
      JitEqWalk walk({t1, d1}, {t2, d2});
      bool eq = true;
      // for_each walks by index, and both values are read before the pair
      // is compared: a user `eq` may add a slot to either side.
      a->for_each([&](std::string_view name, const JitObjectEntry& e) {
        if (!eq) return;
        auto idx = b->find_slot(name);
        if (idx == static_cast<size_t>(-1)) { eq = false; return; }
        const JitValue x = e.value, y = b->slots[idx].value;
        if (!_culebra_value_equal(x.tag, x.data, y.tag, y.data)) eq = false;
      });
      if (!eq) return false;
      return _culebra_any_key_values_equal(a, b);
    }
    default: return d1 == d2;  // func: identity
  }
}

// The first two steps of `==`, which only an Object can take: `__eq__` on
// either side, then an `eq` stated on both (not a derived one). Two `desc`
// values, which state neither, answer first, by what they hold. Most of
// what a container holds has neither, so each name is looked up only once the
// step before it has not answered — a dict pays a hash probe per name. Nullopt
// when neither side answers, and structure decides.
inline std::optional<bool> _culebra_user_equal(int8_t t1, int64_t d1,
                                               int8_t t2, int64_t d2) {
  if (_jit_is_desc(t1, d1) && _jit_is_desc(t2, d2)) {
    if (d1 == d2) return true;
    const JitValue x = _jit_desc_value(d1), y = _jit_desc_value(d2);
    return _culebra_value_equal(x.tag, x.data, y.tag, y.data);
  }
  const SpecialLookup a = _special_lookup(t1, d1), b = _special_lookup(t2, d2);
  // `==` is commutative, so try either side's `__eq__`.
  if (auto f = a(Special::Eq)) return _culebra_ask_equal(f, {t1, d1}, {t2, d2});
  if (auto f = b(Special::Eq)) return _culebra_ask_equal(f, {t2, d2}, {t1, d1});
  // A stated `eq` on both sides: the operator then agrees with key equality,
  // which asks the same `eq`.
  if (auto f = a(Special::EqTrait); f && b(Special::EqTrait))
    return _culebra_ask_equal(f, {t1, d1}, {t2, d2});
  return std::nullopt;
}

[[gnu::always_inline]] inline bool _culebra_value_equal(int8_t t1, int64_t d1,
                                                        int8_t t2, int64_t d2) {
  // The two commonest elements, without a call.
  if (t1 == TAG_LONG && t2 == TAG_LONG) return d1 == d2;
  if (t1 == TAG_STRING && t2 == TAG_STRING)
    return _culebra_str_view(t1, d1) == _culebra_str_view(t2, d2);
  // Only an Object carries `__eq__` / `eq`.
  if (t1 == TAG_OBJECT || t2 == TAG_OBJECT) {
    if (auto e = _culebra_user_equal(t1, d1, t2, d2)) return *e;
  }
  return _culebra_structure_equal(t1, d1, t2, d2);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_value_equal_borrow(
    int8_t t1, int64_t d1, int8_t t2, int64_t d2) {
  return _culebra_value_equal(t1, d1, t2, d2);
}

// --- `<` `<=` `>` `>=` ---
//
// One rule, answered in one place, by what the left operand is: an Object
// answers with its `__lt__` / `__le__`, then its `cmp`; two Tuples by their
// first pair that is not `==`; everything else by _culebra_scalar_order.
// Every comparison that means "ordered before" asks _culebra_value_order —
// the operators, the sorts and their keys, min / max and theirs, a derived
// `cmp` — which is what makes a key or a field order as the value itself
// does. check_value_order_door.sh holds it.

// Comparable-trait fallback: derive ordering from a user/derived
// `cmp(other)` when no `__lt__`/`__le__` dunder is present.
inline std::optional<int64_t> _special_cmp(int8_t t1, int64_t d1,
                                          int8_t t2, int64_t d2) {
  if (auto r = _try_special_binop(t1, d1, t2, d2, Special::Cmp)) {
    if (r->tag == TAG_LONG) return r->data;
    _culebra_value_release_impl(r->tag, r->data);
  }
  return std::nullopt;
}

// `__le__`, else `a < b or a == b` with `==` whole; nullopt without `__lt__`,
// so `cmp` answers.
inline std::optional<bool> _special_le(int8_t t1, int64_t d1,
                                      int8_t t2, int64_t d2) {
  if (auto r = _try_special_binop(t1, d1, t2, d2, Special::Le))
    return _extract_bool_and_release(*r);
  auto lt = _try_special_binop(t1, d1, t2, d2, Special::Lt);
  if (!lt) return std::nullopt;
  return _extract_bool_and_release(*lt) || _culebra_value_equal(t1, d1, t2, d2);
}

[[gnu::always_inline]] inline bool _culebra_value_order(
    Ord op, int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line,
    int64_t col);  // below: a pair of `desc` values asks it again

// An Object on the left: its `__lt__` / `__le__`, then its `cmp`, and with
// neither it does not order. `line`, when given, is the comparison's own
// position: these methods have no call site, so it is published for them to
// lend (a caller with none has published it already). Out of line: the rule
// is inlined wherever something orders, and this arm is the one part of it
// that is not a few instructions.
[[gnu::noinline]] inline bool _culebra_object_order(
    Ord op, int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line,
    int64_t col) {
  // Two `desc` values: their values, the other way round (Rust's Reverse).
  // One of them against anything else falls through to the type error.
  if (_jit_is_desc(t1, d1) && _jit_is_desc(t2, d2)) {
    const JitValue x = _jit_desc_value(d1), y = _jit_desc_value(d2);
    return _culebra_value_order(op, y.tag, y.data, x.tag, x.data, line, col);
  }
  // The method may drop the last reference to a Tuple this pair came from.
  _culebra_eq_walks_hold();
  if (line) culebra_runtime_set_op_pos(line, col);
  switch (op) {
    case Ord::Lt:
      if (auto r = _try_special_binop(t1, d1, t2, d2, Special::Lt))
        return _extract_bool_and_release(*r);
      break;
    case Ord::Le:
      if (auto r = _special_le(t1, d1, t2, d2)) return *r;
      break;
    case Ord::Gt:  // a > b ≡ !(a <= b)
      if (auto r = _special_le(t1, d1, t2, d2)) return !*r;
      break;
    case Ord::Ge:  // a >= b ≡ !(a < b)
      if (auto r = _try_special_binop(t1, d1, t2, d2, Special::Lt))
        return !_extract_bool_and_release(*r);
      break;
  }
  if (auto c = _special_cmp(t1, d1, t2, d2))
    return _ord_holds(op, double(*c), 0.0);
  culebra::throw_compare_type_error(_culebra_tag_name(t1),
                                    _culebra_tag_name(t2), line, col);
}

inline bool _culebra_tuple_order(Ord op, JitArray* a, JitArray* b,
                                 int64_t line, int64_t col);

// Borrow contract: the operands' refs are not touched, on the throw edge
// either — a sort's array still owns the elements it compares.
[[gnu::always_inline]] inline bool _culebra_value_order(
    Ord op, int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line,
    int64_t col) {
  if (t1 == TAG_OBJECT)
    return _culebra_object_order(op, t1, d1, t2, d2, line, col);
  if (t1 == TAG_TUPLE && t2 == TAG_TUPLE)
    return _culebra_tuple_order(op, reinterpret_cast<JitArray*>(d1),
                                reinterpret_cast<JitArray*>(d2), line, col);
  return _culebra_scalar_order(op, t1, d1, t2, d2, line, col);
}

// Two Tuples order by their first pair that is not `==`, as a derived `cmp`
// orders two instances by their fields; with no such pair they are equal.
// The lengths have to match: a shorter Tuple is not a smaller one.
inline bool _culebra_tuple_order(Ord op, JitArray* a, JitArray* b,
                                 int64_t line, int64_t col) {
  if (a->size != b->size)
    culebra::throw_compare_tuple_length_error(a->size, b->size, line, col);
  if (line) culebra_runtime_set_op_pos(line, col);  // for an element's `eq`
  JitEqWalk walk({TAG_TUPLE, reinterpret_cast<int64_t>(a)},
                 {TAG_TUPLE, reinterpret_cast<int64_t>(b)});
  for (size_t i = 0; i < a->size; i++) {
    const JitValue x = a->items[i], y = b->items[i];
    if (_culebra_value_equal(x.tag, x.data, y.tag, y.data)) continue;
    return _culebra_value_order(op, x.tag, x.data, y.tag, y.data, line, col);
  }
  return op == Ord::Le || op == Ord::Ge;
}

// The names the lowering emits calls to, one per operator.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_value_less_borrow(
    int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line, int64_t col) {
  return _culebra_value_order(Ord::Lt, t1, d1, t2, d2, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_value_leq_borrow(
    int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line, int64_t col) {
  return _culebra_value_order(Ord::Le, t1, d1, t2, d2, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_value_greater_borrow(
    int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line, int64_t col) {
  return _culebra_value_order(Ord::Gt, t1, d1, t2, d2, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_value_geq_borrow(
    int8_t t1, int64_t d1, int8_t t2, int64_t d2, int64_t line, int64_t col) {
  return _culebra_value_order(Ord::Ge, t1, d1, t2, d2, line, col);
}

// `a < b`, for the callers that order a collection.
inline bool _culebra_value_less(JitValue a, JitValue b, int64_t line,
                                int64_t col) {
  return _culebra_value_order(Ord::Lt, a.tag, a.data, b.tag, b.data, line,
                              col);
}

// Power with full Python-style semantics:
//   Long ** non-negative Long  → Long (exp-by-squaring, wraps)
//   Long ** negative Long      → Float (promotes via cr_pow)
//   any Float                  → Float
// In-place Tensor compound assignment: `lhs OP= rhs`. When lhs is a
// Tensor that owns its storage and the op is + - * / **, mutate lhs's
// buffer directly (saves the per-step allocation in SGD-style loops).
// Falls back to the regular binop helper for non-Tensor lhs or when
// the in-place precondition fails (so the caller's ABI is identical
// to the regular num_OP helper).
inline JitValue _try_tensor_inplace(int8_t lt, int64_t ld,
                                    int8_t rt, int64_t rd,
                                    culebra::Op op) {
  auto* lhs_t = reinterpret_cast<JitTensor*>(ld);
  culebra::TensorPtr rhs;
  if (rt == TAG_TENSOR) {
    rhs = reinterpret_cast<JitTensor*>(rd)->impl;
  } else {
    // A non-liftable rhs declines here rather than throwing, so the regular
    // binop helper below is the single source of the type error's wording.
    if (rt != TAG_LONG && rt != TAG_FLOAT) return {TAG_NIL, 0};
    rhs = culebra::tensor_scalar(_culebra_coerce_num(rt, rd),
                                 lhs_t->impl->dtype);
  }
  if (culebra::tensor_inplace_binop(*lhs_t->impl, op, std::move(rhs))) {
    culebra_runtime_value_retain(lt, ld);
    return {lt, ld};
  }
  return {TAG_NIL, 0};  // sentinel: in-place did not run
}

// The `_borrow` register-ownership contract, like CUL_NUM_BINOP (the
// Tensor still mutates in place — _try_tensor_inplace only mints the +1
// result ref).
#define CUL_NUM_INPLACE(name, op_enum)                                  \
  CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue                                 \
  culebra_runtime_num_inplace_##name##_borrow(                          \
      int8_t lt, int64_t ld, int8_t rt, int64_t rd,                     \
      int64_t line, int64_t col) {                                      \
    if (lt == TAG_TENSOR) {                                             \
      auto r = _try_tensor_inplace(lt, ld, rt, rd, culebra::op_enum);   \
      if (r.tag != TAG_NIL) return r;                                   \
    }                                                                   \
    return culebra_runtime_num_##name##_borrow(lt, ld, rt, rd, line,    \
                                               col);                    \
  }
CUL_NUM_INPLACE(add, Op::Add)
CUL_NUM_INPLACE(sub, Op::Sub)
CUL_NUM_INPLACE(mul, Op::Mul)
CUL_NUM_INPLACE(div, Op::Div)
// Pow expansion is further down — it needs `culebra_runtime_num_pow_borrow`.

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_num_pow_borrow(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd, int64_t line, int64_t col) {
  if (auto r = _dispatch_arith_special(lt, ld, rt, rd, Special::Pow, line,
                                       col))
    return *r;
  if (lt == TAG_LONG && rt == TAG_LONG) {
    int64_t a = ld, e = rd;
    if (e >= 0) return {TAG_LONG, culebra::ipow_nonneg(a, e)};
    if (a == 0)
      throw culebra::CulebraError("ZeroDivisionError", "divide by 0 error",
                                  static_cast<int>(line),
                                  static_cast<int>(col));
    return {TAG_FLOAT,
            _culebra_double_to_bits(cr_pow(static_cast<double>(a),
                                            static_cast<double>(e)))};
  }
  _arith_guard_numeric("**", lt, rt, line, col);
  auto a = _culebra_coerce_num(lt, ld);
  auto b = _culebra_coerce_num(rt, rd);
  return {TAG_FLOAT, _culebra_double_to_bits(cr_pow(a, b))};
}

CUL_NUM_INPLACE(pow, Op::Pow)
#undef CUL_NUM_INPLACE

// Unary negation: Long → Long (wraps), Float → Float. Non-numeric
// raises type error. Called only from the unary-minus slow path.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_num_neg_borrow(
    int8_t t, int64_t d, int64_t line, int64_t col) {
  if (auto r = _try_special_unary(t, d, Special::Neg, line, col)) return *r;
  if (t == TAG_LONG) return {TAG_LONG, -d};
  if (t == TAG_FLOAT) {
    auto v = _culebra_float_to_double(d);
    return {TAG_FLOAT, _culebra_double_to_bits(-v)};
  }
  culebra::throw_type_mismatch("Long or Float", _culebra_tag_name(t),
                               line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_debugger_break(
    const char* path, int64_t line, int64_t col) {
  std::cerr << culebra::format("\nBreak in {}:{}:{}\n", path, line, col);
  // Show a few lines of source around the break point, if we can open it
  std::ifstream ifs(path);
  if (ifs) {
    std::string src;
    culebra::read_rest(ifs, src);
    std::vector<std::string> lines;
    std::string cur;
    for (auto c : src) {
      if (c == '\n') { lines.push_back(cur); cur.clear(); }
      else cur += c;
    }
    if (!cur.empty()) lines.push_back(cur);

    auto start = line > 2 ? static_cast<size_t>(line) - 3 : 0;
    auto end = std::min(lines.size(),
                        static_cast<size_t>(line) + 2);
    for (auto i = start; i < end; i++) {
      auto marker = (i + 1 == static_cast<size_t>(line)) ? ">" : " ";
      std::cerr << culebra::format("{} {:>4} {}\n", marker, i + 1, lines[i]);
    }
  }
  std::cerr << "\ndebug> ";
  std::string s;
  std::getline(std::cin, s);
  // Any input continues execution (minimal: no commands yet)
}

// --- Array runtime ---

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_new() {
  auto* arr = new JitArray();
  arr->refcount = 1;
  arr->size = 0;
  arr->capacity = 0;
  arr->items = nullptr;
  _gc_register(arr, GC_TAG_ARRAY);
  return arr;
}

// An element block of `cap` slots, a count the program chose: one it cannot
// have is `<what> is too large`.
inline JitValue* _jit_alloc_items(size_t cap, std::string_view what,
                                  int64_t line, int64_t col) {
  if (cap == 0) return nullptr;
  return culebra::alloc_or_too_large(what, line, col,
                                     [&] { return new JitValue[cap]; });
}

// Allocate an Array with `capacity` slots already reserved. Used by
// inlined HOF loops (see emit_inlined_array_map) so per-iteration
// `array_push` doesn't re-grow the buffer log(N) times. `size`
// stays 0 — push fills it as elements arrive.
// An empty Array with room for `capacity` elements. The element block comes
// first, so a failure has no Array to strand.
inline JitArray* _jit_array_new_reserved(int64_t capacity,
                                         std::string_view what) {
  const size_t cap = capacity > 0 ? static_cast<size_t>(capacity) : 0;
  JitValue* items = _jit_alloc_items(cap, what, 0, 0);
  auto* arr = new JitArray();
  arr->refcount = 1;
  arr->size = 0;
  arr->capacity = cap;
  arr->items = items;
  _gc_register(arr, GC_TAG_ARRAY);
  return arr;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_new_reserved(
    int64_t capacity) {
  return _jit_array_new_reserved(capacity, "Array");
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_set_or_push(
    JitArray* arr, int64_t idx, int8_t tag, int64_t data);

// Tuple sits on the JitArray header but is registered under GC_TAG_TUPLE so
// the collector's per-type dispatch treats it as a Tuple. Caller-visible
// immutability is enforced by the IR (mutation ops only accept TAG_ARRAY) —
// there is no mutating runtime entry for Tuple. Its `n` elements live right
// after the header, in the same slab block (CPython's tuple layout): one
// allocation, `items` pointing into it, and `capacity` fixed at `n`, since a
// Tuple is built to its own size and never grows.
//
// Every Tuple is made here, and no Array is, so the tag it is registered
// under says where the elements live (not the tag a value carries: a Tuple is
// read as an Array in many places). The layout cannot say it: an Array's own
// buffer may begin right after its header (a slab page ending where a
// malloc'd block starts), and reading that as a Tuple freed the header into
// the wrong allocator.
constexpr size_t _jit_tuple_bytes(size_t n) {
  return sizeof(JitArray) + n * sizeof(JitValue);
}
static_assert(_jit_tuple_bytes(2) <= 64, "a pair Tuple stays in the 64-byte slab class");

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_tuple_new(int64_t n) {
  const size_t cap = n > 0 ? static_cast<size_t>(n) : 0;
  auto& rt = culebra::current_runtime();  // once for both, as object_new does
  auto* arr = ::new (_slab(rt).alloc(_jit_tuple_bytes(cap))) JitArray();
  arr->refcount = 1;
  arr->size = 0;
  arr->capacity = cap;
  arr->items = reinterpret_cast<JitValue*>(arr + 1);
  _gc_heap(rt).adopt(arr, sizeof(JitArray), GC_TAG_TUPLE);
  return arr;
}

// Frees an Array or a Tuple (`tag`, the one it was registered under) whose
// elements are already released (or swept), together with where they lived.
inline void _jit_array_free(JitArray* a, int8_t tag) {
  if (tag == GC_TAG_TUPLE) {
    assert(a->items == reinterpret_cast<JitValue*>(a + 1) &&
           "a Tuple is made by culebra_runtime_tuple_new");
    _slab().free(a, _jit_tuple_bytes(a->capacity));
    return;
  }
  delete[] a->items;
  delete a;
}

// Forward declared for the helpers below; defined after _jit_array_adopt_items.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_push(JitArray* arr,
                                                             int8_t tag,
                                                             int64_t data);

// Out of line: the one caller's hot path keeps a compare and a call.
[[noreturn, gnu::noinline, gnu::cold]] inline void _jit_tuple_overfilled() {
  std::fprintf(stderr,
               "culebra: internal error: a Tuple got more elements than it was "
               "built with\n");
  std::abort();
}

// Build-time element append, absorbing the value's +1: the only way a Tuple
// is filled. It never grows, its elements being part of its block, so a push
// past the count it was built with stops the program in every build; the
// compare is the one array_push makes before it grows.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_tuple_push(JitArray* arr,
                                                             int8_t tag,
                                                             int64_t data) {
  if (arr->size >= arr->capacity) _jit_tuple_overfilled();
  arr->items[arr->size].tag = tag;
  arr->items[arr->size].data = data;
  arr->size++;
}

// Set runtime: insertion-ordered with O(1) membership.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_set_new() {
  auto* s = new JitSet();
  s->refcount = 1;
  s->index = new JitSetIndex();
  _gc_register(s, GC_TAG_SET);
  return s;
}

// Add `k` to `set` unless already present; whether it was added. The +1 is
// consumed on every exit: absorbed on insert, released on a duplicate and
// on a user `eq`'s throw.
inline bool _jit_set_insert(JitSet* set, const JitHashedKey& k) {
  JitUnwindRelease g{k.value()};
  if (!set->index->try_put(k).second) {
    _culebra_value_release_impl(k.value().tag, k.value().data);
    return false;
  }
  set->members.push_back(k);
  return true;
}

// The same for a value not yet hashed: the unhashable throw consumes it too.
inline bool _jit_set_add(JitSet* set, JitValue v) {
  JitOwnedVal g(v);
  auto k = JitHashedKey::of(v);
  g.consume();
  return _jit_set_insert(set, k);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_add(JitSet* set,
                                                          int8_t tag,
                                                          int64_t data) {
  _jit_set_add(set, {tag, data});
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_set_contains(
    JitSet* set, int8_t tag, int64_t data, int64_t line, int64_t col) {
  return _jit_at_pos(line, col, [&] {
    JitValue v{tag, data};
    return set->index->contains(JitHashedKey::of(v));
  });
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_set_size(JitSet* set) {
  return static_cast<int64_t>(set->members.size());
}

// Returns a fresh +1 Set whose members are the union / intersection /
// (a - b) of `a` and `b`. Each member is retained once into the result.
// Common tail for set_union/intersect/diff: take +1 ownership of `k`
// into `out` if not already present. Source members are unique within
// their own set, so the dedup check is only meaningful for `union`.
inline void _set_take(JitSet* out, const JitHashedKey& k) {
  if (!out->index->try_put(k).second) return;
  culebra_runtime_value_retain(k.value().tag, k.value().data);
  out->members.push_back(k);
}

// A fresh result Set with room for `n` members, so filling it does not
// rehash the index or regrow the vector on the way.
inline JitSet* _set_new_reserved(size_t n) {
  auto* out = culebra_runtime_set_new();
  out->index->reserve(n);
  out->members.reserve(n);
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_set_union(JitSet* a,
                                                               JitSet* b) {
  auto* out = _set_new_reserved(
      std::max(a->members.size(), b->members.size()));
  _set_walk(a, [&](const JitHashedKey& k) { _set_take(out, k); });
  _set_walk(b, [&](const JitHashedKey& k) { _set_take(out, k); });
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_set_intersect(JitSet* a,
                                                                   JitSet* b) {
  auto* out = culebra_runtime_set_new();
  _set_walk(a, [&](const JitHashedKey& k) {
    if (b->index->contains(k)) _set_take(out, k);
  });
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_set_diff(JitSet* a,
                                                              JitSet* b) {
  auto* out = _set_new_reserved(a->members.size());
  _set_walk(a, [&](const JitHashedKey& k) {
    if (!b->index->contains(k)) _set_take(out, k);
  });
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_set_sym_diff(JitSet* a,
                                                                  JitSet* b) {
  auto* out = _set_new_reserved(
      std::max(a->members.size(), b->members.size()));
  _set_walk(a, [&](const JitHashedKey& k) {
    if (!b->index->contains(k)) _set_take(out, k);
  });
  _set_walk(b, [&](const JitHashedKey& k) {
    if (!a->index->contains(k)) _set_take(out, k);
  });
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_set_subset(JitSet* a,
                                                               JitSet* b) {
  return _set_all(a, [&](const JitHashedKey& k) { return b->index->contains(k); });
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_set_superset(JitSet* a,
                                                                 JitSet* b) {
  return _set_all(b, [&](const JitHashedKey& k) { return a->index->contains(k); });
}

// Mutating add: returns 1 on insert, 0 if already present.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_set_add_method(
    JitSet* set, int8_t tag, int64_t data, int64_t line, int64_t col) {
  return _jit_at_pos(line, col, [&] { return _jit_set_add(set, {tag, data}); });
}

// Mutating remove: returns 1 if removed, 0 if absent.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_set_remove(
    JitSet* set, int8_t tag, int64_t data, int64_t line, int64_t col) {
  // The member the index stored, so the members vector below is searched by
  // that value, running no user `eq`.
  auto stored = _jit_at_pos(line, col, [&]() -> std::optional<JitValue> {
    auto* m = set->index->find(JitHashedKey::of({tag, data}));
    if (!m) return std::nullopt;
    JitValue v = m->value();
    set->index->erase(m);
    return v;
  });
  if (!stored) return 0;
  // Find and erase from the members vector (O(n) — same as the interp's
  // OrderedSymbolMap erase pattern).
  for (size_t i = 0; i < set->members.size(); i++) {
    JitValue m = set->members[i].value();
    if (m.tag == stored->tag && m.data == stored->data) {
      set->members.erase(set->members.begin() + static_cast<ptrdiff_t>(i));
      _culebra_value_release_impl(m.tag, m.data);
      return 1;
    }
  }
  return 0;  // unreachable if index and members stayed in sync
}

// Materialize a Set as a fresh Array, retaining each element.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_set_to_array(
    JitSet* set) {
  auto* arr = culebra_runtime_array_new();
  for (auto& m : set->members) {
    culebra_runtime_value_retain(m.value().tag, m.value().data);
    culebra_runtime_array_push(arr, m.value().tag, m.value().data);
  }
  return arr;
}

// Materialize a Tuple (or copy an Array) as a fresh Array, retaining each
// element.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_tuple_to_array(
    JitArray* tup) {
  auto* arr = culebra_runtime_array_new_reserved(static_cast<int64_t>(tup->size));
  for (size_t i = 0; i < tup->size; i++) {
    auto& e = tup->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    culebra_runtime_array_push(arr, e.tag, e.data);
  }
  return arr;
}

// A fresh Tuple of `src->items[s..e)` (an Array's or a Tuple's), each
// retained.
inline JitArray* _jit_tuple_copy(JitArray* src, size_t s, size_t e) {
  auto* tup = culebra_runtime_tuple_new(static_cast<int64_t>(e - s));
  for (size_t i = s; i < e; i++) {
    auto& v = src->items[i];
    culebra_runtime_value_retain(v.tag, v.data);
    culebra_runtime_tuple_push(tup, v.tag, v.data);
  }
  return tup;
}

// `a.to_tuple()`: the Array's elements, in order, as a Tuple — what makes a
// run of values whose count is known only at run time a key, since a Tuple
// hashes and compares by its elements as a literal one does.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_to_tuple(
    JitArray* arr) {
  return _jit_tuple_copy(arr, 0, arr->size);
}

// The same, moving the elements out of `arr` and consuming its one reference.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_into_tuple(
    JitArray* arr) {
  auto* tup = culebra_runtime_tuple_new(static_cast<int64_t>(arr->size));
  for (size_t i = 0; i < arr->size; i++)
    culebra_runtime_tuple_push(tup, arr->items[i].tag, arr->items[i].data);
  arr->size = 0;
  culebra_runtime_value_release(TAG_ARRAY, reinterpret_cast<int64_t>(arr));
  return tup;
}

// Tuple element search (linear). Returns 1 if `v` is present, 0 otherwise.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_tuple_contains(
    JitArray* tup, int8_t tag, int64_t data) {
  for (size_t i = 0; i < tup->size; i++) {
    if (_culebra_value_equal(tup->items[i].tag, tup->items[i].data,
                              tag, data)) return 1;
  }
  return 0;
}

}  // extern "C"

// Forward declaration for runtime helpers that need refcount logic
inline void _culebra_value_release_impl(int8_t tag, int64_t data);

// Move `arr`'s elements into `items`, a block of `cap` slots, and own it.
inline void _jit_array_adopt_items(JitArray* arr, JitValue* items, size_t cap) {
  assert(!(_gc_heap().header(arr) &&
           _gc_heap().header(arr)->type_tag == GC_TAG_TUPLE) &&
         "a Tuple is filled by tuple_push and never grows");
  if (arr->items) {
    std::memcpy(items, arr->items, arr->size * sizeof(JitValue));
    delete[] arr->items;
  }
  arr->items = items;
  arr->capacity = cap;
}

extern "C" {

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_push(JitArray* arr,
                                                             int8_t tag,
                                                             int64_t data) {
  if (arr->size >= arr->capacity) {
    size_t new_cap = arr->capacity * 2;
    if (new_cap < 8) new_cap = 8;
    _jit_array_adopt_items(arr, new JitValue[new_cap], new_cap);
  }
  // Array absorbs ownership of the pushed value (+1).
  arr->items[arr->size].tag = tag;
  arr->items[arr->size].data = data;
  arr->size++;
}

// _culebra_structure_equal's half for the entries under non-String keys: the
// same keys, and equal values. `a` is walked by its key order, read afresh at
// every step, since looking a key up in `b` can ask its
// `eq` and comparing two values can ask theirs, and either may change both
// objects. Each step holds what it compares, so neither an `eq` nor the
// collection it lets run frees it. The entries met are counted against `a`'s
// own: a key whose hash changed while stored can leave an order entry that
// finds none.
inline bool _culebra_any_key_values_equal(JitObject* a, JitObject* b) {
  size_t na = a->non_string_props ? a->non_string_props->size() : 0;
  size_t nb = b->non_string_props ? b->non_string_props->size() : 0;
  if (na != nb) return false;
  if (na == 0) return true;
  size_t met = 0;
  for (size_t i = 0; a->key_order && i < a->key_order->size(); i++) {
    JitHashedKey k = (*a->key_order)[i];
    if (k.value().tag == TAG_STRING) continue;
    auto* entry = _jit_sidecar_own(a, k);
    if (!entry) continue;
    met++;
    auto held = JitOwnedVal::from_borrowed(k.value());
    auto x = JitOwnedVal::from_borrowed(entry->value);
    auto* found = _jit_sidecar_at(b, k);
    if (!found) return false;
    auto y = JitOwnedVal::from_borrowed(found->second.value);
    if (!_culebra_value_equal(x.borrow().tag, x.borrow().data, y.borrow().tag,
                              y.borrow().data))
      return false;
  }
  return a->non_string_props && met == a->non_string_props->size();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_resize(
    JitArray* arr, int64_t count, int8_t def_tag, int64_t def_data,
    int64_t line, int64_t col) {
  // A negative count would wrap through the size_t casts below into an
  // endless fill loop (the interp guards the same way).
  if (count < 0) {
    throw culebra::CulebraError("ValueError", "array size must not be negative",
                                line, col);
  }
  // Grown in one step, so a count no machine holds is refused rather than
  // doubled toward.
  const auto want = static_cast<size_t>(count);
  if (want > arr->capacity)
    _jit_array_adopt_items(
        arr, _jit_alloc_items(want, "array size", line, col), want);
  // The default is BORROWED: every filled slot aliases it (interp shares the
  // same object too) and must own its own ref — array free releases each
  // slot, so an unretained alias over-releases (SIGSEGV with a heap default).
  while (arr->size < static_cast<size_t>(count)) {
    culebra_runtime_value_retain(def_tag, def_data);
    culebra_runtime_array_push(arr, def_tag, def_data);
  }
  while (static_cast<size_t>(count) < arr->size) {
    arr->size--;
    _culebra_value_release_impl(arr->items[arr->size].tag,
                                arr->items[arr->size].data);
  }
}

// Negative `idx` counts from the end, like `a[i]`. Returns false (leaving
// `idx` unnormalized) when out of range, shared by array_get's throw,
// array_get_default's fallback and array_set's throw: a store reaches the
// element the same index reads.
inline bool _culebra_normalize_array_index(JitArray* arr, int64_t& idx) {
  if (idx < 0) idx = static_cast<int64_t>(arr->size) + idx;
  return idx >= 0 && static_cast<size_t>(idx) < arr->size;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_get(JitArray* arr,
                                                            int64_t idx,
                                                            int8_t* out_tag,
                                                            int64_t* out_data,
                                                            int64_t line,
                                                            int64_t col) {
  if (!_culebra_normalize_array_index(arr, idx)) {
    throw culebra::CulebraError("IndexError", "index out of range", line, col);
  }
  *out_tag = arr->items[idx].tag;
  *out_data = arr->items[idx].data;
}

// a.get(i, fallback): read-only. Returns the element at `i` (negative
// counts from the end, like `a[i]`) retained +1, or `fallback` if out of
// range. Never throws. Consumes the fallback's +1 — mirroring
// Object.get_default's ownership contract.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_get_default(
    JitArray* arr, int64_t idx, int8_t ft, int64_t fd) {
  if (!_culebra_normalize_array_index(arr, idx)) {
    return JitValue{ft, fd};  // transfer the fallback's +1 to the caller
  }
  auto picked = arr->items[idx];
  culebra_runtime_value_retain(picked.tag, picked.data);
  _culebra_value_release_impl(ft, fd);  // fallback unused
  return picked;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_set(JitArray* arr,
                                                            int64_t idx,
                                                            int8_t tag,
                                                            int64_t data,
                                                            int64_t line,
                                                            int64_t col) {
  if (!_culebra_normalize_array_index(arr, idx)) {
    throw culebra::CulebraError("IndexError", "index out of range", line, col);
  }
  _jit_replace_value(arr->items[idx], tag, data);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_array_size(JitArray* arr) {
  return static_cast<int64_t>(arr->size);
}

// Forward decl (defined later alongside the refcount runtime).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_value_retain(int8_t tag,
                                                               int64_t data);

// Create a new array by copying [start, start+len) from src. Each copied
// element is retained (new array holds another reference).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_slice(
    JitArray* src, int64_t start, int64_t len) {
  auto* r = culebra_runtime_array_new();
  for (int64_t i = 0; i < len; i++) {
    auto& e = src->items[start + i];
    culebra_runtime_value_retain(e.tag, e.data);
    culebra_runtime_array_push(r, e.tag, e.data);
  }
  return r;
}

// `a + b`: a fresh +1 Array holding another reference to every element of
// both sides. Shallow, like slice — the operands stay untouched (the IR's
// Owned handles release them).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_concat(
    JitArray* a, JitArray* b) {
  auto* r = culebra_runtime_array_new_reserved(
      static_cast<int64_t>(a->size + b->size));
  for (auto* src : {a, b}) {
    for (size_t i = 0; i < src->size; i++) {
      auto& e = src->items[i];
      culebra_runtime_value_retain(e.tag, e.data);
      culebra_runtime_array_push(r, e.tag, e.data);
    }
  }
  return r;
}

// `a.insert(i, x)` — the array absorbs the +1 on `x`, so an out-of-range `i`
// must release it (the guard) rather than strand it.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_insert(
    JitArray* arr, int64_t idx, int8_t tag, int64_t data, int64_t line,
    int64_t col) {
  JitUnwindRelease g{JitValue{tag, data}};
  size_t at = culebra::resolve_position_index(idx, arr->size,
                                              /*allow_end=*/true, line, col);
  culebra_runtime_array_push(arr, tag, data);  // grow, then shift into place
  for (size_t i = arr->size - 1; i > at; i--) arr->items[i] = arr->items[i - 1];
  arr->items[at] = JitValue{tag, data};
}

// `a.remove_at(i)` — the removed element's +1 moves to the caller, like pop.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_remove_at(
    JitArray* arr, int64_t idx, int8_t* out_tag, int64_t* out_data,
    int64_t line, int64_t col) {
  size_t at = culebra::resolve_position_index(idx, arr->size,
                                              /*allow_end=*/false, line, col);
  *out_tag = arr->items[at].tag;
  *out_data = arr->items[at].data;
  for (size_t i = at + 1; i < arr->size; i++) arr->items[i - 1] = arr->items[i];
  arr->size--;
}

// One slice bound: an open end reads as `open`, a Long as itself. A range
// may carry Float endpoints, but an index is an integer.
inline int64_t _slice_bound(const JitValue& v, int64_t open, int64_t line,
                            int64_t col) {
  if (v.tag == TAG_NIL) return open;
  if (v.tag != TAG_LONG) {
    culebra::throw_type_mismatch("Long", _culebra_tag_name(v.tag), line, col);
  }
  return v.data;
}

// Slice `tag:data` by the range value `range_data` (a `{class:"Range",
// start, end, inclusive}` JitObject; an open start/end is stored Nil).
// Bounds are normalized by the shared _slice_bounds (so JIT/AOT stay
// symmetric with the interpreter): negative indices resolve from the end,
// an open start is 0 and an open end the length, `..=` includes the end,
// then both clamp to [0,len] with start>end yielding empty. Array/Tuple ->
// shallow JitArray copy (tag preserved); String/StringView -> byte-unit
// view into the same leak-bounded bytes. Other tags raise a TypeError.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_slice(
    int8_t tag, int64_t data, int64_t range_data,
    int8_t* out_tag, int64_t* out_data, int64_t line, int64_t col) {
  auto* ro = reinterpret_cast<JitObject*>(range_data);
  auto sv = _jit_slot_or_nil(ro, "start");
  auto ev = _jit_slot_or_nil(ro, "end");
  auto iv = _jit_slot_or_nil(ro, "inclusive");
  bool open_end = ev.tag == TAG_NIL;
  bool inclusive = !open_end && iv.tag == TAG_BOOL && iv.data != 0;
  if (tag == TAG_ARRAY || tag == TAG_TUPLE) {
    auto* src = reinterpret_cast<JitArray*>(data);
    int64_t lo = _slice_bound(sv, 0, line, col);
    int64_t hi = _slice_bound(ev, static_cast<int64_t>(src->size), line, col);
    auto [s, e] = culebra::_slice_bounds(lo, hi, inclusive, src->size);
    JitArray* r;
    if (tag == TAG_TUPLE) {
      r = _jit_tuple_copy(src, s, e);
    } else {
      r = culebra_runtime_array_slice(src, static_cast<int64_t>(s),
                                      static_cast<int64_t>(e - s));
    }
    *out_tag = tag;
    *out_data = reinterpret_cast<int64_t>(r);
    return;
  }
  if (tag == TAG_STRING || tag == TAG_STRINGVIEW) {
    auto view = _culebra_str_view(tag, data);
    int64_t lo = _slice_bound(sv, 0, line, col);
    int64_t hi = _slice_bound(ev, static_cast<int64_t>(view.size()), line, col);
    auto [s, e] = culebra::_slice_bounds(lo, hi, inclusive, view.size());
    auto* v = _culebra_heap_view(view.data() + s, e - s,
                                 _view_owner_base(tag, data));
    *out_tag = TAG_STRINGVIEW;
    *out_data = reinterpret_cast<int64_t>(v);
    return;
  }
  // Non-sliceable receiver: match the interpreter's eval_slice, which falls
  // through to `to_array()` and reports `expected Array, got <type>`.
  culebra::throw_type_mismatch("Array", _culebra_tag_name(tag), line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_set_or_push(
    JitArray* arr, int64_t idx, int8_t tag, int64_t data) {
  if (static_cast<size_t>(idx) < arr->size) {
    _jit_replace_value(arr->items[idx], tag, data);
  } else {
    culebra_runtime_array_push(arr, tag, data);
  }
}

// --- Tensor runtime ---

// args layout: [optional "f32" string, shape varargs OR single
// Array of Long]. Mirrors the interpreter's parse_tensor_dtype_prefix
// + parse_tensor_shape pair.
inline std::pair<culebra::Dtype, culebra::TensorShape>
_culebra_parse_tensor_ctor_args(const JitValue* args, int64_t n, int64_t line,
                                int64_t col) {
  culebra::Dtype dt = culebra::Dtype::F32;
  int64_t off = 0;
  if (n > 0 && (args[0].tag == TAG_STRING || args[0].tag == TAG_STRINGVIEW)) {
    auto d = culebra::parse_dtype(_culebra_str_view(args[0].tag, args[0].data));
    if (!d)
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("unknown dtype '{}'",
                          _culebra_str_view(args[0].tag, args[0].data)),
          line, col);
    dt = *d;
    off = 1;
  }
  std::vector<int64_t> dims;
  auto push_long = [&](const JitValue& v) {
    if (v.tag != TAG_LONG)
      culebra::throw_type_mismatch("Long", _culebra_tag_name(v.tag), line, col);
    dims.push_back(v.data);
  };
  if (n - off == 1 && args[off].tag == TAG_ARRAY) {
    auto* a = reinterpret_cast<JitArray*>(args[off].data);
    for (size_t i = 0; i < a->size; i++) push_long(a->items[i]);
  } else {
    for (int64_t i = off; i < n; i++) push_long(args[i]);
  }
  return {dt, culebra::TensorShape(std::move(dims))};
}


inline JitTensor* _culebra_jit_tensor_register(culebra::TensorPtr impl) {
  auto* t = new JitTensor{1, std::move(impl)};
  _gc_register(t, GC_TAG_TENSOR);
  return t;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_zeros(
    const JitValue* args, int64_t n, int64_t line, int64_t col) {
  auto [dt, shape] = _culebra_parse_tensor_ctor_args(args, n, line, col);
  return _culebra_jit_tensor_register(culebra::tensor_zeros(std::move(shape), dt));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_ones(
    const JitValue* args, int64_t n, int64_t line, int64_t col) {
  auto [dt, shape] = _culebra_parse_tensor_ctor_args(args, n, line, col);
  return _culebra_jit_tensor_register(culebra::tensor_ones(std::move(shape), dt));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_randn(
    const JitValue* args, int64_t n, int64_t line, int64_t col) {
  auto [dt, shape] = _culebra_parse_tensor_ctor_args(args, n, line, col);
  return _culebra_jit_tensor_register(culebra::tensor_randn(std::move(shape), dt));
}

// Tensor.from(arr): walk a 1D or 2D nested JitArray. M1 only F32; an
// optional dtype tag arrives in M2.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_from(
    JitArray* a, int64_t line, int64_t col) {
  auto expected = [&](const char* what, int8_t tag) {
    culebra::throw_type_mismatch(what, _culebra_tag_name(tag), line, col);
  };
  auto coerce = [&](const JitValue& v) {
    return _culebra_coerce_num(v.tag, v.data, line, col);
  };
  using culebra::TensorImpl;
  using culebra::TensorShape;
  using culebra::Dtype;
  if (a->size == 0) {
    return _culebra_jit_tensor_register(
        std::make_shared<TensorImpl>(TensorShape({0}), Dtype::F32));
  }
  if (a->items[0].tag == TAG_LONG || a->items[0].tag == TAG_FLOAT) {
    auto impl = std::make_shared<TensorImpl>(
        TensorShape({static_cast<int64_t>(a->size)}), Dtype::F32);
    auto* p = impl->data_as<float>();
    for (size_t i = 0; i < a->size; i++) {
      p[i] = static_cast<float>(coerce(a->items[i]));
    }
    return _culebra_jit_tensor_register(std::move(impl));
  }
  if (a->items[0].tag != TAG_ARRAY)
    expected("Long, Float, or Array", a->items[0].tag);
  auto* row0 = reinterpret_cast<JitArray*>(a->items[0].data);
  size_t cols = row0->size;
  size_t rows = a->size;
  auto impl = std::make_shared<TensorImpl>(
      TensorShape({static_cast<int64_t>(rows), static_cast<int64_t>(cols)}),
      Dtype::F32);
  auto* p = impl->data_as<float>();
  for (size_t i = 0; i < rows; i++) {
    if (a->items[i].tag != TAG_ARRAY) expected("Array", a->items[i].tag);
    auto* row = reinterpret_cast<JitArray*>(a->items[i].data);
    if (row->size != cols)
      throw culebra::CulebraError(
          "TypeError", "Tensor.from: the rows must be of one length", line,
          col);
    for (size_t j = 0; j < cols; j++) {
      p[i * cols + j] = static_cast<float>(coerce(row->items[j]));
    }
  }
  return _culebra_jit_tensor_register(std::move(impl));
}

// Tensor.concat([a, b, ...], axis) — stacks tensors along `axis` (default 0).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_concat(
    JitArray* a, int64_t axis, int64_t line, int64_t col) {
  std::vector<culebra::TensorPtr> parts;
  parts.reserve(a->size);
  for (size_t i = 0; i < a->size; i++) {
    if (a->items[i].tag != TAG_TENSOR)
      culebra::throw_type_mismatch(
          "Tensor", _culebra_tag_name(a->items[i].tag), line, col);
    parts.push_back(reinterpret_cast<JitTensor*>(a->items[i].data)->impl);
  }
  return _culebra_jit_tensor_register(
      culebra::tensor_concat(std::move(parts), axis));
}

// .shape() — returns a fresh JitArray of Long.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_tensor_shape(
    JitTensor* t) {
  auto* a = culebra_runtime_array_new();
  for (auto d : t->impl->shape.dims) {
    culebra_runtime_array_push(a, TAG_LONG, d);
  }
  return a;
}

// Build a lazy elementwise binop. At least one operand must be
// TAG_TENSOR; scalars (Long/Float) are lifted to a rank-0 Tensor with
// the other side's dtype, then broadcast handles the rest.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_binop(
    int8_t lt, int64_t ld, int8_t rt_, int64_t rd, int64_t op_id) {
  culebra::Dtype dt =
      reinterpret_cast<JitTensor*>(lt == TAG_TENSOR ? ld : rd)->impl->dtype;
  auto lift = [&](int8_t tag, int64_t data) -> culebra::TensorPtr {
    if (tag == TAG_TENSOR) return reinterpret_cast<JitTensor*>(data)->impl;
    return culebra::tensor_scalar(_culebra_coerce_num(tag, data), dt);
  };
  return _culebra_jit_tensor_register(culebra::tensor_binop(
      static_cast<culebra::Op>(op_id), lift(lt, ld), lift(rt_, rd)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_tensor_eval_one(
    JitTensor* t) {
  culebra::tensor_eval_node(*t->impl);
}

// Tensor.adam_step(p, m, v, g, ...) — one parameter's whole optimizer update,
// written through p, m and v. See culebra::tensor_adam_step for the rules.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_tensor_adam_step(
    JitTensor* p, JitTensor* m, JitTensor* v, JitTensor* g, double lr,
    double beta1, double beta2, double eps, int64_t step) {
  culebra::tensor_adam_step(*p->impl, m->impl, v->impl, g->impl, lr, beta1,
                            beta2, eps, step);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_transpose(
    JitTensor* t) {
  return _culebra_jit_tensor_register(culebra::tensor_transpose(t->impl));
}

// General axis reorder: one `axes` Array (arbitrary length, unlike unfold/
// pad/fold's fixed-3 params) — the same variable-length unpacking reshape's
// own `dims` Array already does below.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_permute(
    JitTensor* t, JitArray* axes) {
  std::vector<int64_t> ax;
  ax.reserve(axes->size);
  for (size_t i = 0; i < axes->size; i++) {
    if (axes->items[i].tag != TAG_LONG) {
      culebra::throw_type_mismatch("Long",
                                   _culebra_tag_name(axes->items[i].tag));
    }
    ax.push_back(axes->items[i].data);
  }
  return _culebra_jit_tensor_register(
      culebra::tensor_permute(t->impl, std::move(ax)));
}

// Tensor.where(cond, a, b) — elementwise select, broadcasting all three
// operands. `a`/`b` may be scalars (Long/Float), lifted against cond's
// dtype the same way tensor_binop lifts a scalar operand.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_where(
    JitTensor* cond, int8_t at, int64_t ad, int8_t bt, int64_t bd) {
  culebra::Dtype dt = cond->impl->dtype;
  auto lift = [&](int8_t tag, int64_t data) -> culebra::TensorPtr {
    if (tag == TAG_TENSOR) return reinterpret_cast<JitTensor*>(data)->impl;
    return culebra::tensor_scalar(_culebra_coerce_num(tag, data), dt);
  };
  return _culebra_jit_tensor_register(
      culebra::tensor_where(cond->impl, lift(at, ad), lift(bt, bd)));
}

// .clamp(lo, hi) — Clip's forward. lo/hi are plain numbers (Long/Float),
// never Tensors, so a straight coerce rather than tensor_where's lift.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_clamp(
    JitTensor* t, int8_t lot, int64_t lod, int8_t hit, int64_t hid) {
  float lo = static_cast<float>(_culebra_coerce_num(lot, lod));
  float hi = static_cast<float>(_culebra_coerce_num(hit, hid));
  return _culebra_jit_tensor_register(culebra::tensor_clamp(t->impl, lo, hi));
}

// .rope(pos, base) — RoPE's forward. pos is Long-typed at the language
// boundary (BMethSpec), so it arrives as a plain int64_t; base is a plain
// number (Long/Float) like clamp's lo/hi above, so a straight coerce.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_rope(
    JitTensor* t, int64_t pos, int8_t baset, int64_t based) {
  float base = static_cast<float>(_culebra_coerce_num(baset, based));
  return _culebra_jit_tensor_register(
      culebra::tensor_rope(t->impl, pos, base));
}

// .causal_attention(k, v) — the fused forward, scaled by 1/sqrt(D) (D the
// last axis). Any other factor is the caller scaling q: the product is
// bilinear, so that is the same op with fewer parameters.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_causal_attention(
    JitTensor* q, JitTensor* k, JitTensor* v) {
  const auto& dims = q->impl->shape.dims;
  float scale = dims.empty() ? 1.0f
                             : 1.0f / std::sqrt(static_cast<float>(dims.back()));
  return _culebra_jit_tensor_register(
      culebra::tensor_causal_attention(q->impl, k->impl, v->impl, scale));
}

// .layer_norm(gamma, beta) — the fused forward over the last axis. eps stays
// at tensor_layer_norm's 1e-5: BMethSpec's two parameter slots hold gamma and
// beta.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_layer_norm(
    JitTensor* x, JitTensor* gamma, JitTensor* beta) {
  return _culebra_jit_tensor_register(
      culebra::tensor_layer_norm(x->impl, gamma->impl, beta->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_clone(
    JitTensor* t) {
  return _culebra_jit_tensor_register(culebra::tensor_clone(t->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_index_select(
    JitTensor* table, JitTensor* indices) {
  return _culebra_jit_tensor_register(
      culebra::tensor_index_select(table->impl, indices->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor*
culebra_runtime_tensor_softmax_cross_entropy(JitTensor* logits,
                                             JitTensor* targets) {
  return _culebra_jit_tensor_register(
      culebra::tensor_softmax_cross_entropy(logits->impl, targets->impl));
}

// Tensor.index_add(indices, values, target_shape) — target_shape is a plain
// Array of Long, the same variable-length-dims convention reshape's own
// `dims` Array set.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_index_add(
    JitTensor* indices, JitTensor* values, JitArray* target_shape) {
  std::vector<int64_t> dims;
  dims.reserve(target_shape->size);
  for (size_t i = 0; i < target_shape->size; i++) {
    if (target_shape->items[i].tag != TAG_LONG) {
      culebra::throw_type_mismatch("Long",
                                   _culebra_tag_name(target_shape->items[i].tag));
    }
    dims.push_back(target_shape->items[i].data);
  }
  return _culebra_jit_tensor_register(culebra::tensor_index_add(
      indices->impl, values->impl, culebra::TensorShape(std::move(dims))));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_scatter_to_axis(
    JitTensor* indices, JitTensor* values, int64_t size) {
  return _culebra_jit_tensor_register(
      culebra::tensor_scatter_to_axis(indices->impl, values->impl, size));
}

// --- Autograd. Methods that conceptually return the receiver (mark /
// backward / clear) mutate the shared TensorImpl and hand back a fresh
// +1 JitTensor over the *same* impl, so refcounting stays uniform with
// every other tensor runtime entry (no aliasing of the receiver). ---
// `requires_grad` / `backward` / `zero_grad` are chainable: each returns the
// receiver, not a second handle onto the same impl. Handing back a fresh
// wrapper would break identity (`w == w.requires_grad()` is true to the
// interpreter), so mint a ref on the receiver instead.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_requires_grad(
    JitTensor* t) {
  culebra::tensor_requires_grad(t->impl);
  t->refcount++;
  return t;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_grad(
    JitTensor* t) {
  return _culebra_jit_tensor_register(culebra::tensor_grad(t->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_backward(
    JitTensor* t) {
  culebra::tensor_backward(t->impl);
  t->refcount++;
  return t;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_zero_grad(
    JitTensor* t) {
  culebra::tensor_zero_grad(t->impl);
  t->refcount++;
  return t;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_detach(
    JitTensor* t) {
  return _culebra_jit_tensor_register(culebra::tensor_detach(t->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_slice(
    JitTensor* t, int64_t start, int64_t end) {
  return _culebra_jit_tensor_register(
      culebra::tensor_slice(t->impl, start, end));
}

// Forces eval and returns a Culebra Array. Rank 1 → flat Array of
// Float; rank 2 → Array of Array of Float. Higher ranks are not
// supported in Phase 1.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_tensor_to_array(
    JitTensor* t) {
  culebra::tensor_eval_node(*t->impl);
  const auto& impl = *t->impl;
  auto read_at = [&](int64_t flat_idx) -> int64_t {
    double v = static_cast<double>(impl.data_as<float>()[flat_idx]);
    return _culebra_double_to_bits(v);
  };
  const auto& dims = impl.shape.dims;
  if (dims.size() == 1) {
    auto* out = culebra_runtime_array_new();
    for (int64_t i = 0; i < dims[0]; i++) {
      culebra_runtime_array_push(out, TAG_FLOAT,
                                  read_at(i * impl.strides()[0]));
    }
    return out;
  }
  if (dims.size() == 2) {
    auto* out = culebra_runtime_array_new();
    for (int64_t i = 0; i < dims[0]; i++) {
      auto* row = culebra_runtime_array_new();
      for (int64_t j = 0; j < dims[1]; j++) {
        culebra_runtime_array_push(
            row, TAG_FLOAT,
            read_at(i * impl.strides()[0] + j * impl.strides()[1]));
      }
      culebra_runtime_array_push(out, TAG_ARRAY,
                                  reinterpret_cast<int64_t>(row));
    }
    return out;
  }
  throw culebra::CulebraError("ValueError",
      "Tensor.to_array: rank > 2 not supported.");
}

// Scalar exit point: forces eval and returns the lone element as a
// Float Value. Throws unless the tensor holds exactly one element.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_tensor_item(
    JitTensor* t) {
  culebra::tensor_eval_node(*t->impl);
  const auto& impl = *t->impl;
  if (impl.shape.num_elements() != 1) {
    throw culebra::CulebraError("ValueError",
        "Tensor.item: tensor does not hold exactly one element.");
  }
  double v = static_cast<double>(impl.data_as<float>()[0]);
  return {TAG_FLOAT, _culebra_double_to_bits(v)};
}

// Runs `fn` with autograd graph-building suppressed, returning whatever
// fn returns. The RAII guard restores the depth even if fn throws, so a
// propagated CulebraError leaves the no-grad nesting balanced.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_tensor_no_grad(
    JitClosure* fn) {
  culebra::TensorNoGradGuard guard;
  return _culebra_invoke0(fn);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_from_csv(
    const char* path) {
  return _culebra_jit_tensor_register(
      culebra::tensor_from_csv(std::string(path), culebra::Dtype::F32));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_dot(
    JitTensor* a, JitTensor* b) {
  return _culebra_jit_tensor_register(culebra::tensor_dot(a->impl, b->impl));
}

// Unary activations (sigmoid / relu / softmax). op_id selects which.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_unary(
    JitTensor* a, int64_t op_id) {
  return _culebra_jit_tensor_register(
      culebra::tensor_unary(static_cast<culebra::Op>(op_id), a->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_linear_sigmoid(
    JitTensor* W, JitTensor* x, JitTensor* b) {
  return _culebra_jit_tensor_register(
      culebra::tensor_linear_sigmoid(W->impl, x->impl, b->impl));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_reduce_axis(
    JitTensor* t, int64_t op_id, int64_t axis, bool keepdims) {
  return _culebra_jit_tensor_register(culebra::tensor_reduce_axis(
      static_cast<culebra::Op>(op_id), t->impl, axis, keepdims));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_tensor_reduce_all(
    JitTensor* t, int64_t op_id) {
  using culebra::Op;
  double v = 0.0;
  switch (static_cast<Op>(op_id)) {
    case Op::Sum:  v = culebra::tensor_reduce_all<Op::Sum>(t->impl); break;
    case Op::Mean: v = culebra::tensor_reduce_all<Op::Mean>(t->impl); break;
    case Op::Max:  v = culebra::tensor_reduce_all<Op::Max>(t->impl); break;
    default: throw std::runtime_error("tensor: invalid reduce op_id");
  }
  return {TAG_FLOAT, _culebra_double_to_bits(v)};
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_reshape(
    JitTensor* t, JitArray* dims) {
  std::vector<int64_t> new_dims;
  new_dims.reserve(dims->size);
  for (size_t i = 0; i < dims->size; i++) {
    if (dims->items[i].tag != TAG_LONG) {
      culebra::throw_type_mismatch("Long",
                                   _culebra_tag_name(dims->items[i].tag));
    }
    new_dims.push_back(dims->items[i].data);
  }
  return _culebra_jit_tensor_register(culebra::tensor_reshape(
      t->impl, culebra::TensorShape(std::move(new_dims))));
}

// unfold/pad/fold each take exactly 3 ints — one `params` Array rather than
// 3 positional args, since BMeth's own arg-passing caps at 2 (see vm.h's
// BMethSpec/bmeth_apply); reshape's own variable-length dims Array set the
// precedent for routing more-than-2-args through one Array param. Shared
// validation (each of the three had this same check, differing only in the
// error message) — `msg` keeps every call site's own wording.
inline void _culebra_unpack_3_longs(JitArray* params, const char* msg,
                                    int64_t* out) {
  if (params->size != 3 || params->items[0].tag != TAG_LONG ||
      params->items[1].tag != TAG_LONG || params->items[2].tag != TAG_LONG) {
    throw culebra::CulebraError("ValueError", msg);
  }
  out[0] = params->items[0].data;
  out[1] = params->items[1].data;
  out[2] = params->items[2].data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_unfold(
    JitTensor* t, JitArray* params) {
  int64_t p[3];
  _culebra_unpack_3_longs(
      params, "Tensor.unfold: expected [axis, win, step] (3 Longs).", p);
  return _culebra_jit_tensor_register(
      culebra::tensor_unfold(t->impl, p[0], p[1], p[2]));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_pad(
    JitTensor* t, JitArray* params) {
  int64_t p[3];
  _culebra_unpack_3_longs(
      params, "Tensor.pad: expected [axis, before, after] (3 Longs).", p);
  return _culebra_jit_tensor_register(
      culebra::tensor_pad(t->impl, p[0], p[1], p[2]));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_fold(
    JitTensor* t, JitArray* params) {
  int64_t p[3];
  _culebra_unpack_3_longs(
      params, "Tensor.fold: expected [axis, orig_size, step] (3 Longs).", p);
  return _culebra_jit_tensor_register(
      culebra::tensor_fold(t->impl, p[0], p[1], p[2]));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitTensor* culebra_runtime_tensor_narrow(
    JitTensor* t, JitArray* params) {
  int64_t p[3];
  _culebra_unpack_3_longs(
      params, "Tensor.narrow: expected [axis, start, end] (3 Longs).", p);
  return _culebra_jit_tensor_register(
      culebra::tensor_narrow(t->impl, p[0], p[1], p[2]));
}


// --- Object runtime ---

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_object_new() {
  // The slab and the collector's registry are both substates of the current
  // Runtime: resolve it once for the two, not once apiece.
  auto& rt = culebra::current_runtime();
  auto* o = new (_slab(rt)) JitObject();
  o->refcount = 1;
  _gc_heap(rt).adopt(o, sizeof(JitObject), GC_TAG_OBJECT);
  return o;
}

// A fresh view of the kind `flag` names, its markers still to come. The one
// place a view flag is set, so no view grows on a plain Object's tree.
inline JitObject* _jit_view_new(bool JitObject::* flag) {
  auto* view = culebra_runtime_object_new();
  view->*flag = true;
  view->shape = culebra::shape_registry().view_root();
  return view;
}

// One meta per (variant, enum), the twin of a class's. It carries the two
// names, and every variant instance reaches them through `proto` — the same
// route a class instance reaches its own name by. Returns +1; every caller
// hands that reference straight to the value that will own it (the singleton
// for a nullary variant, the constructor closure's capture otherwise), so
// the meta is reachable from an ordinary root and the cycle collector can
// account for it. A side table would not be: it is invisible to the
// trial-deletion pass, which then condemns the meta out from under live
// instances.
// What makes an Object a meta at all, a variant's or a class's: the flag and
// the names its instances read. Interned, not borrowed: a meta outlives the
// chunk or module global a declaration's name points into (a REPL session
// frees chunks while instances built from them are still bound). A class's
// meta goes on to _jit_seal_class_meta. `enum_name` is empty but a variant's.
inline void _jit_name_class_meta(JitObject* meta, std::string_view name,
                                 std::string_view enum_name) {
  meta->is_class_meta = true;
  meta->specials = new JitSpecialTable();
  meta->specials->name = _intern_str(name);
  if (!enum_name.empty()) meta->specials->enum_name = _intern_str(enum_name);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_make_variant_meta(const char* variant_name,
                                  const char* enum_name) {
  auto* meta = culebra_runtime_object_new();
  _jit_name_class_meta(meta, variant_name,
                       enum_name ? std::string_view(enum_name)
                                 : std::string_view{});
  return meta;
}

// A table of the metas the runtime's own values share, per Runtime, and
// pinned: a table is a root the cycle collector cannot see, and the
// trial-deletion pass would otherwise find a meta's count fully explained by
// the values pointing at it and condemn it out from under them.
extern "C++" {  // a template cannot have C linkage; we sit in extern "C"
template <class Key>
struct _JitPinnedMetas {
  std::map<Key, JitObject*> tbl;
  ~_JitPinnedMetas() {
    for (auto& [_, meta] : tbl) {
      _gc_heap().unpin(meta);
      _culebra_value_release_impl(TAG_OBJECT,
                                  reinterpret_cast<int64_t>(meta));
    }
  }
};

// The meta under `key` in the Runtime's table at `slot`: `make()` builds it
// (+1, which the table keeps) the first time it is asked for, and it is
// pinned from then on. Borrowed.
template <class Key, class Make>
inline JitObject* _jit_pinned_meta(culebra::RuntimeSlot slot, const Key& key,
                                   Make&& make) {
  auto& t = culebra::runtime_substate<_JitPinnedMetas<Key>>(slot);
  auto it = t.tbl.find(key);
  if (it == t.tbl.end()) {
    // A method closure is unrooted until it is slotted into the meta.
    culebra::gc::Heap::CollectPause pause(_gc_heap());
    auto* meta = make();
    _gc_heap().pin(meta);
    it = t.tbl.emplace(key, meta).first;
  }
  return it->second;
}
}  // extern "C++"

// The shared meta a value the runtime builds itself carries: the Range `a..b`
// makes, the ChannelResult / WsResult variants `try_recv` and `try_receive`
// return, and a generator's iterator (rt/gen.inc.h). None has a declaration
// to own a meta, and minting one per value cost ~20% of `try_recv` (488 ->
// 389 ns/op measured at -O1), so they come from a table instead.
// `enum_name` is null for a plain class.
// Both names must already be interned — the table keys on the pointers.
// `fill`, when the values have methods, binds them on the meta the first
// time it is asked for. Returns +1 (transferable, like make_variant_meta).
inline JitObject* _jit_native_meta(const char* name, const char* enum_name,
                                   void (*fill)(JitObject*) = nullptr) {
  auto* meta = _jit_pinned_meta(
      culebra::kSlotJitNativeMetas, std::make_pair(name, enum_name), [&] {
        auto* m = culebra_runtime_make_variant_meta(name, enum_name);
        if (fill) fill(m);
        return m;
      });
  meta->refcount++;
  return meta;
}

// The meta every `desc(x)` shares; see JitSpecialTable::order_reversed.
inline JitObject* _jit_desc_meta() {
  static const char* const kName = _intern_str("Desc");
  return _jit_native_meta(kName, nullptr, [](JitObject* meta) {
    meta->specials->order_reversed = true;
  });
}

// The one meta every Range value shares, flagged as the Range's
// (_jit_is_range_shaped, rt_string.inc.h, beside its interned name).
inline void _jit_range_fill(JitObject* meta);  // rt/iter.inc.h
inline JitObject* _jit_range_meta() {
  return _jit_native_meta(_jit_range_name(), nullptr, [](JitObject* meta) {
    meta->specials->is_range = true;
    _jit_range_fill(meta);
  });
}

// The per-callsite Shape cache every static-key-list construction site
// shares (ObjectNewShaped's own runtime half below, and
// culebra_runtime_materialize_value in rt_fixed.inc.h): `*shape_cache` starts
// null and is resolved on the callsite's first execution, then reused
// forever — the Shape a given (static) key list resolves to never changes,
// so a race refills it with the identical canonical pointer on every path
// (`transition_add` interning is what makes concurrent resolution
// idempotent); the word is atomic, and acquire because the reader goes on
// to read the Shape another thread may have made. A Shape* is a per-process
// pointer, so this laziness is load-bearing for AOT: the value baked at
// `culebra build` time would be garbage in the binary's own run.
inline culebra::Shape* _jit_resolve_cached_shape(void** shape_cache,
                                                 const char* const* keys,
                                                 int64_t n_keys) {
  std::atomic_ref<void*> cache(*shape_cache);
  auto* shape = static_cast<culebra::Shape*>(
      cache.load(std::memory_order_acquire));
  if (!shape) {
    shape = culebra::shape_registry().root();
    for (int64_t i = 0; i < n_keys; i++)
      shape = culebra::shape_registry().transition_add(shape, keys[i]);
    cache.store(shape, std::memory_order_release);
  }
  return shape;
}

// Object::ObjectNewShaped's runtime half: build the object with its final
// Shape and (nil, immutable) slots already in place, instead of transitioning
// through one Shape per key as the ObjectSet run that follows would
// otherwise do (see Chunk::ObjectShapeSpec).
//
// Each slot starts `mut=false` — irrelevant, since ObjectSet's is_init=true
// overwrite (the only way a shaped slot's value ever changes before the
// literal finishes) always replaces it with the property's real mut flag
// before anything reads it. `mut_count` is left at 0 rather than bumped once
// per key: it exists purely for object_iter's fail-fast on structural
// mutation DURING an active iteration, which is impossible before this
// object is even returned, so its starting value carries no meaning (see
// JitObject::mut_count).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_object_new_shaped(
    void** shape_cache, const char* const* keys, int64_t n_keys) {
  auto* shape = _jit_resolve_cached_shape(shape_cache, keys, n_keys);
  // One Runtime lookup for the slab and the collector's registry, as
  // culebra_runtime_object_new does: every object literal runs this.
  auto& rt = culebra::current_runtime();
  auto* o = new (_slab(rt)) JitObject();
  o->refcount = 1;
  o->shape = shape;
  o->slots.assign(shape->names.size(),
                  JitObjectEntry{JitValue{TAG_NIL, 0}, /*mut=*/false});
  _gc_heap(rt).adopt(o, sizeof(JitObject), GC_TAG_OBJECT);
  return o;
}

// Shallow-copy a class instance / object: a fresh object with the same shape,
// its own copy of the data slots (each field ref retained), and the shared
// per-class meta (`proto`, method table — not refcounted per instance). Scalars
// are copied independently; referenced heap values are aliased. This is the
// clone the effects runtime forks a suspended continuation from (`__eff_copy`),
// kept native so no method names its own class — a self-referential method
// would form a def_env cycle only the tracing backstop could reclaim.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_eff_copy(
    JitObject* src) {
  auto* o = new JitObject();
  o->refcount = 1;
  o->link_class(src->proto(), src->built_by());  // the shared meta, its class
  o->shape = src->shape;   // interned, immortal
  o->slots = src->slots;   // per-field value copy
  if (src->is_dict) {
    // A dictionary's names live on the object, not in the shape, so the
    // copy needs its own index. (`shape` above is the shared sentinel,
    // which carries no names at all.) A String key is traced rather than
    // counted, so the order record copies flat and both objects hold the
    // name Strings the copy's index views.
    o->key_order = new std::vector<JitHashedKey>(*src->key_order);
    o->become_dict();
  }
  for (auto& e : o->slots) {
    culebra_runtime_value_retain(e.value.tag, e.value.data);
  }
  o->is_class = src->is_class;
  if (auto* meta = src->class_meta_of()) {  // a class object: its +1 on the meta
    o->instance_meta = meta;
    meta->refcount++;
  }
  _gc_register(o, GC_TAG_OBJECT);
  return o;
}

// --- Effects abort signal (spike) ---
// An aborting handler clause (one that never resumes) unwinds from the
// perform point back to its `handle` as a distinct C++ type. User try/catch
// must not observe it: compiled catches classify the in-flight exception via
// the pending carrier and rethrow anything unrecognised, so scope cleanups
// and defers still run on the way out while the signal keeps unwinding.
// The carried value is +1; the catcher takes ownership.
struct CulebraEffAbort {
  JitValue val;
};

// In-flight abort payloads, kept as GC roots for their entire unwind. A user
// throw's value lives in the Runtime's thrown carrier and is enumerated as a
// root (see _jit_gc_enumerate_roots); an abort's value lives ONLY inside the
// in-flight CulebraEffAbort C++ exception object, which sits off the scanned
// machine stack. A collect during the unwind (every allocation under
// GC_STRESS) would then find no root for it and sweep a traced-only payload
// (a String) or an unmarked container out from under the handle driver that is
// about to consume it — a rooting gap the conservative stack scan only masks
// by luck (it crashes on x86-64 Linux, survives on AArch64 macOS). Rooting the
// value here closes it. A stack, not a scalar: _guard_stack catches an abort,
// runs the abandoned frames' finalizers, then re-aborts, so a payload can be
// live while the next is pushed. Pushed in eff_abort, popped in eff_catch_abort
// — the single consumer that stops an abort (cleanup/user-catch landingpads
// only rethrow it, never consume) — so the two stay 1:1.
// A Runtime substate rather than a thread_local, as _jit_str_visiting
// (string.inc.h) is.
inline std::vector<JitValue>& _eff_abort_inflight() {
  return culebra::runtime_substate<std::vector<JitValue>>(
      culebra::kSlotEffAbortInflight);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_eff_abort(int8_t tag,
                                                                 int64_t data) {
  culebra_runtime_value_retain(tag, data);
  _eff_abort_inflight().push_back(JitValue{tag, data});
  throw CulebraEffAbort{JitValue{tag, data}};
}

// Run `fn`, catching only the abort signal. Returns a fresh [aborted, value]
// pair; the value slot takes over the +1 (from the invoke result or the
// signal). Any other exception keeps unwinding untouched.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_eff_catch_abort(
    JitClosure* fn) {
  int64_t aborted = 0;
  JitValue v;
  bool from_abort = false;
  try {
    v = _culebra_invoke0(fn);
  } catch (const CulebraEffAbort& a) {
    aborted = 1;
    v = a.val;
    from_abort = true;  // payload still on _eff_abort_inflight — keep it rooted
  }
  auto* pair = culebra_runtime_array_new();
  culebra_runtime_array_push(pair, TAG_BOOL, aborted);
  culebra_runtime_array_push(pair, v.tag, v.data);
  // Pop only now: array_new/array_push may collect, and until the payload is
  // stored in `pair` (itself stack-rooted here) the inflight entry is its sole
  // root. LIFO with eff_abort's push; this frame caught the abort it pops.
  if (from_abort) _eff_abort_inflight().pop_back();
  return pair;
}

// Build an Array from args[start..n) for binding to `__ARGS__`. Caller
// transferred +1 ownership of each arg via the stack-allocated slab;
// Array takes over (object_set-style: no extra retain, slot owns +1).
// Returns a fresh JitArray with refcount 1.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_args_slice_to_array(
    const JitValue* args, int64_t start, int64_t n) {
  auto* a = culebra_runtime_array_new();
  for (int64_t i = start; i < n; i++) {
    culebra_runtime_array_push(a, args[i].tag, args[i].data);
  }
  return a;
}

// When the function body never references `__ARGS__`, the prologue
// skips building the overflow Array — but the caller still transferred
// +1 retains on every overflow arg via the slab, so those refs must
// be released to balance the call. Cheap loop, called only when
// `n_args > declaredArity`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_release_overflow_args(
    const JitValue* args, int64_t start, int64_t n) {
  for (int64_t i = start; i < n; i++) {
    _culebra_value_release_impl(args[i].tag, args[i].data);
  }
}

// Validate the well-known-property contract (see shared.h) for a
// freshly-bound JIT value: a Function under one of the names must take no
// arguments. Anything else is data that happens to use the name — never a
// protocol member (_protocol_member) — so it binds like any property. No-op
// for ordinary names. The arg's +1 is released before throwing — callers
// pass ownership and expect either store-into-slot or release. The name is
// measured only for a Function.
inline void _culebra_check_well_known_prop(JitKeyName key, int8_t tag,
                                           int64_t data) {
  if (tag != GC_TAG_FUNC) return;
  const std::string_view name = key.view();
  if (!culebra::is_well_known_prop(name)) return;
  auto* cls = reinterpret_cast<JitClosure*>(data);
  if (cls && cls->arity == 0) return;
  _culebra_value_release_impl(tag, data);
  culebra::throw_well_known_prop_contract_error(name);
}

// Overwrite an existing String-keyed object slot last-wins. Shared by the
// three set paths (plain / IC fast / IC slow). is_init (object-literal
// construction) bypasses the immutable gate and replaces the slot's mut
// flag, like the interp's `initialize`; otherwise an immutable slot raises
// ImmutableError. Caller owns the +1 on (tag, data); it's consumed here.
// check_wk runs the well-known contract check between the immutable gate
// and the store — the interp's `assign` order (ImmutableError wins, and a
// failed check leaves the old value in place). The IC paths pass false:
// codegen routes well-known literal names around the IC entirely.
inline void _jit_overwrite_slot(JitObjectEntry& entry, JitKeyName key,
                                int8_t tag, int64_t data, bool mut,
                                bool is_init, int64_t line, int64_t col,
                                bool check_wk = false) {
  if (!is_init && !entry.mut) {
    _culebra_value_release_impl(tag, data);
    throw culebra::CulebraError(
        "ImmutableError", culebra::immutable_property_message(key.view()),
        line, col);
  }
  if (check_wk) _culebra_check_well_known_prop(key, tag, data);
  if (is_init) entry.mut = mut;
  _jit_replace_value(entry.value, tag, data);
}

// A `@value` instance is frozen once its constructor returns: the fields it
// has are the fields it will ever have. Raised from every branch that would
// mint a new own slot — the plain set, both write-IC paths, and the
// non-String sidecar — so the closed field set holds however the write is
// spelled. `key` is none for a non-String key, which is an entry rather than
// a property.
// What a refused write calls a closed object.
inline const char* _jit_closed_noun(const JitObject* obj) {
  if (obj->is_module) return "a module";
  if (_jit_meta_enum_name(const_cast<JitObject*>(obj)))
    return culebra::kEnumVariantNoun.data();
  return _jit_is_desc(TAG_OBJECT, reinterpret_cast<int64_t>(obj))
             ? "a desc value"
             : "a @value instance";
}

[[noreturn]] inline void _jit_throw_value_add(
    const JitObject* obj, std::optional<JitKeyName> key, int64_t line,
    int64_t col) {
  throw culebra::CulebraError(
      "ImmutableError",
      key ? culebra::closed_add_property_message(key->view(),
                                                 _jit_closed_noun(obj))
          : culebra::format("cannot add an entry to {}",
                            _jit_closed_noun(obj)),
      line, col);
}

// Whether this append is one the closed field set refuses. `is_init` is the
// compiler's own declared-field store — the way the declared fields get onto
// a `@value` instance in the first place, and a spelling no user write has
// (`self.x = v` and `self[k] = v` both arrive with it false). So the bit can
// be set from the allocation on, and every other route to a new property is
// refused however it is spelled.
inline bool _jit_value_add_refused(const JitObject* obj, bool is_init) {
  return obj->frozen ||
         ((obj->fields_closed || obj->module_loading) && !is_init);
}

inline bool _jit_is_getter(const JitValue& v) {
  return v.tag == TAG_FUNC &&
         (reinterpret_cast<JitClosure*>(v.data)->flags & JIT_CLOSURE_GETTER);
}

// Whether `key` names a getter of `obj`'s class. A property of that name would
// hide the getter from every later read.
inline bool _jit_names_getter(JitObject* obj, JitKeyName key) {
  auto* specials = _jit_meta_specials(obj);
  if (!specials || !(specials->getter_initials & key.initial_bit()))
    return false;
  auto* meta = obj->proto();
  auto idx = meta->find_slot(key);
  return idx != static_cast<size_t>(-1) &&
         _jit_is_getter(meta->slots[idx].value);
}

[[noreturn]] inline void _jit_throw_getter_write(JitObject* obj, JitKeyName key,
                                                 int64_t line, int64_t col) {
  throw culebra::CulebraError(
      "ImmutableError",
      culebra::getter_write_message(key.view(), _jit_derived_class_tag(obj)),
      line, col);
}

// Refuses a property `obj` may not gain: one its class has a getter of, and
// any, when its fields are closed. The releasing form, for the append branches
// that own the caller's +1 on the value — the same contract the
// immutable-slot throw beside them keeps.
inline void _jit_reject_value_add(JitObject* obj, JitKeyName key,
                                  int8_t tag, int64_t data, int64_t line,
                                  int64_t col, bool is_init) {
  if (_jit_names_getter(obj, key)) [[unlikely]] {
    _culebra_value_release_impl(tag, data);
    _jit_throw_getter_write(obj, key, line, col);
  }
  if (_jit_value_add_refused(obj, is_init)) {
    _culebra_value_release_impl(tag, data);
    _jit_throw_value_add(obj, key, line, col);
  }
}

// Raise the well-known contract error at declaration execution time.
// Emitted by the compiler for a class member or a trait default that breaks
// the contract (a parameter, or an overload set's dispatcher), after a
// SetOpPos at the member's name.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_wk_contract_error(
    const char* name) {
  culebra::throw_well_known_prop_contract_error(name);
}

// Class-namespace fill (`new`, statics, static fields, markers): a plain
// immutable append mirroring the interp's `properties->emplace`. No
// well-known contract and no owned/drop registration — statics are a
// namespace, not part of the instance drop/iterator protocol.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_object_bind_static(
    JitObject* obj, const char* key, int8_t tag, int64_t data) {
  obj->set_or_append(JitKeyName::source(key), JitValue{tag, data},
                     /*mut=*/false);
}

// A declared field's type is a contract the Shape carries: a write that does
// not satisfy it is a TypeError, in the same words `let x: Float = 3` gives.
// One check here covers every String-keyed write (codegen, dynamic subscript
// keys through object_set_any, native builders), which is what lets a read of
// a slot whose declared type is known trust the tag without asking.
inline culebra::FieldType _jit_field_type_of_tag(int8_t tag) {
  switch (tag) {
    case TAG_FLOAT: return culebra::FieldType::Float;
    case TAG_LONG: return culebra::FieldType::Long;
    case TAG_BOOL: return culebra::FieldType::Bool;
    default: break;
  }
  return culebra::FieldType::Any;
}

// Whether a value may be stored in a slot declared `t`, as far as that can be
// told without parsing an annotation or asking a trait: a scalar by its tag,
// and a Named slot (`annotation`) by nil — such a field's zero, so its `Car`
// reads as `Car?` — or by what the annotation settles itself
// (_culebra_annotation_takes). Never throws; false only means "not settled
// here".
inline bool _jit_value_surely_fits_field(
    int8_t tag, int64_t data, culebra::FieldType t,
    const culebra::TypeAnnotation* annotation) {
  switch (t) {
    case culebra::FieldType::Float: return tag == TAG_FLOAT;
    case culebra::FieldType::Long: return tag == TAG_LONG;
    case culebra::FieldType::Bool: return tag == TAG_BOOL;
    case culebra::FieldType::Named:
      return tag == TAG_NIL || _culebra_annotation_takes(*annotation, tag, data);
    case culebra::FieldType::Any:
    case culebra::FieldType::Count: break;
  }
  return true;
}

// The whole answer: a Named slot not settled above takes the parameter's rule.
inline bool _jit_value_fits_field(int8_t tag, int64_t data,
                                  culebra::FieldType t,
                                  const culebra::TypeAnnotation* annotation) {
  if (_jit_value_surely_fits_field(tag, data, t, annotation)) return true;
  return t == culebra::FieldType::Named && !annotation->exact &&
         _culebra_value_matches_type(tag, data, annotation->text);
}

// The one wording, so the write check and the read's reject cannot drift
// apart — `tests/test_typed_fields.cul` pins the sentence.
[[noreturn]] inline void _jit_throw_field_type(
    JitKeyName key, culebra::FieldType t,
    const culebra::TypeAnnotation* annotation, int64_t line, int64_t col) {
  throw culebra::CulebraError(
      "TypeError",
      culebra::format("field '{}' expects {}", key.view(),
                      t == culebra::FieldType::Named
                          ? std::string_view(annotation->text)
                          : std::string_view(culebra::field_type_name(t))),
      line, col);
}

// A write's check against the slot's declared type: a refused value is
// released (the write owned it) and reported in the one wording.
inline void _jit_check_field_write(JitKeyName key, culebra::FieldType t,
                                   const culebra::TypeAnnotation* annotation,
                                   int8_t tag, int64_t data, int64_t line,
                                   int64_t col) {
  if (_jit_value_fits_field(tag, data, t, annotation)) return;
  _culebra_value_release_impl(tag, data);
  _jit_throw_field_type(key, t, annotation, line, col);
}

// The same for a write to `shape`'s existing slot `idx`, reading the slot's
// annotation only when it has one.
inline void _jit_check_slot_write(JitKeyName key,
                                  const culebra::Shape* shape,
                                  size_t idx, int8_t tag, int64_t data,
                                  int64_t line, int64_t col) {
  auto t = shape->type_at(idx);
  if (t == culebra::FieldType::Any) return;
  _jit_check_field_write(key, t,
                         t == culebra::FieldType::Named
                             ? shape->annotations[idx]
                             : nullptr,
                         tag, data, line, col);
}

// A JitHandle keeps its state in C++, so it has no field to set or remove.
[[noreturn]] inline void _jit_handle_refuse_field(JitObject* obj,
                                                  const char* verb,
                                                  int64_t line, int64_t col) {
  throw culebra::CulebraError(
      "TypeError", obj->handle->what() + " has no fields to " + verb, line,
      col);
}
// The same for a write; consumes the value.
[[noreturn]] inline void _jit_handle_reject_write(JitObject* obj, int8_t tag,
                                                  int64_t data, int64_t line,
                                                  int64_t col) {
  _culebra_value_release_impl(tag, data);
  _jit_handle_refuse_field(obj, "set", line, col);
}

struct JitBufView;
inline JitBufView* _jit_record_view(const JitObject* o);
inline void _jit_packed_view_set(JitBufView& view, std::string_view key,
                                 int8_t tag, int64_t data, int64_t line,
                                 int64_t col);

// The write with the field's declared type in hand (`annotation`, interned,
// when it is Named). Only a class's own declaration has one, and it reaches
// here from C++ (object_fields_init); culebra_runtime_object_set below is the
// ABI codegen names, and its parameter list must stay as codegen declares it.
// `kFromData` is _jit_object_set_keyed's, a template argument so a named
// write carries no branch for it.
extern "C++" {  // a template cannot have C linkage; we sit in extern "C"
template <bool kFromData = false>
inline void _jit_object_set_declared(
    JitObject* obj, JitKeyName key, bool mut, int8_t tag, int64_t data,
    int64_t line, int64_t col, bool is_init, culebra::FieldType declared,
    const culebra::TypeAnnotation* annotation = nullptr) {
  if (auto* rec = _jit_record_view(obj))
    return _jit_packed_view_set(*rec, key, tag, data, line, col);
  if (obj->has_handle) _jit_handle_reject_write(obj, tag, data, line, col);
  // Shared.new views are immutable (handle construction writes its own
  // slots directly, not through here).
  if (obj->is_shared_val) {
    _culebra_value_release_impl(tag, data);
    throw culebra::CulebraError("ImmutableError",
                                "Shared values are immutable", line, col);
  }
  // Runtime chokepoint for the well-known contract (see shared.h): every
  // String-keyed bind lands here — codegen literal names, dynamic subscript
  // keys via object_set_any, and native builders (JSON.parse etc.) — so the
  // check can't be bypassed the way a codegen-only check could.
  auto idx = obj->find_slot(key);
  if (idx == static_cast<size_t>(-1)) {
    _jit_reject_value_add(obj, key, tag, data, line, col, is_init);
    _culebra_check_well_known_prop(key, tag, data);
    _jit_check_field_write(key, declared, annotation, tag, data, line, col);
    if constexpr (kFromData)
      obj->append_keyed(key, JitValue{tag, data}, mut);
    else
      obj->append_slot(key, JitValue{tag, data}, mut, declared, annotation);
  } else {
    if (obj->shape)
      _jit_check_slot_write(key, obj->shape, idx, tag, data, line, col);
    obj->assert_slots_writable();
    _jit_overwrite_slot(obj->slots[idx], key, tag, data, mut, is_init, line,
                        col, /*check_wk=*/true);
  }
  if (key.view() == culebra::kDropHook) _jit_owned_bind_drop(obj);
}
}  // extern "C++"

// A read that trusted a declared type found something else: the receiver
// passed a class-typed check by wearing the class's name, but its property
// never went through the write check that makes the declaration good (a
// literal `{class: 'C', x: 'no'}` is the whole shape of it). Reported where
// the read is, in the write check's words. Both lanes compare the tag
// themselves and call this only on the arm that fails, so it never returns.
[[noreturn]] CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_field_type_reject(int8_t want_tag, const char* key,
                                  int64_t line, int64_t col) {
  _jit_throw_field_type(JitKeyName::source(key),
                        _jit_field_type_of_tag(want_tag), nullptr, line,
                        col);
}

// A store by a name a program spelled, every byte of it. C++ comes here; the
// C ABI below is codegen's.
inline void _jit_object_set_named(JitObject* obj, JitKeyName key, bool mut,
                                  int8_t tag, int64_t data, int64_t line,
                                  int64_t col, bool is_init = false) {
  _jit_object_set_declared(obj, key, mut, tag, data, line, col, is_init,
                           culebra::FieldType::Any);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_object_set(
    JitObject* obj, const char* key, bool mut, int8_t tag, int64_t data,
    int64_t line, int64_t col, bool is_init = false) {
  _jit_object_set_named(obj, JitKeyName::source(key), mut, tag, data, line,
                        col, is_init);
}

// object_set for a name the program computed rather than spelled: a
// subscript's key, a spread's, one a builder read from data (JSON.parse, a
// request's query). The Shape it takes is budgeted (JitObject::append_keyed).
inline void _jit_object_set_keyed(JitObject* obj, JitKeyName key, bool mut,
                                  int8_t tag, int64_t data, int64_t line,
                                  int64_t col, bool is_init = false) {
  _jit_object_set_declared</*kFromData=*/true>(
      obj, key, mut, tag, data, line, col, is_init, culebra::FieldType::Any);
}

// --- @packable SharedBuffer: handle objects + raw bytes <-> JitValue -----
// A SharedBuffer is a handle (JitSharedBuf, below) holding its bytes, and so
// is a view of them (JitBufView). These helpers are called from the object
// get/set/index runtime helpers below.
inline bool _jit_is_shared_buffer(JitObject* obj) {
  return obj->is_shared_buffer;
}

// A SharedBuffer's C++ half (a handle, see JitHandle): a ref on its bytes from
// when it is made until drop() or the Object's death lets it go. Every view of
// it reads the bytes through this, so a dropped buffer's views read as dropped
// too. What the bytes hold, its class and that class's layout, it keeps for
// good: a view finds its fields there, and a dropped one still says what it
// was.
struct JitSharedBuf final : JitHandle {
  culebra::SharedBufferRef core;  // null once dropped
  const int64_t count;
  const culebra::PackableLayout layout;
  const std::string class_name;
  explicit JitSharedBuf(culebra::SharedBufferRef c)
      : JitHandle(Kind::SharedBuffer),
        core(std::move(c)),
        count(core ? static_cast<int64_t>(core->count) : 0),
        layout(core ? core->layout : culebra::PackableLayout{}),
        class_name(core ? core->class_name : std::string{}) {}
  std::string show() const override {
    return culebra::format("[{}SharedBuffer of {}]", core ? "" : "dropped ",
                           count);
  }
  bool same(const JitHandle& other) const override {
    auto* o = other.kind == kind ? static_cast<const JitSharedBuf*>(&other)
                                 : nullptr;
    return o && core && o->core == core;
  }
};
inline JitSharedBuf* _jit_shared_buf(JitObject* buf) {
  return static_cast<JitSharedBuf*>(buf->handle);  // is_shared_buffer
}
// The SharedBuffer `v` is, or null.
inline JitObject* _jit_as_shared_buffer(JitValue v) {
  auto* o = v.tag == TAG_OBJECT ? reinterpret_cast<JitObject*>(v.data) : nullptr;
  return o && o->is_shared_buffer ? o : nullptr;
}
// The bytes of `buf`, a SharedBuffer; a dropped one has none.
inline culebra::SharedBufferCore* _jit_buffer_core(JitObject* buf,
                                                   int64_t line = 0,
                                                   int64_t col = 0) {
  auto* core = _jit_shared_buf(buf)->core.get();
  if (!core)
    throw culebra::CulebraError("ValueError", "SharedBuffer has been dropped",
                                line, col);
  return core;
}

// The Object of `handle`, its methods on `meta`. It has no slots of its own:
// what it is lives in the JitHandle, out of reach of anything that reads an
// Object's entries.
inline JitValue _jit_make_handle(JitHandle* handle, JitObject* meta) {
  auto* h = _jit_view_new(&JitObject::has_handle);
  h->handle = handle;
  meta->refcount++;
  h->set_proto(meta);
  return {TAG_OBJECT, reinterpret_cast<int64_t>(h)};
}

// The handle of kind `kind` a method was called on. Its methods are only ever
// reached through one, so anything else is a call no program can spell.
extern "C++" {
template <class H>
inline H* _jit_self_handle(JitValue self, JitHandle::Kind kind,
                           const char* what) {
  auto* h = self.tag == TAG_OBJECT
                ? reinterpret_cast<JitObject*>(self.data)->handle_of()
                : nullptr;
  if (!h || h->kind != kind)
    throw culebra::CulebraError("TypeError", std::string("not a ") + what);
  return static_cast<H*>(h);
}

// The methods one kind of native handle carries (its meta's key). For a
// JitIdHandle it is also the kind and the name it shows as and is refused by:
// a spec is a static object, and its address is the kind, so a handle of
// another spec, or anything that is no handle, is not this one, however its
// fields read.
struct JitIdHandleSpec {
  const char* name;            // "File": shows as [File], refused as "a File"
  void (*fill)(JitObject* meta);  // binds the methods (a `drop` among them)
};

// A native handle whose resource is one id into a registry the stdlib keeps
// (a File's descriptor, a database, a socket...). The id lives here, where no
// program can reach it, rather than in a field it could remove and set again;
// `kept` holds the program values the handle keeps alive (a statement's
// database), each an edge of the Object.
struct JitIdHandle final : JitHandle {
  const JitIdHandleSpec& spec;
  int64_t id;
  std::vector<JitValue> kept;
  JitIdHandle(const JitIdHandleSpec& s, int64_t i)
      : JitHandle(Kind::Id), spec(s), id(i) {}
  std::string show() const override {
    return std::string("[") + spec.name + "]";
  }
  bool same(const JitHandle&) const override { return false; }
  void each_value(Visit visit, void* ctx) override {
    for (auto& v : kept) visit(ctx, v);
  }
};

// The Object of `handle` on `spec`'s meta (built the first time it is asked
// for). One whose meta carries a `__drop__` registers on the owned stack.
inline JitValue _jit_make_spec_handle(JitHandle* handle,
                                      const JitIdHandleSpec& spec) {
  auto* meta = _jit_pinned_meta(culebra::kSlotIdHandleMetas, &spec, [&] {
    auto* m = culebra_runtime_object_new();
    spec.fill(m);
    m->methods_drop = _has_protocol_member(m, culebra::kDropHook);
    return m;
  });
  JitValue v = _jit_make_handle(handle, meta);
  if (meta->methods_drop)
    _jit_owned_bind_drop(reinterpret_cast<JitObject*>(v.data));
  return v;
}
// A new handle of `spec` over `id`, keeping `kept` (each a +1 it takes).
inline JitValue _jit_make_id_handle(const JitIdHandleSpec& spec, int64_t id,
                                    std::vector<JitValue> kept = {}) {
  auto* handle = new JitIdHandle(spec, id);
  handle->kept = std::move(kept);
  return _jit_make_spec_handle(handle, spec);
}

// The id handle `v` is if its spec is one of `specs`, or null: a spec's
// address is what a handle is, whatever fields an Object has.
inline JitIdHandle* _jit_id_handle_in(
    JitValue v, std::initializer_list<const JitIdHandleSpec*> specs) {
  auto* h = v.tag == TAG_OBJECT
                ? reinterpret_cast<JitObject*>(v.data)->handle_of()
                : nullptr;
  if (!h || h->kind != JitHandle::Kind::Id) return nullptr;
  auto* id = static_cast<JitIdHandle*>(h);
  for (auto* spec : specs)
    if (&id->spec == spec) return id;
  return nullptr;
}
// The handle of one of `specs` a method was called on, or one handed in as
// an argument: anything else (no receiver, another kind, an Object that only
// looks like one) is a TypeError naming `name`, not a read of fields it chose.
inline JitIdHandle& _jit_id_handle(
    JitValue v, std::initializer_list<const JitIdHandleSpec*> specs,
    const char* name) {
  if (auto* h = _jit_id_handle_in(v, specs)) return *h;
  throw culebra::CulebraError("TypeError", std::string("not a ") + name);
}
inline JitIdHandle& _jit_id_handle(JitValue v, const JitIdHandleSpec& spec) {
  return _jit_id_handle(v, {&spec}, spec.name);
}
inline int64_t _jit_id_of(JitValue v, const JitIdHandleSpec& spec) {
  return _jit_id_handle(v, spec).id;
}
}  // extern "C++"

// A view of a SharedBuffer's bytes (a handle, see JitHandle): a record
// (`buf[i]`, or a nested @packable field of one), or a FixedArray /
// BoundedArray / BoundedSet / BoundedMap field. It holds the buffer and reads
// the bytes through it, so a dropped buffer's views read as dropped. Where in
// the bytes it reads, and the field that lies there, are fixed when it is
// made; the field is one of the buffer's layout's, which the buffer keeps.
struct JitBufView final : JitHandle {
  enum class Of : uint8_t { Record, Array, Set, Map };
  JitValue buf;       // +1 on the SharedBuffer
  const int64_t off;  // its first byte
  // The field it is, a collection or a nested record; null for `buf[i]`.
  const culebra::PackableField* const field;
  const Of of;
  // A record's layout: its buffer's class's, or a nested record's own.
  const culebra::PackableLayout* const layout;
  // A record's field read is borrowed, as every property read is, but a heap
  // value one mints (a sub-view, an enum variant) is a fresh +1: the view
  // keeps the latest one per field, by the field's offset, and owns it.
  std::vector<std::pair<int64_t, JitValue>> minted;

  JitBufView(JitObject* b, int64_t at,
             const culebra::PackableField* f = nullptr)
      : JitHandle(Kind::BufView),
        buf{TAG_OBJECT, reinterpret_cast<int64_t>(b)},
        off(at),
        field(f),
        of(!f || f->layout.is_struct ? Of::Record
           : f->layout.is_bounded_set ? Of::Set
           : f->layout.is_bounded_map ? Of::Map
                                      : Of::Array),
        layout(!f ? &_jit_shared_buf(b)->layout : f->layout.record.get()) {
    culebra_runtime_value_retain(buf.tag, buf.data);
  }
  JitObject* buffer() const { return reinterpret_cast<JitObject*>(buf.data); }
  // The bytes it reads, or a dropped buffer's ValueError.
  culebra::SharedBufferCore* core(int64_t line = 0, int64_t col = 0) const {
    return _jit_buffer_core(buffer(), line, col);
  }
  uint8_t* bytes(int64_t line = 0, int64_t col = 0) const {
    return core(line, col)->data + off;
  }
  // A collection's layout.
  const culebra::PackableFieldInfo& info() const { return field->layout; }
  // A record's class, and the field type it is ("" for `buf[i]`).
  std::string_view class_name() const {
    return field ? std::string_view(field->layout.elem_type)
                 : std::string_view(_jit_shared_buf(buffer())->class_name);
  }
  std::string_view type() const {
    return field ? std::string_view(field->type) : std::string_view();
  }
  std::string show() const override;  // it reads the view whole, below
  std::string noun() const override {
    switch (of) {
      case Of::Record: return "@packable record view";
      case Of::Array:
        return info().is_fixed_array ? "FixedArray view"
                                     : "BoundedArray view";
      case Of::Set: return "BoundedSet view";
      case Of::Map: return "BoundedMap view";
    }
    return {};
  }
  // Two views are equal when they read the same bytes as the same thing.
  bool same(const JitHandle& other) const override {
    auto* o = other.kind == kind ? static_cast<const JitBufView*>(&other)
                                 : nullptr;
    return o && o->of == of && o->off == off && o->type() == type() &&
           _jit_shared_buf(buffer())->same(*_jit_shared_buf(o->buffer()));
  }
  void each_value(Visit visit, void* ctx) override {
    visit(ctx, buf);
    for (auto& [_, v] : minted) visit(ctx, v);
  }
};
inline JitBufView* _jit_buf_view(const JitObject* o) {
  auto* h = o->handle_of();
  return h && h->kind == JitHandle::Kind::BufView ? static_cast<JitBufView*>(h)
                                                  : nullptr;
}
inline JitBufView* _jit_buf_view_of(const JitObject* o, JitBufView::Of of) {
  auto* v = _jit_buf_view(o);
  return v && v->of == of ? v : nullptr;
}
inline JitBufView* _jit_record_view(const JitObject* o) {
  return _jit_buf_view_of(o, JitBufView::Of::Record);
}
inline JitBufView* _jit_array_view(const JitObject* o) {
  return _jit_buf_view_of(o, JitBufView::Of::Array);
}

// The meta every view of kind `of` (`fixed`: a FixedArray, which has nothing
// to push onto), or (`iter`) every cursor of one, points `proto` at
// (rt_fixed.inc.h, beside the methods). Borrowed.
inline JitObject* _jit_buf_view_meta(JitBufView::Of of, bool fixed,
                                     bool iter = false);
// The Object of `view` (+1).
inline JitValue _jit_make_buf_view(JitBufView* view) {
  return _jit_make_handle(
      view, _jit_buf_view_meta(view->of,
                               view->field && view->info().is_fixed_array));
}

inline bool _jit_is_shared_val(JitObject* obj) { return obj->is_shared_val; }
// Shared.new view readers. The bodies live in conc/sendable.h and are reached
// through these hooks rather than by symbol: the generic get/index paths
// would otherwise name the SharedVal reader, and through it the whole
// SendNode / channel / serialize graph, in every binary — a hello-world AOT
// output carried ~115 KB of it. A view cannot exist before the meta every
// view points at does, and _jit_shared_val_meta installs the table as it
// makes that, so the reader is reachable only from the adapters that create views
// (Shared / Isolate / Parallel / Net) and a program naming none of them
// links none of it (namespace-group dead-stripping, stdlib_rt.h
// ns_groups()). A null table on a shared view is a broken invariant, not a
// missing feature, and is reported as such.
extern "C++" {
namespace culebra {
struct SharedValOps {
  bool (*find)(JitObject*, std::string_view, JitValue*, int64_t, int64_t);
  JitValue (*index)(JitObject*, int8_t, int64_t, int64_t, int64_t);
  JitValue (*plain)(JitObject*, int64_t, int64_t);
  JitObject* (*walk)(JitObject*, int64_t, int64_t);
  bool (*step)(JitObject*, int64_t, JitValue*);
  void (*drop)(JitObject*);
};
inline std::atomic<const SharedValOps*>& _jit_shared_val_ops_hook() {
  static std::atomic<const SharedValOps*> ops{nullptr};
  return ops;
}
inline const SharedValOps& _jit_shared_val_ops(int64_t line = 0,
                                               int64_t col = 0) {
  auto* ops = _jit_shared_val_ops_hook().load(std::memory_order_acquire);
  if (!ops)
    throw CulebraError("InternalError",
                       "Shared value read before any Shared value was created",
                       line, col);
  return *ops;
}
// Whether the tree has an entry under the String key `name`, with its value
// in `*out` (borrowed) when it does. False for a view of anything but an
// Object.
inline bool _jit_shared_val_find(JitObject* view, std::string_view name,
                                 JitValue* out, int64_t line, int64_t col) {
  return _jit_shared_val_ops(line, col).find(view, name, out, line, col);
}
// `view.name`: that entry's value, or nil for a name the tree does not have.
inline JitValue _jit_shared_val_prop(JitObject* view, std::string_view name,
                                     int64_t line, int64_t col) {
  JitValue v{TAG_NIL, 0};
  _jit_shared_val_find(view, name, &v, line, col);
  return v;
}
inline JitValue _jit_shared_val_index(JitObject* view, int8_t key_tag,
                                      int64_t key_data, int64_t line,
                                      int64_t col) {
  return _jit_shared_val_ops(line, col).index(view, key_tag, key_data, line,
                                              col);
}
// The value a view froze, as an ordinary one (+1): what `copy()` hands back.
// It is what anything that reads a view as a whole value reads (showing it,
// spreading it, serializing it): the view's own slots are its bookkeeping.
inline JitValue _jit_shared_val_plain(JitObject* view, int64_t line,
                                      int64_t col) {
  return _jit_shared_val_ops(line, col).plain(view, line, col);
}
// A walk of the view's node: a private view of it (+1) for the walk to read
// through, counted on the hold like any other, so a `view.drop()` part-way
// does not end the walk. ClosedError for a view already dropped.
inline JitObject* _jit_shared_val_walk(JitObject* view, int64_t line,
                                       int64_t col) {
  return _jit_shared_val_ops(line, col).walk(view, line, col);
}
// What position `at` yields to a walk, at +1: an Object's (key, value) pair,
// any other node's element. False past the end.
inline bool _jit_shared_val_step(JitObject* walk, int64_t at, JitValue* out) {
  return _jit_shared_val_ops().step(walk, at, out);
}
// A view's drop: it stops being counted on its hold, once.
inline void _jit_shared_val_drop(JitObject* view) {
  _jit_shared_val_ops().drop(view);
}
}  // namespace culebra
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_build_variant(
    JitObject* meta, const char* variant_name, const char* enum_name,
    int64_t n_args, JitValue* args, int64_t arity, int64_t line,
    int64_t col);  // rt/dispatch.inc.h

// Decode field `f` from a record's raw bytes into a primitive JitValue.
inline JitValue _jit_packable_read_field(const uint8_t* base,
                                         const culebra::PackableField& f) {
  const uint8_t* p = base + f.offset;
  if (f.layout.is_bounded_string) {
    // `[len:i32][byte × N]` -> a String of the first `len` bytes.
    int32_t len; std::memcpy(&len, p, 4);
    const char* s = _culebra_heap_str(std::string_view(
        reinterpret_cast<const char*>(p + f.layout.data_offset),
        static_cast<size_t>(len)));
    return {TAG_STRING, reinterpret_cast<int64_t>(s)};
  }
  if (f.layout.is_bytes) {
    const char* s = _culebra_heap_str(std::string_view(
        reinterpret_cast<const char*>(p), f.layout.capacity));
    return {TAG_STRING, reinterpret_cast<int64_t>(s)};
  }
  if (f.layout.is_optional) {
    if (*p == 0) return {TAG_NIL, 0};
    return _jit_packable_read_field(
        p + f.layout.data_offset,
        culebra::PackableField::scalar(f.layout.elem_type));
  }
  if (f.layout.is_enum) {
    // `[tag:i32][payload]` -> the variant instance: its meta names the
    // variant and its enum, and the positional `_0.._n` fields follow,
    // built by culebra_runtime_build_variant as every variant is.
    const auto& el = *f.layout.tagged_union;
    int32_t tag; std::memcpy(&tag, p, 4);
    if (tag < 0 || tag >= static_cast<int32_t>(el.variants.size()))
      return {TAG_NIL, 0};
    const auto& var = el.variants[tag];
    const uint8_t* payload = p + el.payload_offset;
    // Scalars: nothing to release on a throw. On the stack, as a read of an
    // element is: only a payload wider than the buffer takes the heap.
    const size_t n = var.fields.size();
    JitValue narrow[8];
    std::vector<JitValue> wide(n > std::size(narrow) ? n : 0);
    JitValue* fields = wide.empty() ? narrow : wide.data();
    for (size_t i = 0; i < n; i++)
      fields[i] = _jit_packable_read_field(
          payload + var.fields[i].offset,
          culebra::PackableField::scalar(var.fields[i].type));
    const char* variant = _intern_str(var.name);
    const char* enum_name = _intern_str(f.layout.elem_type);
    const auto arity = static_cast<int64_t>(n);
    return culebra_runtime_build_variant(
        culebra_runtime_make_variant_meta(variant, enum_name),  // transferred
        variant, enum_name, arity, fields, arity, 0, 0);
  }
  if (f.type == "Float32") {
    float v; std::memcpy(&v, p, 4);
    return {TAG_FLOAT, _culebra_double_to_bits(static_cast<double>(v))};
  }
  if (f.type == "Float64" || f.type == "Float") {
    double v; std::memcpy(&v, p, 8);
    return {TAG_FLOAT, _culebra_double_to_bits(v)};
  }
  if (f.type == "Int8")  { int8_t  v; std::memcpy(&v, p, 1); return {TAG_LONG, static_cast<int64_t>(v)}; }
  if (f.type == "Int16") { int16_t v; std::memcpy(&v, p, 2); return {TAG_LONG, static_cast<int64_t>(v)}; }
  if (f.type == "Int32") { int32_t v; std::memcpy(&v, p, 4); return {TAG_LONG, static_cast<int64_t>(v)}; }
  if (f.type == "Int64" || f.type == "Long") {
    int64_t v; std::memcpy(&v, p, 8); return {TAG_LONG, v};
  }
  if (f.type == "Byte") { uint8_t v; std::memcpy(&v, p, 1); return {TAG_LONG, static_cast<int64_t>(v)}; }
  if (f.type == "UInt16") { uint16_t v; std::memcpy(&v, p, 2); return {TAG_LONG, static_cast<int64_t>(v)}; }
  if (f.type == "UInt32") { uint32_t v; std::memcpy(&v, p, 4); return {TAG_LONG, static_cast<int64_t>(v)}; }
  if (f.type == "Bool") { uint8_t v; std::memcpy(&v, p, 1); return {TAG_BOOL, v ? 1 : 0}; }
  return {TAG_NIL, 0};
}

// Encode a primitive JitValue into field `f`'s raw bytes. Numeric coercion
// mirrors the interp (Long<->Float implicit). Pure borrow-and-write: it
// never releases `(tag, data)` — both the storing callers (which consume
// via an owned JitOwnedVal) and the key-encoding callers (BoundedSet/Map probe,
// which must NOT consume) rely on that. Every check comes before the first
// byte is written (an optional's flag goes up after its value is in, and an
// enum's tag and payload are built on a copy of the field), so a value that
// does not fit throws with the field as it was.
inline void _jit_packable_write_field(uint8_t* base,
                                      const culebra::PackableField& f,
                                      int8_t tag, int64_t data) {
  uint8_t* p = base + f.offset;
  if (f.layout.is_bounded_string) {
    if (tag != TAG_STRING && tag != TAG_STRINGVIEW) {
      throw culebra::CulebraError("TypeError", culebra::format(
          "BoundedString field `{}` expects a String, got {}", f.name,
          _culebra_tag_name(tag)));
    }
    auto sv = _culebra_str_view(tag, data);
    if (sv.size() > f.layout.capacity) {
      throw culebra::CulebraError("CapacityError", culebra::format(
          "BoundedString<{}> overflow: `{}` needs {} bytes", f.layout.capacity, f.name,
          sv.size()));
    }
    int32_t len = static_cast<int32_t>(sv.size());
    std::memcpy(p, &len, 4);
    std::memcpy(p + f.layout.data_offset, sv.data(), sv.size());
    return;
  }
  if (f.layout.is_bytes) {
    if (tag != TAG_STRING && tag != TAG_STRINGVIEW) {
      throw culebra::CulebraError("TypeError", culebra::format(
          "Bytes field `{}` expects a String, got {}", f.name,
          _culebra_tag_name(tag)));
    }
    auto sv = _culebra_str_view(tag, data);
    if (sv.size() != f.layout.capacity) {
      throw culebra::CulebraError("ValueError", culebra::format(
          "Bytes<{}> field `{}` expects exactly {} bytes, got {}", f.layout.capacity,
          f.name, f.layout.capacity, sv.size()));
    }
    std::memcpy(p, sv.data(), f.layout.capacity);
    return;
  }
  if (f.layout.is_optional) {
    if (tag == TAG_NIL) { *p = 0; return; }
    _jit_packable_write_field(p + f.layout.data_offset,
                              culebra::PackableField::scalar(f.layout.elem_type),
                              tag, data);
    *p = 1;
    return;
  }
  if (f.layout.is_enum) {
    const auto& el = *f.layout.tagged_union;
    JitObject* obj =
        (tag == TAG_OBJECT) ? reinterpret_cast<JitObject*>(data) : nullptr;
    auto en = obj ? _jit_enum_name(obj) : std::nullopt;
    if (!en || *en != f.layout.elem_type) {
      throw culebra::CulebraError("TypeError", culebra::format(
          "field `{}` expects a `{}` enum value, got {}", f.name, f.layout.elem_type,
          _culebra_tag_name(tag)));
    }
    int idx = el.index_of(_jit_derived_class_tag(obj));
    if (idx < 0) {
      throw culebra::CulebraError("TypeError", culebra::format(
          "field `{}`: unknown variant for enum `{}`", f.name, f.layout.elem_type));
    }
    // The tag and the payload go onto a copy of the field, which goes in whole.
    uint8_t local[64];
    std::vector<uint8_t> heap;
    uint8_t* staged =
        el.size <= sizeof local ? local : (heap.resize(el.size), heap.data());
    std::memcpy(staged, p, el.size);
    int32_t vtag = static_cast<int32_t>(idx);
    std::memcpy(staged, &vtag, 4);
    uint8_t* payload = staged + el.payload_offset;
    const auto& var = el.variants[idx];
    for (size_t fi = 0; fi < var.fields.size(); fi++) {
      size_t fs = obj->find_slot(culebra::positional_field_name(fi));
      JitValue fv = (fs != static_cast<size_t>(-1)) ? obj->slots[fs].value
                                                    : JitValue{TAG_NIL, 0};
      _jit_packable_write_field(payload + var.fields[fi].offset,
                                culebra::PackableField::scalar(var.fields[fi].type),
                                fv.tag, fv.data);
    }
    std::memcpy(p, staged, el.size);
    return;
  }
  auto as_double = [&]() -> double {
    if (tag == TAG_LONG) return static_cast<double>(data);
    if (tag == TAG_FLOAT) return _culebra_float_to_double(data);
    throw culebra::CulebraError("TypeError",
        "expected Long or Float");
  };
  auto as_long = [&]() -> int64_t {
    if (tag == TAG_LONG) return data;
    if (tag == TAG_FLOAT) return culebra::double_to_long(_culebra_float_to_double(data), 0, 0);
    throw culebra::CulebraError("TypeError", "expected Long");
  };
  if (f.type == "Float32") {
    float v = static_cast<float>(culebra::scalar_bytes::round_f32(as_double()));
    std::memcpy(p, &v, 4);
    return;
  }
  if (f.type == "Float64" || f.type == "Float") { double v = as_double(); std::memcpy(p, &v, 8); return; }
  if (f.type == "Int8")  { int8_t  v = static_cast<int8_t>(as_long());  std::memcpy(p, &v, 1); return; }
  if (f.type == "Int16") { int16_t v = static_cast<int16_t>(as_long()); std::memcpy(p, &v, 2); return; }
  if (f.type == "Int32") { int32_t v = static_cast<int32_t>(as_long()); std::memcpy(p, &v, 4); return; }
  if (f.type == "Int64" || f.type == "Long") { int64_t v = as_long(); std::memcpy(p, &v, 8); return; }
  if (f.type == "Byte")  { uint8_t v = static_cast<uint8_t>(as_long()); std::memcpy(p, &v, 1); return; }
  if (f.type == "UInt16") { uint16_t v = static_cast<uint16_t>(as_long()); std::memcpy(p, &v, 2); return; }
  if (f.type == "UInt32") { uint32_t v = static_cast<uint32_t>(as_long()); std::memcpy(p, &v, 4); return; }
  if (f.type == "Bool") {
    bool b;
    if (tag == TAG_BOOL || tag == TAG_LONG) b = (data != 0);
    else if (tag == TAG_FLOAT) b = (_culebra_float_to_double(data) != 0.0);
    else throw culebra::CulebraError("TypeError",
             "expected Bool, Long, or Float");
    uint8_t v = b ? 1 : 0; std::memcpy(p, &v, 1); return;
  }
}

// A view of the field `f`, one of `buf`'s layout's, of the record at `rec` in
// its bytes (+1).
inline JitValue _jit_make_field_view(JitObject* buf, int64_t rec,
                                     const culebra::PackableField& f) {
  return _jit_make_buf_view(
      new JitBufView(buf, rec + static_cast<int64_t>(f.offset), &f));
}

// --- A collection field's bytes ---------------------------------------------
// A FixedArray, BoundedArray, BoundedSet or BoundedMap field (laid out as `l`)
// at `p`: the i32 count in front of all but a FixedArray, then a Set's or a
// Map's state per slot, the elements or keys, and a Map's values.
extern "C++" {
inline bool _jit_is_collection(const culebra::PackableFieldInfo& l) {
  return l.is_fixed_array || l.is_bounded_array || l.is_bounded_set ||
         l.is_bounded_map;
}
inline int64_t _jit_coll_count(const culebra::PackableFieldInfo& l,
                               const uint8_t* p) {
  if (l.is_fixed_array) return static_cast<int64_t>(l.capacity);
  int32_t n;
  std::memcpy(&n, p, 4);
  return n;
}
inline void _jit_coll_set_count(uint8_t* p, int64_t n) {
  int32_t x = static_cast<int32_t>(n);
  std::memcpy(p, &x, 4);
}
inline uint8_t* _jit_coll_states(uint8_t* p) { return p + 4; }
inline bool _jit_coll_full(const uint8_t* p, int64_t i) {
  return p[4 + i] == culebra::kFixedFull;
}
inline uint8_t* _jit_coll_elem(const culebra::PackableFieldInfo& l, uint8_t* p,
                               int64_t i) {
  return p + l.data_offset + i * static_cast<int64_t>(l.elem_size);
}
inline uint8_t* _jit_coll_val(const culebra::PackableFieldInfo& l, uint8_t* p,
                              int64_t i) {
  return p + l.val_offset + i * static_cast<int64_t>(l.val_size);
}
// Element (or key) `i`, and a Map's value `i`.
inline JitValue _jit_coll_read(const culebra::PackableFieldInfo& l,
                               const uint8_t* p, int64_t i) {
  return _jit_packable_read_field(_jit_coll_elem(l, const_cast<uint8_t*>(p), i),
                                  culebra::PackableField::scalar(l.elem_type));
}
inline JitValue _jit_coll_read_val(const culebra::PackableFieldInfo& l,
                                   const uint8_t* p, int64_t i) {
  return _jit_packable_read_field(_jit_coll_val(l, const_cast<uint8_t*>(p), i),
                                  culebra::PackableField::scalar(l.val_type));
}
}  // extern "C++"

// The value a record's read of the field at `field_off` last minted, or null.
inline JitValue* _jit_record_view_minted(JitBufView& view, int64_t field_off) {
  for (auto& [off, v] : view.minted)
    if (off == field_off) return &v;
  return nullptr;
}
// Hand `minted` (+1) to the view, replacing what that field last minted, and
// return it borrowed.
inline JitValue _jit_record_view_keep(JitBufView& view, int64_t field_off,
                                      JitValue minted) {
  if (auto* held = _jit_record_view_minted(view, field_off)) {
    _culebra_value_release_impl(held->tag, held->data);
    *held = minted;
    return minted;
  }
  view.minted.emplace_back(field_off, minted);
  return minted;
}

// A record's field `key`, or an AttributeError naming its class.
inline const culebra::PackableField& _jit_record_field(const JitBufView& view,
                                                       std::string_view key,
                                                       int64_t line,
                                                       int64_t col) {
  if (const auto* f = view.layout->find(key)) return *f;
  throw culebra::CulebraError(
      "AttributeError",
      culebra::format("@packable {} has no field `{}`", view.class_name(), key),
      line, col);
}

inline JitValue _jit_packed_view_get(JitBufView& view, std::string_view key,
                                     int64_t line = 0, int64_t col = 0) {
  auto* core = view.core(line, col);
  const auto& f = _jit_record_field(view, key, line, col);
  auto field_off = static_cast<int64_t>(f.offset);
  // A sub-view reads the bytes live, so the one a field first minted serves
  // every later read.
  if (_jit_is_collection(f.layout) || f.layout.is_struct) {
    if (auto* held = _jit_record_view_minted(view, field_off)) return *held;
    return _jit_record_view_keep(
        view, field_off, _jit_make_field_view(view.buffer(), view.off, f));
  }
  // An enum variant is a snapshot of the bytes, so each read mints one; the
  // view keeps the latest, which a reader that kept it still has its own
  // reference to.
  JitValue v = _jit_packable_read_field(core->data + view.off, f);
  if (v.tag == TAG_OBJECT) return _jit_record_view_keep(view, field_off, v);
  return v;
}

inline void _jit_packed_view_set(JitBufView& view, std::string_view key,
                                 int8_t tag, int64_t data, int64_t line,
                                 int64_t col) {
  // A store consumes exactly one ref of the assigned value, on every exit
  // path (validation throw, struct memcpy, or the terminal field write).
  JitOwnedVal _consume{tag, data};
  auto* core = view.core(line, col);
  const auto& f = _jit_record_field(view, key, line, col);
  const auto& l = f.layout;
  if (l.is_fixed_array || l.is_bounded_array) {
    throw culebra::CulebraError("TypeError",
        culebra::format("cannot assign to {} field `{}`; mutate it via {}[i] = ...",
                        l.is_fixed_array ? "FixedArray" : "BoundedArray",
                        key, l.is_fixed_array ? "" : ".push(...) / "),
        line, col);
  }
  if (l.is_bounded_set || l.is_bounded_map) {
    throw culebra::CulebraError("TypeError",
        culebra::format("cannot assign to {} field `{}`; mutate it through its "
                        "methods",
                        l.is_bounded_set ? "BoundedSet" : "BoundedMap", key),
        line, col);
  }
  if (l.is_struct) {
    // Copy another @packable record of the same class (memcpy its bytes).
    auto* src = tag == TAG_OBJECT
                    ? _jit_record_view(reinterpret_cast<JitObject*>(data))
                    : nullptr;
    if (!src) {
      throw culebra::CulebraError("TypeError", culebra::format(
          "field `{}` expects a `{}` record value", key, l.elem_type), line, col);
    }
    auto* src_core = src->core(line, col);
    if (src->class_name() != l.elem_type) {
      throw culebra::CulebraError("TypeError", culebra::format(
          "field `{}` expects a `{}` record, got `{}`", key, l.elem_type,
          src->class_name()), line, col);
    }
    std::memmove(core->data + view.off + f.offset, src_core->data + src->off,
                 l.size);
    return;  // _consume releases the source record value
  }
  _jit_packable_write_field(core->data + view.off, f, tag, data);
  // _consume releases the assigned value (the write only borrowed it).
}

// --- A view read whole --------------------------------------------------
// What showing, spreading or serializing a view reads: its bytes as they are
// now, decoded into an ordinary value (+1). A record is an Object of its
// fields, a FixedArray or BoundedArray an Array, a BoundedSet a Set, and a
// BoundedMap an Object keyed by its keys.
inline JitValue _jit_plain_record(const uint8_t* rec,
                                  const culebra::PackableLayout& layout);
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_object_set_any(
    JitObject* obj, int8_t key_tag, int64_t key_data, bool mut,
    int8_t val_tag, int64_t val_data, int64_t line, int64_t col,
    bool is_init);  // rt_fixed.inc.h

inline JitValue _jit_plain_collection(const culebra::PackableFieldInfo& l,
                                      const uint8_t* p) {
  if (l.is_bounded_set) {
    auto* s = culebra_runtime_set_new();
    for (size_t i = 0; i < l.capacity; i++) {
      if (!_jit_coll_full(p, i)) continue;
      JitValue v = _jit_coll_read(l, p, i);
      culebra_runtime_set_add(s, v.tag, v.data);
    }
    return {TAG_SET, reinterpret_cast<int64_t>(s)};
  }
  if (l.is_bounded_map) {
    auto* o = culebra_runtime_object_new();
    JitOwnedVal held{TAG_OBJECT, reinterpret_cast<int64_t>(o)};
    for (size_t i = 0; i < l.capacity; i++) {
      if (!_jit_coll_full(p, i)) continue;
      JitValue k = _jit_coll_read(l, p, i);
      JitValue v = _jit_coll_read_val(l, p, i);
      culebra_runtime_object_set_any(o, k.tag, k.data, /*mut=*/false, v.tag,
                                     v.data, 0, 0, /*is_init=*/true);
    }
    return held.consume();
  }
  int64_t n = _jit_coll_count(l, p);
  auto* a = culebra_runtime_array_new_reserved(static_cast<size_t>(n));
  for (int64_t i = 0; i < n; i++) {
    JitValue v = _jit_coll_read(l, p, i);
    culebra_runtime_array_push(a, v.tag, v.data);
  }
  return {TAG_ARRAY, reinterpret_cast<int64_t>(a)};
}

inline JitValue _jit_plain_record(const uint8_t* rec,
                                  const culebra::PackableLayout& layout) {
  auto* o = culebra_runtime_object_new();
  JitOwnedVal held{TAG_OBJECT, reinterpret_cast<int64_t>(o)};
  for (const auto& f : layout.fields) {
    const uint8_t* p = rec + f.offset;
    JitValue v = f.layout.is_struct            ? _jit_plain_record(p, *f.layout.record)
                 : _jit_is_collection(f.layout) ? _jit_plain_collection(f.layout, p)
                                                : _jit_packable_read_field(rec, f);
    _jit_object_set_named(o, f.name, /*mut=*/false, v.tag, v.data, 0, 0,
                          /*is_init=*/true);
  }
  return held.consume();
}

inline JitValue _jit_buf_view_plain(const JitBufView& view, int64_t line,
                                    int64_t col) {
  const uint8_t* p = view.bytes(line, col);
  return view.of == JitBufView::Of::Record
             ? _jit_plain_record(p, *view.layout)
             : _jit_plain_collection(view.info(), p);
}

inline std::string JitBufView::show() const {
  if (!_jit_shared_buf(buffer())->core) return "[dropped SharedBuffer view]";
  JitOwnedVal plain(_jit_buf_view_plain(*this, 0, 0));
  auto s = _culebra_value_to_str_impl(plain.v.tag, plain.v.data);
  if (of != Of::Record) return s;
  return std::string(class_name()) + " " + s;
}

// What a view reads as when read whole (shown, spread, serialized): a Shared
// view's frozen value, a SharedBuffer view's bytes decoded (+1, in `*out`).
// False for any other Object.
inline bool _jit_view_plain(JitObject* obj, JitValue* out, int64_t line,
                            int64_t col) {
  if (obj->is_shared_val) {
    *out = culebra::_jit_shared_val_plain(obj, line, col);
    return true;
  }
  if (auto* view = _jit_buf_view(obj)) {
    *out = _jit_buf_view_plain(*view, line, col);
    return true;
  }
  return false;
}

}  // extern "C" (block continues in rt_fixed.inc.h)

