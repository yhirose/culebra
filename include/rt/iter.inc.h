#pragma once

#include <base/range_bounds.h>

// Iterator protocol runtime: terminal / lazy / string iterators and
// higher-order array helpers.
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.

// Continues the runtime extern "C" block opened in rt_runtime.inc.h
// (split across rt_fixed.inc.h / rt_dispatch.inc.h / rt_iter.inc.h).
extern "C" {

// --- Iterator protocol runtime --------------------------------------------
//
// Kotlin-style protocol: iterator Objects expose three 0-arg closures —
// `iter` (returns self), `has_next` (Bool), `next` (Any). The JIT
// drives for-in and the terminal/lazy methods through C++ runtime
// helpers so each call site emits one factory / terminal call rather
// than a full closure body. State for built-in factories lives in
// JitCells attached to both trampolines; the last two cells are a
// shared lookahead pair (see `_iter_wrap_new`) that lets `has_next()`
// peek and `next()` consume without re-pulling from the step.
//
// Conventions:
//   - `_iter_advance_raw(has_next_cls, next_cls, iter, out_tag, out_data)`
//     steps the wrapper directly (its cached lookahead first) when handed
//     the wrapper's own pair; otherwise calls the has_next/next pair it
//     was handed.
//   - HOF receivers are borrowed: terminal methods only pull values
//     (the caller's +1 outlives the call and the caller releases it),
//     and lazy wrapper factories retain what they store — upstream goes
//     into a capture cell backed by the factory's own retain (or a
//     fresh +1 from _iter_coerce_iterable), owned for the wrapper's
//     lifetime and released when the cell dies.

// Forward declared — defined later alongside the array higher-order
// runtime helpers.
// `param_name` is the callback parameter's name in the method's signature
// ("f" or "p"), used to match the interp's typed-param error verbatim.
inline JitClosure* _culebra_expect_callback(int8_t fn_tag, int64_t fn_data,
                                            size_t expected_arity,
                                            const char* method_name,
                                            const char* param_name,
                                            int64_t line, int64_t col);
// Forward-declared so the lazy iterator combinators (defined above the
// definition) can validate + normalize their callback eagerly.
inline JitClosure* _culebra_capture_callback(int8_t fn_tag, int64_t fn_data,
                                             size_t expected_arity,
                                             const char* method_name,
                                             const char* param_name,
                                             int64_t line, int64_t col);

// Acquire a callback for an EAGER/terminal HOF and own it on every exit —
// the callee-consumes side of the HOF contract. The codegen hands the
// callback value at `+1`; `_culebra_expect_callback` normalizes it (a plain
// Function passes through carrying that `+1`; a callable class instance
// becomes a fresh `+1` adapter that absorbed the instance's `+1` into its
// capture cell) and this wrapper releases the normalized closure on any
// exit, including a throw from the per-element call. The lazy combinators
// take the same `+1` into a capture cell via `_culebra_capture_callback`
// instead. A JitHeldMethod that adopts that +1 (the one type for "a Function
// the runtime calls without its caller's count"), so the call sites read it
// as a JitClosure*.
struct JitHofCallback : JitHeldMethod {
  JitHofCallback(int8_t ft, int64_t fd, size_t arity, const char* method,
                 const char* param, int64_t line, int64_t col)
      : JitHeldMethod(JitHeldMethod::adopt(_culebra_expect_callback(
            ft, fd, arity, method, param, line, col))) {}
};

extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray*
culebra_runtime_object_keys(JitObject* obj);

// Look up a 0-arg method closure on an iterator Object. Returns nullptr
// if the receiver isn't a TAG_OBJECT or doesn't expose `method` as a
// Function. Used once at walk entry so each step skips the per-iteration
// std::map::find.
inline JitHeldMethod _iter_method_closure(JitValue iter_val,
                                          JitKeyName method) {
  if (iter_val.tag != TAG_OBJECT) return {};
  // Instance + proto: class instances carry methods on their class meta
  // proto, while Phase 2 wrapped iterators put them on the instance directly.
  return _protocol_member(reinterpret_cast<JitObject*>(iter_val.data), method);
}

inline JitHeldMethod _iter_has_next_closure(JitValue iter_val) {
  return _iter_method_closure(iter_val, "has_next");
}

inline JitHeldMethod _iter_next_closure(JitValue iter_val) {
  return _iter_method_closure(iter_val, "next");
}

// `dispose()` on a lazy wrapper: close the upstream iterator(s) it pulls from.
// Its captures are exactly those upstreams (see _iter_wrap_new); the interp
// twin is the forwarding dispose _make_iterator attaches.
inline void _iter_dispose_upstreams_fn(JitValue* __ret, JitClosure* cls,
                                       int8_t, int64_t, int64_t, JitValue*) {
  // Close every upstream even if one throws (zip/chain hold two); the first
  // error is the one the caller sees.
  std::exception_ptr first;
  for (size_t i = 0; i < cls->n_captures; i++) {
    JitValue up = cls->captures[i]->value;
    auto dispose_cls = _iter_method_closure(up, "dispose");
    if (!dispose_cls || dispose_cls->arity != 0) continue;
    try {
      culebra_runtime_value_retain(up.tag, up.data);  // the callee consumes it
      JitBorrowedCallSite site;  // an implicit entry, at the op
      auto r = _jit_invoke(dispose_cls, up, 0, nullptr);
      _culebra_value_release_impl(r.tag, r.data);
    } catch (const culebra::Interrupted&) {
      throw;  // a press outranks a dispose's error: it is no error at all
    } catch (...) {
      // thrown value: kept like any other failure; the first is thrown again
      // below, as it is.
      if (!first) first = std::current_exception();
    }
  }
  if (first) std::rethrow_exception(first);
  *__ret = {TAG_NIL, 0};
}

// Open the iterator protocol on `iter`: validate the contract
// (docs/language.md §18.5) and hand back both closures. Every protocol
// open — the for-in head, the inlined iterator HOFs — goes through here,
// so no call site turns a raw property value into a JitClosure* on its
// own. `_iter_method_closure` already rejects a non-Function member, so a
// broken `has_next` can never reach a call through its payload.
// The interp twin is `_check_iter_protocol`; both raise the shared errors.
// Both closures come back at +1: the walk keeps them, and the iterator can
// replace its own `next` while it is walked (the cursor's slots release them).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_protocol_open(
    int8_t tag, int64_t data, int64_t line, int64_t col,
    JitClosure** out_has_next, JitClosure** out_next) {
  JitValue iter_val{tag, data};
  if (tag != TAG_OBJECT) culebra::throw_iter_not_object(line, col);
  auto has_next = _iter_has_next_closure(iter_val);
  auto next = _iter_next_closure(iter_val);
  if (!has_next || !next) culebra::throw_iter_missing_protocol(line, col);
  *out_has_next = has_next.take();
  *out_next = next.take();
}

// The two protocol calls a `for` makes by name, `iter()` as it opens and
// `dispose()` as it leaves: one body for the executor and compiled code, so
// both read the member, check it and call it the same way. Each holds the
// method for its call, which may replace the slot it was read from.
//
inline JitValue _for_call_member(const JitHeldMethod& cls, int8_t tag,
                                 int64_t data, int64_t line, int64_t col) {
  culebra_runtime_value_retain(tag, data);  // the frame's own `self`
  culebra_runtime_set_call_site(line, col);
  return _jit_invoke(cls, {tag, data}, 0, nullptr);
}

// `iter()` on `src` (borrowed), at +1. Anything but a Function there is the
// TypeError the head reports at `line`:`col`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_for_call_iter(
    int8_t tag, int64_t data, int64_t line, int64_t col) {
  JitPropIC ic{};  // per-call scratch
  JitValue fn = culebra_runtime_prop_get(tag, data, "iter", &ic, line, col,
                                         /*own_receiver=*/false,
                                         /*as_callee=*/false);
  if (fn.tag != TAG_FUNC)
    culebra_runtime_type_error_typed(line, col, "Function",
                                     static_cast<int8_t>(fn.tag));
  auto cls = JitHeldMethod::hold(reinterpret_cast<JitClosure*>(fn.data));
  return _for_call_member(cls, tag, data, line, col);
}

// `dispose()` on the iterator a `for` walked, when it carries one that is a
// Function. With `swallow` an exception is already unwinding: the dispose's
// own throw must not replace it, and neither must the value it threw (the
// thrown-value carrier is a global a culebra throw overwrites).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_for_dispose(
    int8_t tag, int64_t data, int64_t swallow, int64_t line, int64_t col) {
  if (tag != TAG_OBJECT) return;
  if (!culebra_runtime_object_has(reinterpret_cast<JitObject*>(data),
                                  "dispose"))
    return;
  JitPropIC ic{};
  JitValue fn = culebra_runtime_prop_get(tag, data, "dispose", &ic, 0, 0,
                                         /*own_receiver=*/false,
                                         /*as_callee=*/false);
  if (fn.tag != TAG_FUNC) return;
  auto cls = JitHeldMethod::hold(reinterpret_cast<JitClosure*>(fn.data));
  auto call = [&] {
    JitValue r = _for_call_member(cls, tag, data, line, col);
    _culebra_value_release_impl(static_cast<int8_t>(r.tag), r.data);
  };
  if (!swallow) {
    call();
    return;
  }
  int8_t flag = 0, ttag = 0;
  int64_t tdata = 0;
  culebra_runtime_save_thrown(&flag, &ttag, &tdata);
  try {
    call();
  } catch (const culebra::Interrupted&) {
    // The press cannot be thrown over what is already unwinding; the next
    // safepoint raises it instead (JitIterDrive's unwind does the same).
    culebra::rearm_interrupt();
  } catch (...) {
    // thrown value: dropped, for the reason above; the restore below puts
    // the unwinding one's payload back over it.
  }
  culebra_runtime_restore_thrown(flag, ttag, tdata);
}

// `for ... in view` over a Shared view walks it by position, as it walks an
// Array: no iterator is made. The open hands back what the cursor reads
// through (+1, see _jit_shared_val_walk), or null for an Object that is no
// view; a step hands the element at `at` over at +1 and answers whether there
// was one.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_shared_for_open(
    JitObject* obj, int64_t line, int64_t col) {
  if (!obj->is_shared_val) return nullptr;
  return culebra::_jit_shared_val_walk(obj, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_shared_for_next(
    JitObject* walk, int64_t at, int8_t* out_tag, int64_t* out_data) {
  JitValue v;
  if (!culebra::_jit_shared_val_step(walk, at, &v)) return 0;
  *out_tag = static_cast<int8_t>(v.tag);
  *out_data = v.data;
  return 1;
}

// Pre-resolve an upstream's has_next / next closures into a pair of
// TAG_LONG cells the lazy factories below thread into their captures.
// Folds the 4-line "cell_new for has_next, cell_new for next" pattern
// every map/filter/take/etc. factory used to repeat verbatim — and
// kept their argument order in sync so chain/zip's index shuffle
// doesn't drift again.
struct IterClosureCells {
  JitCell* has_next;
  JitCell* next;
};
// The cell owns the closure it caches (+1, nil when absent): the upstream can
// replace its own `next` while the chain walks it. Readers take `.data`.
inline JitCell* _iter_closure_cell(JitHeldMethod m) {
  auto v = m.take_value();
  return culebra_runtime_cell_new(static_cast<int8_t>(v.tag), v.data);
}
inline void _iter_replace_closure(JitCell* cell, JitHeldMethod m) {
  auto v = m.take_value();
  _jit_replace_value(cell->value, static_cast<int8_t>(v.tag), v.data);
}
inline IterClosureCells _iter_cache_closure_cells(JitValue iv) {
  return {
      _iter_closure_cell(_iter_has_next_closure(iv)),
      _iter_closure_cell(_iter_next_closure(iv)),
  };
}

// Lookahead state values stored in the state cell appended by
// `_iter_wrap_source`. The cell carries TAG_LONG with these payloads.
enum : int64_t {
  _ITER_LA_EMPTY   = 0,   // no cached value; pull on demand
  _ITER_LA_FILLED  = 1,   // value cell holds a +1 cached lookahead
  _ITER_LA_DRAINED = 2,   // upstream returned done; has_next stays false
  _ITER_LA_RUNNING = 3,   // a step is running (_iter_run_step)
};

// Out of line: the call site is a thread-local read, kept off every step.
[[noreturn, gnu::noinline, gnu::cold]] inline void _iter_already_running() {
  throw culebra::CulebraError("ValueError", "iterator already running",
                              _jit_thread.call_line, _jit_thread.call_col);
}
// Run one step (from EMPTY) with the iterator marked running in the state
// its has_next and next share: the program's code the step runs stepping it
// again raises, at that call, as a running generator does. The mark drops
// to EMPTY on every exit, a throw included.
extern "C++" template <class Step>
inline void _iter_run_step(JitCell* state_cell, Step&& step) {
  if (state_cell->value.data == _ITER_LA_RUNNING) _iter_already_running();
  state_cell->value.data = _ITER_LA_RUNNING;
  struct Lower {
    JitCell* cell;
    ~Lower() {
      assert(cell->value.data == _ITER_LA_RUNNING);
      cell->value.data = _ITER_LA_EMPTY;
    }
  } lower{state_cell};
  step();
}

// A wrapper built by _iter_wrap_with<F>: its step F, and the trampolines its
// `has_next` / `next` closures run F through (_iter_fast_ops below).
struct JitIterFastOps {
  JitIterFastFn step;
  JitNativeFn has_next;
  JitNativeFn next;
};

// What `next()` on a wrapper does, with `false` for its `nil` past the end:
// the cached peek if `has_next()` left one, else one step.
inline bool _iter_la_take(JitClosure* cls, JitIterFastFn step,
                          int8_t* out_tag, int64_t* out_data) {
  size_t n = cls->n_captures;
  JitCell* state_cell = cls->captures[n - 2];
  if (state_cell->value.data == _ITER_LA_FILLED) {
    // The cell's +1 transfers to the caller.
    JitCell* value_cell = cls->captures[n - 1];
    *out_tag = value_cell->value.tag;
    *out_data = value_cell->value.data;
    state_cell->value = {TAG_LONG, _ITER_LA_EMPTY};
    value_cell->value = {TAG_NIL, 0};
    return true;
  }
  if (state_cell->value.data == _ITER_LA_DRAINED) return false;
  bool done;
  step(cls, &done, out_tag, out_data);
  if (done) state_cell->value = {TAG_LONG, _ITER_LA_DRAINED};
  return !done;
}

// Whether stepping `ops` directly is the same as calling `has_next` / `next`:
// they are its trampolines, over one shared lookahead. A pair that was
// replaced (`remove` then set), or a `next` taken from another iterator, is
// called instead. The fn_ptr matches come first: they establish the layout
// (the lookahead cells last) that the cell compare reads.
inline bool _iter_fast_walks(const JitIterFastOps& ops,
                             const JitClosure* has_next,
                             const JitClosure* next) {
  return has_next && next &&
         has_next->fn_ptr == reinterpret_cast<void*>(ops.has_next.entry()) &&
         next->fn_ptr == reinterpret_cast<void*>(ops.next.entry()) &&
         has_next->captures[has_next->n_captures - 2] ==
             next->captures[next->n_captures - 2];
}

// Pull the next value via out-params. For a wrapper whose own pair is handed
// in (_iter_fast_walks), steps it directly, consulting the lookahead cells so
// a prior `has_next()` peek is consumed transparently. Otherwise calls
// `has_next()` then `next()` on the closures it was handed.
inline bool _iter_advance_raw(JitClosure* has_next_cls, JitClosure* next_cls,
                              JitValue iter_val,
                              int8_t* out_tag, int64_t* out_data) {
  if (iter_val.tag == TAG_OBJECT) {
    auto* iter_obj = reinterpret_cast<JitObject*>(iter_val.data);
    if (auto* g = iter_obj->generator_frame()) {
      if (has_next_cls && next_cls && _jit_gen_walks(has_next_cls, next_cls)) {
        JitBorrowedCallSite site;  // the entry the slow path below makes
        return _jit_gen_advance(g, out_tag, out_data);
      }
    }
    if (auto* ops = iter_obj->fast_ops;
        ops && _iter_fast_walks(*ops, has_next_cls, next_cls))
      return _iter_la_take(next_cls, ops->step, out_tag, out_data);
  }
  // Slow path: user-built iterator. Drive its has_next() / next()
  // closures directly; the user owns any caching they need. A non-iterator
  // receiver (no has_next/next, or one of them bound to a non-Function)
  // yields null closures — this is where a lazy chain first meets a broken
  // upstream, since the combinator factories resolve without validating
  // (throwing there would move the error to chain-build time, which the
  // interp does not do). Positionless: the op-position backfill reports it
  // at the advance that hit it, like the interp's own throw here.
  if (!has_next_cls || !next_cls) culebra::throw_iter_missing_protocol();
  JitBorrowedCallSite site;  // an implicit entry, at the advancing op
  culebra_runtime_value_retain(iter_val.tag, iter_val.data);
  auto hn = _jit_invoke(has_next_cls, iter_val, 0, nullptr);
  // docs §18.5: `next()` runs when `has_next()` was *truthy*, so a Long/Float
  // answer counts and anything else is the type error the interp's `to_bool`
  // raises here — treating a non-Bool as "drained" ended the walk in silence.
  // Positionless like the protocol error above; the release happens first so
  // the throw does not strand the answer's +1.
  bool has;
  if (hn.tag == TAG_BOOL) {
    has = hn.data != 0;
  } else {
    JitUnwindRelease g{hn};  // the type error below leaves the answer to us
    has = culebra_runtime_to_bool_borrow(static_cast<int8_t>(hn.tag), hn.data,
                                         0, 0);
  }
  _culebra_value_release_impl(hn.tag, hn.data);
  if (!has) return false;
  culebra_runtime_value_retain(iter_val.tag, iter_val.data);
  auto v = _jit_invoke(next_cls, iter_val, 0, nullptr);
  *out_tag = v.tag;
  *out_data = v.data;
  return true;
}

// Pull the next value from an iterator using pre-cached `has_next` +
// `next` closures. Returns true with `out_v` holding a +1-retained
// Value on success; false on done. Uses the raw fast path when
// available (see `_iter_advance_raw`).
inline bool _iter_pull(JitClosure* has_next_cls, JitClosure* next_cls,
                       JitValue iter_val, JitValue& out_v) {
  // out_tag is i8 (the IR alloca ABI); JitValue::tag is now i64, so write
  // through an i8 temp and widen.
  int8_t tag;
  bool ok = _iter_advance_raw(has_next_cls, next_cls, iter_val, &tag,
                              &out_v.data);
  out_v.tag = tag;
  return ok;
}

// Forward decl: `culebra_runtime_cell_retain` is defined further down
// alongside the other refcount entries (one big TU; the iterator
// factories above need this before that definition is parsed).
extern "C" {
CULEBRA_RT_KEEP void culebra_runtime_cell_retain(JitCell* c);
}

// Build a wrapper iterator Object exposing the Kotlin-style
// `Iterator { has_next() -> Bool, next() -> Any }` + `Iterable.iter()`
// protocol. Both has_next / next closures share the SAME captures
// slab (built once from `captures` + 2 trailing lookahead cells so
// `_iter_advance_raw` and the user-visible trampolines can peek/cache
// transparently).
//
// Captures layout: [user's captures..., state_cell, value_cell].
// state_cell.value.data ∈ { _ITER_LA_EMPTY, _ITER_LA_FILLED, _ITER_LA_DRAINED,
// _ITER_LA_RUNNING }.
// value_cell holds a +1-owned lookahead while state == FILLED.
// `n_upstreams` is how many of the leading `captures` hold the iterator(s) this
// wrapper pulls from (0 for a source iterator, 2 for zip/chain). They get a
// forwarding `dispose`, since from the consumer's side a lazy chain is one
// iterator: closing it must close its source, or `for x in gen().map(f)
// { break }` would skip gen()'s defers (§18.5).
inline JitObject* _iter_wrap_new(JitNativeFn has_next_fn, JitNativeFn next_fn,
                                 std::initializer_list<JitCell*> captures,
                                 size_t n_upstreams = 0) {
  auto* state_cell = culebra_runtime_cell_new(TAG_LONG, _ITER_LA_EMPTY);
  auto* value_cell = culebra_runtime_cell_new(TAG_NIL, 0);
  size_t total = captures.size() + 2;
  auto write_captures = [&](JitClosure* cls) {
    size_t i = 0;
    for (auto* c : captures) {
      culebra_runtime_cell_retain(c);
      cls->captures[i++] = c;
    }
    culebra_runtime_cell_retain(state_cell);
    cls->captures[i++] = state_cell;
    culebra_runtime_cell_retain(value_cell);
    cls->captures[i++] = value_cell;
  };
  auto* iter_cls = _jit_native_closure(_jit_native<_jit_iter_self>, 0, 0);
  auto* has_next_cls = _jit_native_closure(has_next_fn, total, 0);
  write_captures(has_next_cls);
  auto* next_cls = _jit_native_closure(next_fn, total, 0);
  write_captures(next_cls);
  // Only attach the forwarding dispose when something upstream actually has
  // one, so a built-in chain keeps a dispose-free wrapper (and the for-in exit
  // keeps skipping the call) — same rule as the interp wrapper.
  JitClosure* dispose_cls = nullptr;
  size_t n_up = n_upstreams < captures.size() ? n_upstreams : captures.size();
  for (size_t i = 0; i < n_up && !dispose_cls; i++) {
    if (_iter_method_closure(captures.begin()[i]->value, "dispose")) {
      dispose_cls = _jit_native_closure(
          _jit_native<_iter_dispose_upstreams_fn>, n_up, 0);
      for (size_t j = 0; j < n_up; j++) {
        culebra_runtime_cell_retain(captures.begin()[j]);
        dispose_cls->captures[j] = captures.begin()[j];
      }
    }
  }
  // Caller transferred +1 on each user cell — release the originals
  // since we now hold one retain per cell per closure (above).
  for (auto* c : captures) _culebra_cell_release(c);
  _culebra_cell_release(state_cell);
  _culebra_cell_release(value_cell);
  auto* obj = culebra_runtime_object_new();
  culebra_runtime_object_set(obj, "iter", /*mut*/ false, GC_TAG_FUNC,
                             reinterpret_cast<int64_t>(iter_cls), 0, 0);
  culebra_runtime_object_set(obj, "has_next", /*mut*/ false, GC_TAG_FUNC,
                             reinterpret_cast<int64_t>(has_next_cls), 0, 0);
  culebra_runtime_object_set(obj, "next", /*mut*/ false, GC_TAG_FUNC,
                             reinterpret_cast<int64_t>(next_cls), 0, 0);
  if (dispose_cls) {
    culebra_runtime_object_set(obj, "dispose", /*mut*/ false, GC_TAG_FUNC,
                               reinterpret_cast<int64_t>(dispose_cls), 0, 0);
  }
  return obj;
}

}  // extern "C" (close briefly for the iterator-wrapper templates)

// has_next() trampoline. Peeks one value via FastFn (caching in the
// state cells) so a subsequent `next()` can consume the cached value
// without re-invoking FastFn. Idempotent on repeat calls.
template <JitIterFastFn FastFn>
inline void _iter_trampoline_has_next_fn(JitValue* __ret, JitClosure* cls, int8_t,
                                         int64_t, int64_t, JitValue*) {
  size_t n = cls->n_captures;
  JitCell* state_cell = cls->captures[n - 2];
  if (state_cell->value.data == _ITER_LA_FILLED) { *__ret = {TAG_BOOL, 1}; return; }
  if (state_cell->value.data == _ITER_LA_DRAINED) { *__ret = {TAG_BOOL, 0}; return; }
  bool done;
  int8_t tag;
  int64_t data;
  FastFn(cls, &done, &tag, &data);
  if (done) {
    state_cell->value = {TAG_LONG, _ITER_LA_DRAINED};
    { *__ret = {TAG_BOOL, 0}; return; }
  }
  state_cell->value = {TAG_LONG, _ITER_LA_FILLED};
  cls->captures[n - 1]->value = {tag, data};   // +1 transfers into the cell
  { *__ret = {TAG_BOOL, 1}; return; }
}

// next() trampoline. Returns the cached lookahead when present (cheap
// path after has_next()), otherwise pulls a fresh value via FastFn.
// Calling next() past end yields nil; the contract advises pairing
// with has_next() to avoid that case.
template <JitIterFastFn FastFn>
inline void _iter_trampoline_next_fn(JitValue* __ret, JitClosure* cls, int8_t,
                                     int64_t, int64_t, JitValue*) {
  int8_t tag;
  int64_t data;
  *__ret = _iter_la_take(cls, FastFn, &tag, &data) ? JitValue{tag, data}
                                                   : JitValue{TAG_NIL, 0};
}

template <JitIterFastFn FastFn>
inline constexpr JitIterFastOps _iter_fast_ops{
    FastFn, _jit_native<_iter_trampoline_has_next_fn<FastFn>>,
    _jit_native<_iter_trampoline_next_fn<FastFn>>};

// Build a wrapper Object whose user-visible has_next / next trampoline
// to `FastFn` (shared lookahead cells) and whose `fast_ops` lets
// `_iter_advance_raw` step `FastFn` directly while it is handed that pair,
// still respecting any cached peek.
template <JitIterFastFn FastFn>
inline JitObject* _iter_wrap_with(std::initializer_list<JitCell*> captures,
                                  size_t n_upstreams) {
  constexpr const JitIterFastOps& ops = _iter_fast_ops<FastFn>;
  auto* obj = _iter_wrap_new(ops.has_next, ops.next, captures, n_upstreams);
  obj->fast_ops = &ops;
  return obj;
}

// A source whose step runs none of the program's code (an Array's, a
// range's, a string's, a file's lines) and pulls from no iterator: nothing
// can step it again while it steps, so it runs unmarked.
template <JitIterFastFn FastFn>
inline JitObject* _iter_wrap_source(std::initializer_list<JitCell*> captures) {
  return _iter_wrap_with<FastFn>(captures, 0);
}

// `FastFn` run as one step (_iter_run_step): the state cell is the one the
// closure stepping it (has_next's or next's) shares.
template <JitIterFastFn FastFn>
inline void _iter_guarded_fast_fn(JitClosure* cls, bool* done,
                                  int8_t* out_tag, int64_t* out_data) {
  _iter_run_step(cls->captures[cls->n_captures - 2],
                 [&] { FastFn(cls, done, out_tag, out_data); });
}

// The wrapper for a step that can run the program's code (a callback, an
// upstream iterator it pulls from, a key's `eq`), marked running while it
// does.
template <JitIterFastFn FastFn>
inline JitObject* _iter_wrap_fast(std::initializer_list<JitCell*> captures,
                                  size_t n_upstreams = 0) {
  return _iter_wrap_with<&_iter_guarded_fast_fn<FastFn>>(captures,
                                                        n_upstreams);
}

// Give a source iterator the `dispose` that closes what it reads: `fn` runs
// with `cell` (shared with the iterator's own closures) as its one capture.
inline void _iter_set_dispose(JitObject* it, JitNativeFn fn, JitCell* cell) {
  auto* dispose_cls = _jit_native_closure(fn, 1, 0);
  culebra_runtime_cell_retain(cell);
  dispose_cls->captures[0] = cell;
  it->set_or_append("dispose",
      JitValue{TAG_FUNC, reinterpret_cast<int64_t>(dispose_cls)}, false);
}

// Bind-time mirror of the interp's `f: Function` typed-param check: reject a
// non-callable callback BEFORE the terminal's JitIterDrive opens, so this
// edge does NOT dispose — the interp raises it at argument binding, outside
// the dispatch wrapper's dispose fold. (A wrong-ARITY function is the other
// case: the interp checks it inside the terminal body, so it DOES dispose —
// which falls out of JitHofCallback running after the drive below.) Accepts
// exactly what _culebra_expect_callback accepts; a pass consumes nothing.
inline void _culebra_callback_type_precheck(int8_t fn_tag, int64_t fn_data,
                                            const char* param_name) {
  if (fn_tag == TAG_FUNC || _culebra_has_call_operator(fn_tag, fn_data)) return;
  _culebra_value_release_impl(fn_tag, fn_data);  // the callee-consumes +1
  throw culebra::CulebraError("TypeError",
      culebra::format("type error: parameter '{}' expects Function", param_name),
      _jit_thread.callback_line, _jit_thread.callback_col);
}

// Defined below, next to the coercions chain/zip/flat_map use.
extern "C" inline JitValue _iter_coerce_iterable(int8_t t, int64_t d,
                                                 int64_t line, int64_t col);

// What an iterator method walks: the receiver itself when it is an iterator,
// else a fresh walk of anything else it is handed (_iter_coerce_iterable),
// which this owns for the length of the call: a Range, Set or Tuple, which
// resolve the whole iterator method set too (docs/language.md §18.5), or an
// Array, which `enumerate`, `distinct` and `flatten` walk. Each call walks
// them from the start, as `x.iter().m()` would. A Range that has no sequence
// to walk (a Float or an open end) raises here, at the call, as iterating it
// does. `v` is borrowed, as the receiver is; a lazy adapter takes its own
// reference. The one door every iterator method's receiver goes through, so
// no method can take a Range for an iterator.
//
// `held` is a +1 the caller owns from entry (a callback the method goes on
// to capture or check): released if the open raises, left to the caller
// otherwise.
struct JitIterWalk {
  std::optional<JitOwnedVal> fresh;
  JitValue v;
  JitIterWalk(int8_t t, int64_t d, int64_t line, int64_t col,
              JitValue held = JitValue{TAG_NIL, 0})
      : v{t, d} {
    if (t == TAG_OBJECT && !culebra_runtime_is_range(t, d)) return;
    JitOwnedVal guard{held};
    fresh.emplace(_iter_coerce_iterable(t, d, line, col));
    v = fresh->borrow();
    (void)guard.consume();
  }
};

// Owns one terminal drain over an iterator (docs §18.5): resolves the
// protocol closures once, pulls via `next()`, and guarantees the iterator's
// dispose() runs exactly once on every exit — drain, early exit, or unwind.
// Every terminal goes through this (the ratchet in tools/checks/check_iter_wiring.sh
// pins raw `_iter_pull` loops to the audited set), so the runtime helper is
// the single choke point covering all call shapes for all three backends.
//
// Protocol: construct FIRST in the helper (before the JitHofCallback / any
// accumulator guard) so on unwind the dtor disposes AFTER the guards release
// — the interp order, where the terminal's locals die before the dispatch
// wrapper's catch runs dispose. Call `finish()` after the last pull and
// BEFORE handing the result out (+1 out-params / return): it disposes with
// the result still guarded, so a throwing dispose propagates without
// stranding it (the interp twin disposes between the method body and the
// return). The dtor covers the unwind edge — swallowing a throwing dispose
// there so the in-flight error survives, the same line the for-in pads draw.
class JitIterDrive {
 public:
  // `held`, as JitIterWalk's: a caller's +1 released if the open or the
  // protocol lookups raise.
  JitIterDrive(int8_t it, int64_t id, int64_t line, int64_t col,
               JitValue held = JitValue{TAG_NIL, 0})
      : held_(held),
        walk_(it, id, line, col),
        iter_(walk_.v),
        has_next_cls_(_iter_has_next_closure(iter_)),
        next_cls_(_iter_next_closure(iter_)),
        uncaught_(std::uncaught_exceptions()) {
    (void)held_.consume();
  }
  JitIterDrive(const JitIterDrive&) = delete;
  JitIterDrive& operator=(const JitIterDrive&) = delete;

  // The next value, owned from the moment it is pulled, or none once the
  // iterator is drained. A terminal hands it on with consume() or lets it go
  // at the end of the loop body, so a step that throws never strands it.
  std::optional<JitOwnedVal> next() {
    JitValue v;
    if (!_iter_pull(has_next_cls_, next_cls_, iter_, v)) return std::nullopt;
    return JitOwnedVal(v);
  }

  // Dispose eagerly on the normal path (drain or early exit); a throw here
  // propagates while the caller's result is still guarded.
  void finish() {
    if (done_) return;
    done_ = true;
    dispose();
  }

  ~JitIterDrive() noexcept(false) {
    if (done_) return;
    if (std::uncaught_exceptions() > uncaught_) {
      // Unwinding: swallow a throwing dispose so the in-flight error
      // survives. The thrown/pending carriers are globals a culebra throw
      // from dispose() overwrites even when its C++ exception is swallowed
      // — save/restore them, as the codegen swallow pad does.
      int8_t flag, tag;
      int64_t data;
      culebra_runtime_save_thrown(&flag, &tag, &data);
      try {
        dispose();
      } catch (const culebra::Interrupted&) {
        // The press cannot be thrown over the error already unwinding; the
        // next safepoint raises it instead.
        culebra::rearm_interrupt();
      } catch (...) {
        // thrown value: dropped. An error is already unwinding, and the
        // restore below puts its payload back over the one this left.
      }
      culebra_runtime_restore_thrown(flag, tag, data);
    } else {
      dispose();  // early exit that skipped finish(): drain rule, propagate
    }
  }

 private:
  // One lookup; a dispose-free iterator (any built-in-source chain) returns
  // immediately, so the per-drive cost stays a single property probe.
  void dispose() {
    auto dispose_cls = _iter_method_closure(iter_, "dispose");
    if (!dispose_cls || dispose_cls->arity != 0) return;
    culebra_runtime_value_retain(iter_.tag, iter_.data);  // callee consumes
    JitBorrowedCallSite site;  // an implicit entry, at the op
    auto r = _jit_invoke(dispose_cls, iter_, 0, nullptr);
    _culebra_value_release_impl(r.tag, r.data);
  }

  JitOwnedVal held_;  // first: it covers everything the ctor opens
  JitIterWalk walk_;  // it outlives the dispose the dtor runs
  JitValue iter_;
  JitHeldMethod has_next_cls_;
  JitHeldMethod next_cls_;
  int uncaught_;
  bool done_ = false;
};

extern "C" {

// --- Terminal iterator methods --------------------------------------------

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_iter_collect(
    int8_t it, int64_t id) {
  JitIterDrive drive{it, id, 0, 0};
  auto* out = culebra_runtime_array_new();
  // Helper-owned accumulator: if a lazy map/filter callback in the chain throws
  // while pulling, this frees `out` (and the elements collected so far) on the
  // unwind edge instead of stranding it. Same shape as array_map's out_guard.
  JitOwnedVal out_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)});
  while (auto v = drive.next()) {
    JitValue e = v->consume();
    culebra_runtime_array_push(out, e.tag, e.data);  // consumes +1
  }
  drive.finish();
  out_guard.consume();
  return out;
}

// `x.to_array()` / `x.collect()`: the receiver's elements as a fresh Array,
// on every receiver either name resolves on. An Array copies, a Set, Tuple
// or Tensor converts directly, and an iterator or a Range is walked.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_seq_to_array(
    int8_t t, int64_t d) {
  switch (t) {
    case TAG_ARRAY:  // a Tuple is an Array's storage: the same copy
    case TAG_TUPLE:
      return culebra_runtime_tuple_to_array(reinterpret_cast<JitArray*>(d));
    case TAG_SET:
      return culebra_runtime_set_to_array(reinterpret_cast<JitSet*>(d));
    case TAG_TENSOR:  // above rank 2 it raises positionless
      return culebra_runtime_tensor_to_array(reinterpret_cast<JitTensor*>(d));
    default:
      return culebra_runtime_iter_collect(t, d);
  }
}

// Terminal join: drain the iterator, concatenating elements with `sep`,
// mirroring culebra_runtime_array_join so an iterator `.join(sep)` needs no
// intermediate `.collect()`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_iter_join(
    int8_t it, int64_t id, const char* sep) {
  JitIterDrive drive{it, id, 0, 0};
  std::string out;
  bool first = true;
  while (auto v = drive.next()) {
    if (!first) out += sep;
    first = false;
    JitValue e = v->borrow();
    if (e.tag == TAG_STRING || e.tag == TAG_STRINGVIEW) {
      out += _culebra_str_view(e.tag, e.data);
    } else {
      out += _culebra_value_to_str_impl(e.tag, e.data);
    }
  }
  drive.finish();
  return _culebra_heap_str(out);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_iter_count(
    int8_t it, int64_t id) {
  JitIterDrive drive{it, id, 0, 0};
  int64_t n = 0;
  while (drive.next()) n++;
  drive.finish();
  return n;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_for_each(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  // Callback checks straddle the drive on purpose: the TYPE precheck mirrors
  // the interp's bind-time typed-param error (before the wrapper body — no
  // dispose), while JitHofCallback's ARITY check mirrors the in-body
  // callback arity check (dispose runs, via the drive's dtor).
  _culebra_callback_type_precheck(ft, fd, "f");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 1, "for_each", "f", line, col);
  while (auto v = drive.next()) {
    auto r = _culebra_invoke1_at(fn, v->consume(), line, col);
    _culebra_value_release_impl(r.tag, r.data);
  }
  drive.finish();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_reduce(
    int8_t it, int64_t id, int8_t init_tag, int64_t init_data,
    int8_t ft, int64_t fd, int64_t line, int64_t col, int8_t* out_tag,
    int64_t* out_data) {
  // Own the codegen-consumed seed / running accumulator across every throw
  // point — the callback checks, a throwing pull, the finish() dispose — so
  // the unwind edge releases it instead of stranding (the bare-JitValue form
  // leaked the accumulator when the producer threw between callback calls).
  JitOwnedVal acc{init_tag, init_data};
  _culebra_callback_type_precheck(ft, fd, "f");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 2, "reduce", "f", line, col);
  while (auto v = drive.next()) {
    acc = JitOwnedVal(
        _culebra_invoke2_at(fn, acc.consume(), v->consume(), line, col));
  }
  drive.finish();
  auto out = acc.consume();
  *out_tag = out.tag;
  *out_data = out.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_find(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col,
    int8_t* out_tag, int64_t* out_data) {
  _culebra_callback_type_precheck(ft, fd, "p");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 1, "find", "p", line, col);
  // Holds the match across finish(): the dispose runs before the +1 handoff
  // to the out-params, and a throwing dispose releases the match via this
  // guard instead of stranding it. Nil doubles as the no-match answer.
  JitOwnedVal found(TAG_NIL, 0);
  while (auto v = drive.next()) {
    JitValue e = v->borrow();
    culebra_runtime_value_retain(e.tag, e.data);   // an extra +1 for the call
    auto r = _culebra_invoke1_at(fn, e, line, col);  // consumes the extra +1
    JitOwnedVal rg(r);                             // result +1
    bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    if (keep) {
      found = std::move(*v);
      break;
    }
  }
  drive.finish();
  auto kept = found.consume();
  *out_tag = kept.tag;
  *out_data = kept.data;
}

// position: index of the first match, or nil (out_tag 0) when none matches.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_position(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col,
    int8_t* out_tag, int64_t* out_data) {
  _culebra_callback_type_precheck(ft, fd, "p");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 1, "position", "p", line, col);
  int64_t i = 0;
  bool hit = false;
  while (auto v = drive.next()) {
    auto r = _culebra_invoke1_at(fn, v->consume(), line, col);
    hit = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    _culebra_value_release_impl(r.tag, r.data);
    if (hit) break;
    i++;
  }
  drive.finish();
  *out_tag = hit ? TAG_LONG : 0;
  *out_data = hit ? i : 0;
}

// contains: short-circuiting membership using the same value equality as
// culebra_runtime_array_contains. The needle is borrowed (never stored).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_iter_contains(
    int8_t it, int64_t id, int8_t nt, int64_t nd) {
  JitIterDrive drive{it, id, 0, 0};
  bool hit = false;
  while (auto v = drive.next()) {
    JitValue e = v->borrow();
    hit = _culebra_value_equal(e.tag, e.data, nt, nd);
    if (hit) break;
  }
  drive.finish();
  return hit ? 1 : 0;
}

// first/last/nth hand the pulled value's +1 straight to the out-param; an
// exhausted iterator answers nil (out_tag 0), matching `find`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_first(
    int8_t it, int64_t id, int8_t* out_tag, int64_t* out_data) {
  JitIterDrive drive{it, id, 0, 0};
  // Guard the result across finish() — dispose runs before the +1 handoff.
  JitOwnedVal found(TAG_NIL, 0);
  if (auto v = drive.next()) found = std::move(*v);
  drive.finish();
  auto kept = found.consume();
  *out_tag = kept.tag;
  *out_data = kept.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_last(
    int8_t it, int64_t id, int8_t* out_tag, int64_t* out_data) {
  JitIterDrive drive{it, id, 0, 0};
  // Holds the newest pulled value; each replacement releases the previous one,
  // and an unwind out of the pull frees whatever is held.
  JitOwnedVal best(TAG_NIL, 0);
  while (auto v = drive.next()) best = std::move(*v);
  drive.finish();
  auto kept = best.consume();
  *out_tag = kept.tag;
  *out_data = kept.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_iter_nth(
    int8_t it, int64_t id, int64_t n, int64_t line, int64_t col,
    int8_t* out_tag, int64_t* out_data) {
  JitIterDrive drive{it, id, line, col};
  if (n < 0) {
    // The dtor disposes on this unwind too — the interp wrapper does the
    // same (the ValueError is raised inside the wrapped terminal body).
    throw culebra::CulebraError("ValueError", "nth() n must not be negative",
                                line, col);
  }
  JitOwnedVal found(TAG_NIL, 0);
  for (int64_t i = 0; auto v = drive.next(); i++) {
    if (i == n) {
      found = std::move(*v);
      break;
    }
  }
  drive.finish();
  auto kept = found.consume();
  *out_tag = kept.tag;
  *out_data = kept.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_iter_any(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  _culebra_callback_type_precheck(ft, fd, "p");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 1, "any", "p", line, col);
  bool hit = false;
  while (auto v = drive.next()) {
    auto r = _culebra_invoke1_at(fn, v->consume(), line, col);
    hit = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    _culebra_value_release_impl(r.tag, r.data);
    if (hit) break;
  }
  drive.finish();
  return hit ? 1 : 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_iter_all(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  _culebra_callback_type_precheck(ft, fd, "p");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 1, "all", "p", line, col);
  bool miss = false;
  while (auto v = drive.next()) {
    auto r = _culebra_invoke1_at(fn, v->consume(), line, col);
    miss = !((r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false);
    _culebra_value_release_impl(r.tag, r.data);
    if (miss) break;
  }
  drive.finish();
  return miss ? 0 : 1;
}

// Sum/product/min/max share the same iterate-and-accumulate shape.
// `min` / `max` on an empty input throw, since there's no natural
// identity for them.

// Numeric accumulator shared by sum/product over both receiver kinds. It
// stays integral while every element is a Long and promotes at the first
// Float, so an all-Long input still answers a Long (`[1, 2].sum()` is 3,
// not 3.0). Mirrors the interp, which accumulates into a Value and lets
// its Long/Float arithmetic promote.
struct _JitNumAcc {
  int64_t i;
  double d;
  bool is_float;

  explicit _JitNumAcc(int64_t init) : i(init), d(0), is_float(false) {}

  void promote() {
    if (!is_float) {
      d = static_cast<double>(i);
      is_float = true;
    }
  }
  JitValue value() const {
    return is_float ? JitValue{TAG_FLOAT, _culebra_double_to_bits(d)}
                    : JitValue{TAG_LONG, i};
  }
};

// Whether `cand` replaces `best` in a min / max, by the language's `<`. Ties
// keep the earlier element.
inline bool _beats(JitValue cand, JitValue best, bool want_max, int64_t line,
                   int64_t col) {
  const JitValue lo = want_max ? best : cand, hi = want_max ? cand : best;
  return _culebra_value_less(lo, hi, line, col);
}

// Fold one element into a sum/product accumulator (`mul` selects product),
// for an iterator's terminal and an Array's alike. The element is borrowed.
// A non-numeric reports like the interp's Value::to_double_coerce
// ("expected Long or Float, got X").
inline void _agg_step(_JitNumAcc& acc, JitValue v, bool mul, int64_t line,
                      int64_t col) {
  if (v.tag == TAG_LONG && !acc.is_float) {
    if (mul) acc.i *= v.data; else acc.i += v.data;
    return;
  }
  double x = 0;
  if (v.tag == TAG_LONG) {
    x = static_cast<double>(v.data);
  } else if (v.tag == TAG_FLOAT) {
    x = _culebra_float_to_double(v.data);
  } else {
    culebra_runtime_type_error_typed(line, col, "Long or Float", v.tag);
  }
  acc.promote();
  if (mul) acc.d *= x; else acc.d += x;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_iter_sum(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterDrive drive{it, id, line, col};
  _JitNumAcc acc(0);
  while (auto v = drive.next()) _agg_step(acc, v->borrow(), false, line, col);
  drive.finish();
  return acc.value();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_iter_product(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterDrive drive{it, id, line, col};
  _JitNumAcc acc(1);
  while (auto v = drive.next()) _agg_step(acc, v->borrow(), true, line, col);
  drive.finish();
  return acc.value();
}

// min/max return the winning ELEMENT, so a Float input answers a Float and
// a Long input a Long; the elements compare by `<`. Ties keep the earlier
// element. Each pulled value carries a +1: the winner keeps it, the loser's
// is released.
inline JitValue _iter_minmax(int8_t it, int64_t id, bool want_max,
                             const char* what, int64_t line, int64_t col) {
  JitIterDrive drive{it, id, line, col};
  auto first = drive.next();
  if (!first) {
    // The dtor disposes on this unwind (interp raises inside the wrapper).
    throw culebra::CulebraError(
        "ValueError", std::string(what) + " of empty Iterator", line, col);
  }
  JitOwnedVal best = std::move(*first);
  while (auto cand = drive.next()) {
    if (_beats(cand->borrow(), best.borrow(), want_max, line, col))
      best = std::move(*cand);   // releases the old best
  }
  drive.finish();
  return best.consume();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_iter_min(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  return _iter_minmax(it, id, false, "min", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_iter_max(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  return _iter_minmax(it, id, true, "max", line, col);
}

// The key `f` gives a min_by / max_by element, owned: any value `<` orders
// is one, a String or a Tuple among them.
inline JitOwnedVal _minmax_key(JitHofCallback& fn, JitValue e, int64_t line,
                               int64_t col) {
  culebra_runtime_value_retain(e.tag, e.data);   // the call consumes one
  return JitOwnedVal(_culebra_invoke1_at(fn, e, line, col));
}

// Keyed min/max: the callback supplies the ordering key, the ELEMENT is
// returned. `f` runs once per element, on a +1 of its own (_minmax_key); the
// pulled +1 stays with the element, so the winner moves into `best` and a
// loser goes at the end of its loop body.
inline JitValue _iter_minmax_by(int8_t it, int64_t id, int8_t ft, int64_t fd,
                                bool want_max, const char* what,
                                int64_t line, int64_t col) {
  _culebra_callback_type_precheck(ft, fd, "f");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  JitHofCallback fn(ft, fd, 1, what, "f", line, col);
  auto first = drive.next();
  if (!first) {
    // The dtor disposes on this unwind (interp raises inside the wrapper).
    throw culebra::CulebraError(
        "ValueError", std::string(what) + " of empty Iterator", line, col);
  }
  JitOwnedVal best = std::move(*first);
  JitOwnedVal bestk = _minmax_key(fn, best.borrow(), line, col);
  while (auto cand = drive.next()) {
    JitOwnedVal k = _minmax_key(fn, cand->borrow(), line, col);
    if (_beats(k.borrow(), bestk.borrow(), want_max, line, col)) {
      best = std::move(*cand);   // releases the old best
      bestk = std::move(k);
    }
  }
  drive.finish();
  return best.consume();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_iter_min_by(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  return _iter_minmax_by(it, id, ft, fd, false, "min_by", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_iter_max_by(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  return _iter_minmax_by(it, id, ft, fd, true, "max_by", line, col);
}

// --- Lazy iterator wrappers: each factory returns a new iterator Object.
// Captures are stored in cells attached to the wrapper's `next` closure.
// Cells transfer their +1 to the closure; callers should not retain
// after handing a value to a factory.

// Lazy-combinator call-site plumbing. A lazy map/filter/take_while/flat_map
// invokes its callback per element through the bare closure ABI (no line/
// col), so a builtin handed in as a value (`[..].iter().map(to_long)`) whose
// ns trampoline throws position-less would lose its location — unlike the
// eager HOFs, which record it via `_culebra_expect_callback`. Each factory
// appends a packed `(line<<32|col)` cell as its LAST user capture (just
// before `_iter_wrap_new`'s two trailing lookahead cells), and the fast_fn
// publishes it into `_jit_thread` right before invoking the callback.
inline JitCell* _iter_pos_cell(int64_t line, int64_t col) {
  return culebra_runtime_cell_new(TAG_LONG, _jit_pack_pos(line, col));
}
// The decode half, for the combinators that read the cell back.
inline _JitPos _iter_unpack_pos(const JitCell* cell) {
  return _jit_unpack_pos(cell->value.data);
}
inline void _iter_publish_call_site(JitClosure* cls) {
  // Last user capture = captures[n-3]; [n-2]/[n-1] are the lookahead pair.
  auto [line, col] = _iter_unpack_pos(cls->captures[cls->n_captures - 3]);
  culebra_runtime_set_call_site(line, col);
}

// map: captures upstream + fn. Fast form feeds cascading raw-advance
// through chained wrappers so a deep map/filter/take stack pays zero
// step-object allocations per iteration. Upstream's `next` closure is
// cached at factory time in captures[2] to drop the per-step map::find.
inline void _iter_map_fast_fn(JitClosure* cls, bool* done,
                              int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto fnv = cls->captures[1]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  int8_t tag;
  int64_t data;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  auto* fn_cls = reinterpret_cast<JitClosure*>(fnv.data);
  _iter_publish_call_site(cls);
  auto mapped = _culebra_invoke1(fn_cls, {tag, data});
  *done = false;
  *out_tag = mapped.tag;
  *out_data = mapped.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_map(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "map", "f", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* f = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_map_fast_fn>(
      {up, f, up_has_next_cell, up_next_cell, _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// filter: captures upstream + predicate + cached upstream next.
inline void _iter_filter_fast_fn(JitClosure* cls, bool* done,
                                 int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto fnv = cls->captures[1]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* fn_cls = reinterpret_cast<JitClosure*>(fnv.data);
  for (;;) {
    int8_t tag;
    int64_t data;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
      *done = true;
      return;
    }
    JitValue v = {tag, data};
    JitOwnedVal vg(v);                            // the pulled +1
    culebra_runtime_value_retain(v.tag, v.data);  // an extra one for the call
    _iter_publish_call_site(cls);
    auto r = _culebra_invoke1(fn_cls, v);
    JitOwnedVal rg(r);
    bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    if (keep) {
      *done = false;
      auto kept = vg.consume();
      *out_tag = kept.tag;
      *out_data = kept.data;
      return;
    }
    // vg releases the rejected element (and the throw edge above)
  }
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_filter(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "filter", "p", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* f = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_filter_fast_fn>(
      {up, f, up_has_next_cell, up_next_cell, _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// take: captures upstream + remaining (Long cell, decremented each step)
//       + cached upstream next closure.
inline void _iter_take_fast_fn(JitClosure* cls, bool* done,
                               int8_t* out_tag, int64_t* out_data) {
  auto* rem_cell = cls->captures[1];
  if (rem_cell->value.data <= 0) {
    *done = true;
    return;
  }
  auto upstream = cls->captures[0]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  int8_t tag;
  int64_t data;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  rem_cell->value.data--;
  *done = false;
  *out_tag = tag;
  *out_data = data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_take(
    int8_t it, int64_t id, int64_t n) {
  JitIterWalk walk(it, id, 0, 0);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* rem = culebra_runtime_cell_new(TAG_LONG, n);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_take_fast_fn>(
      {up, rem, up_has_next_cell, up_next_cell}, /*n_upstreams=*/1);
}

// skip: captures upstream + remaining-to-skip + cached upstream next.
inline void _iter_skip_fast_fn(JitClosure* cls, bool* done,
                               int8_t* out_tag, int64_t* out_data) {
  auto* rem_cell = cls->captures[1];
  auto upstream = cls->captures[0]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  while (rem_cell->value.data > 0) {
    int8_t t;
    int64_t d;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &t, &d)) {
      *done = true;
      return;
    }
    _culebra_value_release_impl(t, d);
    rem_cell->value.data--;
  }
  if (!_iter_advance_raw(up_has_next, up_next, upstream, out_tag, out_data)) {
    *done = true;
    return;
  }
  *done = false;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_skip(
    int8_t it, int64_t id, int64_t n) {
  JitIterWalk walk(it, id, 0, 0);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* rem = culebra_runtime_cell_new(TAG_LONG, n);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_skip_fast_fn>(
      {up, rem, up_has_next_cell, up_next_cell}, /*n_upstreams=*/1);
}

// take_while: captures upstream + predicate + stopped flag + cached upstream
// next.
inline void _iter_take_while_fast_fn(JitClosure* cls, bool* done,
                                     int8_t* out_tag, int64_t* out_data) {
  auto* stopped_cell = cls->captures[2];
  if (stopped_cell->value.data) {
    *done = true;
    return;
  }
  auto upstream = cls->captures[0]->value;
  auto pv = cls->captures[1]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  auto* fn_cls = reinterpret_cast<JitClosure*>(pv.data);
  int8_t tag;
  int64_t data;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  JitValue v = {tag, data};
  JitOwnedVal vg(v);                            // the pulled +1
  culebra_runtime_value_retain(v.tag, v.data);  // an extra one for the call
  _iter_publish_call_site(cls);
  auto r = _culebra_invoke1(fn_cls, v);
  JitOwnedVal rg(r);
  bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
  if (!keep) {
    stopped_cell->value.data = 1;
    *done = true;
    return;  // vg releases the rejected element
  }
  *done = false;
  auto kept = vg.consume();
  *out_tag = kept.tag;
  *out_data = kept.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_take_while(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "take_while", "p", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* p = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto* stopped = culebra_runtime_cell_new(TAG_BOOL, 0);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_take_while_fast_fn>(
      {up, p, stopped, up_has_next_cell, up_next_cell,
       _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// skip_while: captures upstream + predicate + "still skipping" flag + cached
// upstream next. Once the predicate rejects an element, the flag clears and
// every later step forwards blindly without calling the predicate again.
inline void _iter_skip_while_fast_fn(JitClosure* cls, bool* done,
                                     int8_t* out_tag, int64_t* out_data) {
  auto* skipping_cell = cls->captures[2];
  auto upstream = cls->captures[0]->value;
  auto pv = cls->captures[1]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  auto* fn_cls = reinterpret_cast<JitClosure*>(pv.data);
  for (;;) {
    int8_t tag;
    int64_t data;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
      *done = true;
      return;
    }
    JitValue v = {tag, data};
    if (!skipping_cell->value.data) {
      *done = false;
      *out_tag = v.tag;
      *out_data = v.data;
      return;
    }
    JitOwnedVal vg(v);                            // the pulled +1
    culebra_runtime_value_retain(v.tag, v.data);  // an extra one for the call
    _iter_publish_call_site(cls);
    auto r = _culebra_invoke1(fn_cls, v);
    JitOwnedVal rg(r);
    bool skip = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    if (!skip) {
      skipping_cell->value.data = 0;
      *done = false;
      auto kept = vg.consume();
      *out_tag = kept.tag;
      *out_data = kept.data;
      return;
    }
    // vg releases the skipped element (and the throw edge above)
  }
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_skip_while(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "skip_while", "p", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* p = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto* skipping = culebra_runtime_cell_new(TAG_BOOL, 1);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_skip_while_fast_fn>(
      {up, p, skipping, up_has_next_cell, up_next_cell,
       _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// chunks: captures upstream + size + cached upstream next. Each step pulls
// up to `size` values into a fresh Array (the last chunk may be shorter);
// stops once a pull yields nothing.
inline void _iter_chunks_fast_fn(JitClosure* cls, bool* done,
                                 int8_t* out_tag, int64_t* out_data) {
  int64_t size = cls->captures[1]->value.data;
  auto upstream = cls->captures[0]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* out = culebra_runtime_array_new();
  JitOwnedVal out_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)});
  for (int64_t i = 0; i < size; i++) {
    int8_t tag;
    int64_t data;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) break;
    culebra_runtime_array_push(out, tag, data);
  }
  if (out->size == 0) {
    *done = true;
    return;
  }
  *done = false;
  *out_tag = TAG_ARRAY;
  *out_data = out_guard.consume().data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_chunks(
    int8_t it, int64_t id, int64_t n, int64_t line, int64_t col) {
  if (n < 1) {
    throw culebra::CulebraError("ValueError",
                                "chunks() n must be at least 1", line, col);
  }
  JitIterWalk walk(it, id, line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* size = culebra_runtime_cell_new(TAG_LONG, n);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_chunks_fast_fn>(
      {up, size, up_has_next_cell, up_next_cell}, /*n_upstreams=*/1);
}

// windows: captures upstream + size + a buffer Array (holds the current
// window's elements) + cached upstream next. Each step tops the buffer up
// to `size`, copies it out as a fresh Array, then drops the buffer's
// oldest element so the next step slides by one.
inline void _iter_windows_fast_fn(JitClosure* cls, bool* done,
                                  int8_t* out_tag, int64_t* out_data) {
  int64_t size = cls->captures[1]->value.data;
  auto* buf = reinterpret_cast<JitArray*>(cls->captures[2]->value.data);
  auto upstream = cls->captures[0]->value;
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  while (static_cast<int64_t>(buf->size) < size) {
    int8_t tag;
    int64_t data;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
      *done = true;
      return;
    }
    culebra_runtime_array_push(buf, tag, data);  // absorbs the +1
  }
  auto* out = culebra_runtime_array_new();
  JitOwnedVal out_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)});
  for (size_t i = 0; i < buf->size; i++) {
    culebra_runtime_value_retain(buf->items[i].tag, buf->items[i].data);
    culebra_runtime_array_push(out, buf->items[i].tag, buf->items[i].data);
  }
  _culebra_value_release_impl(buf->items[0].tag, buf->items[0].data);
  std::memmove(buf->items, buf->items + 1, (buf->size - 1) * sizeof(JitValue));
  buf->size--;
  *done = false;
  *out_tag = TAG_ARRAY;
  *out_data = out_guard.consume().data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_windows(
    int8_t it, int64_t id, int64_t n, int64_t line, int64_t col) {
  if (n < 1) {
    throw culebra::CulebraError("ValueError",
                                "windows() n must be at least 1", line, col);
  }
  JitIterWalk walk(it, id, line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* size = culebra_runtime_cell_new(TAG_LONG, n);
  auto* buf_cell = culebra_runtime_cell_new(
      TAG_ARRAY, reinterpret_cast<int64_t>(culebra_runtime_array_new()));
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_windows_fast_fn>(
      {up, size, buf_cell, up_has_next_cell, up_next_cell}, /*n_upstreams=*/1);
}

// enumerate: captures upstream + index + cached upstream next.
inline void _iter_enumerate_fast_fn(JitClosure* cls, bool* done,
                                    int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto* idx_cell = cls->captures[1];
  auto* up_has_next = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  int8_t tag;
  int64_t data;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  // Yield `(index, value)` as a Tuple. tuple_push takes ownership of the
  // value's +1 (same as object_set did before), so no extra retain.
  auto* pair = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(pair, TAG_LONG, idx_cell->value.data);
  culebra_runtime_tuple_push(pair, tag, data);
  idx_cell->value.data++;
  *done = false;
  *out_tag = TAG_TUPLE;
  *out_data = reinterpret_cast<int64_t>(pair);
}

// `recv.enumerate()`: lazy `(index, value)` iterator over any iterable. An
// Array is walked too (`arr.enumerate()` streams; it has no eager arm), through
// the receiver door every iterator method shares (JitIterWalk).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_enumerate(
    int8_t it, int64_t id) {
  JitIterWalk walk(it, id, 0, 0);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* idx = culebra_runtime_cell_new(TAG_LONG, 0);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* up_has_next_cell = up_cells.has_next;
  auto* up_next_cell = up_cells.next;
  return _iter_wrap_fast<&_iter_enumerate_fast_fn>(
      {up, idx, up_has_next_cell, up_next_cell}, /*n_upstreams=*/1);
}

// chain: captures iter1 + iter2 + phase + has_next/next pair for each.
inline void _iter_chain_fast_fn(JitClosure* cls, bool* done,
                                int8_t* out_tag, int64_t* out_data) {
  auto* phase_cell = cls->captures[2];
  auto* h1 = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* n1 = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  auto* h2 = reinterpret_cast<JitClosure*>(cls->captures[5]->value.data);
  auto* n2 = reinterpret_cast<JitClosure*>(cls->captures[6]->value.data);
  if (phase_cell->value.data == 0) {
    auto up1 = cls->captures[0]->value;
    if (_iter_advance_raw(h1, n1, up1, out_tag, out_data)) {
      *done = false;
      return;
    }
    phase_cell->value.data = 1;
  }
  auto up2 = cls->captures[1]->value;
  if (_iter_advance_raw(h2, n2, up2, out_tag, out_data)) {
    *done = false;
    return;
  }
  *done = true;
}

inline JitObject* _iter_from_array_obj(int8_t at, int64_t ad);
// Defined further down; the String arm of _iter_coerce_iterable needs them.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_scalars(
    const char* s);
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char*
culebra_runtime_strlike_to_cstr(int8_t tag, int64_t data);

// Coerce any iterable (Array / Object-with-iter / already-iterator) into an
// iterator Object Value. Returns a fresh +1 (caller owns the result).
// Throws `type error at line:col.` on non-iterable input.
// Forward decl: a range value iterates via the same fast iterator as
// _range_iter_new, which is defined further down next to its fast fn.
inline JitObject* _range_iter_new(int64_t start, int64_t end, int64_t step,
                                  bool inclusive, int64_t line, int64_t col);

// Read start/end/step/inclusive off a Range JitObject. An open start or end
// has no defined iteration bound, so an unbounded range is not iterable, and
// a Float endpoint bounds an interval, not a sequence — both checked here
// once so culebra_runtime_range_iter (for-in) and
// _grid_bounds_from_range (grid()) cannot drift on the wording. `step`
// defaults to 1 when absent (older/manually-built range objects); callers
// that need step != 0 enforced check it themselves (_range_iter_new does,
// for the for-in path).
inline culebra::RangeBounds _range_bounds_from_object(JitObject* o,
                                                       int64_t line,
                                                       int64_t col) {
  auto sv = _jit_slot_or_nil(o, "start");
  auto ev = _jit_slot_or_nil(o, "end");
  if (sv.tag == TAG_NIL || ev.tag == TAG_NIL) {
    throw culebra::CulebraError("TypeError", "cannot iterate an unbounded range",
                                line, col);
  }
  for (auto v : {sv, ev}) {
    if (v.tag != TAG_LONG) {
      culebra_runtime_type_error_typed(line, col, "Long",
                                       static_cast<int8_t>(v.tag));
    }
  }
  auto iv = _jit_slot_or_nil(o, "inclusive");
  auto stv = _jit_slot_or_nil(o, "step");
  if (stv.tag != TAG_NIL && stv.tag != TAG_LONG) {
    culebra_runtime_type_error_typed(line, col, "Long",
                                     static_cast<int8_t>(stv.tag));
  }
  int64_t step = stv.tag == TAG_NIL ? 1 : stv.data;
  bool inclusive = iv.tag == TAG_BOOL && iv.data != 0;
  return culebra::RangeBounds{sv.data, ev.data, step, inclusive,
                              /*exhausted=*/false};
}

// Build a bounded iterator over a range value `data`. _range_iter_new
// validates step != 0.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_range_iter(
    int64_t data, int64_t line, int64_t col) {
  auto b = _range_bounds_from_object(reinterpret_cast<JitObject*>(data),
                                     line, col);
  return _range_iter_new(b.cur, b.end, b.step, b.inclusive, line, col);
}

// x <= y, or x < y when `strict`, for two numbers: the Lt/Le ops' own numeric
// arms, which is the same rule `<` answers -- exact on two Longs, and on a
// mixed pair through the door both engines use, so a range agrees with the
// comparison it is written as. False on NaN, as every ordering is.
inline bool _num_before(const JitValue& x, const JitValue& y, bool strict) {
  if (x.tag == TAG_LONG && y.tag == TAG_LONG) {
    return strict ? x.data < y.data : x.data <= y.data;
  }
  const auto xt = static_cast<int8_t>(x.tag), yt = static_cast<int8_t>(y.tag);
  if (xt != yt) {  // one of each: the exact door, the same one `<` asks
    const double c = _culebra_num_cross_cmp(xt, x.data, yt, y.data);
    return strict ? c < 0.0 : c <= 0.0;
  }
  const double xd = _culebra_coerce_num(xt, x.data);
  const double yd = _culebra_coerce_num(yt, y.data);
  return strict ? xd < yd : xd <= yd;
}

// Range#contains: interval membership, `start <= x` and `x < end` (`<=` for
// `..=`), an open end bounding nothing; a range pattern lowers to the same
// comparisons. A stepped range raises before the argument is looked at, and
// an argument that is not a number, or is NaN, lies outside every range (`..`
// included, where no comparison would run to say so).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_range_contains(
    int64_t range_data, int8_t tag, int64_t data, int64_t line, int64_t col) {
  auto* o = reinterpret_cast<JitObject*>(range_data);
  auto stv = _jit_slot_or_nil(o, "step");
  if (stv.tag == TAG_LONG && stv.data != 1) {
    throw culebra::CulebraError(
        "ValueError",
        culebra::format(
            "contains() on a stepped range is not supported (step {})",
            stv.data),
        line, col);
  }
  if (tag != TAG_LONG && tag != TAG_FLOAT) return 0;
  if (tag == TAG_FLOAT && std::isnan(_culebra_float_to_double(data))) return 0;
  JitValue x{tag, data};
  auto sv = _jit_slot_or_nil(o, "start");
  auto ev = _jit_slot_or_nil(o, "end");
  auto iv = _jit_slot_or_nil(o, "inclusive");
  bool inclusive = iv.tag == TAG_BOOL && iv.data != 0;
  // A range is an Object whose bounds the program may have rewritten.
  for (auto b : {sv, ev}) {
    if (b.tag != TAG_NIL && b.tag != TAG_LONG && b.tag != TAG_FLOAT)
      culebra_runtime_type_error_typed(line, col, "Long",
                                       static_cast<int8_t>(b.tag));
  }
  if (sv.tag != TAG_NIL && !_num_before(sv, x, false)) return 0;
  if (ev.tag != TAG_NIL && !_num_before(x, ev, !inclusive)) return 0;
  return 1;
}

// Defined below, next to the other Object walkers.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_object_iter(JitObject* obj, int64_t line, int64_t col);
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_set_iter(JitSet* set);

inline JitValue _iter_coerce_iterable(int8_t t, int64_t d, int64_t line,
                                      int64_t col) {
  if (culebra_runtime_is_range(t, d)) {
    auto* it = culebra_runtime_range_iter(d, line, col);
    return {TAG_OBJECT, reinterpret_cast<int64_t>(it)};
  }
  if (t == TAG_ARRAY || t == TAG_TUPLE) {
    auto* wrapped =
        _iter_from_array_obj(t, d);
    return {TAG_OBJECT, reinterpret_cast<int64_t>(wrapped)};
  }
  // A Set iterates its members, a String its 1-scalar StringViews — both are
  // named in the error below and both work in the interp, so the coercion
  // used by flat_map / flatten / chain / zip has to accept them too.
  if (t == TAG_SET) {
    auto* wrapped = culebra_runtime_set_iter(reinterpret_cast<JitSet*>(d));
    return {TAG_OBJECT, reinterpret_cast<int64_t>(wrapped)};
  }
  if (t == TAG_STRING || t == TAG_STRINGVIEW) {
    auto* walker =
        culebra_runtime_str_scalars(culebra_runtime_strlike_to_cstr(t, d));
    return {TAG_OBJECT, reinterpret_cast<int64_t>(walker)};
  }
  if (t == TAG_OBJECT) {
    // Proto-walking lookup, like every other `iter` resolution in this file: a
    // generator (or class instance) carries `iter` on its class meta, so the
    // instance-slots-only probe this used rejected `gen().zip(xs)` as
    // non-iterable on this backend while the interp accepted it.
    if (auto iv_cls = _lookup_special(t, d, Special::Iter)) {
      culebra_runtime_value_retain(t, d);
      JitBorrowedCallSite site;  // an implicit entry, at the op
      return _jit_invoke(iv_cls, JitValue{t, d}, 0, nullptr);
    }
    // No `iter` of its own: the dict builtin answers, walking (key, value)
    // pairs. Every Object is iterable that way — the interp resolves `iter`
    // the same two-step way here — so an iterator-shaped class instance with
    // no `iter` method is a dict to this coercion, not a non-iterable.
    return {TAG_OBJECT, reinterpret_cast<int64_t>(culebra_runtime_object_iter(
                            reinterpret_cast<JitObject*>(d), line, col))};
  }
  // Match interp's for-in / flat_map coercion wording (throw_type_mismatch),
  // not a JIT-only "target is not iterable".
  culebra::throw_type_mismatch("Array, Tuple, Set, Object, or String",
                               _culebra_tag_name(t), line, col);
}

// A chain/zip receiver's walk, at `+1` for the capture cell.
inline JitValue _iter_receiver_iterator(JitValue walk) {
  culebra_runtime_value_retain(walk.tag, walk.data);
  return walk;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_chain(
    int8_t it1, int64_t id1, int8_t it2, int64_t id2, int64_t line,
    int64_t col) {
  // The ARGUMENT is coerced, which is what lets `chain([1, 2])` take a raw
  // Array. The RECEIVER goes through JitIterWalk like every iterator
  // method's: an iterator Object is driven through the protocol itself —
  // asking it for an `iter()` instead would walk something else entirely when
  // it defines both. Each upstream reaches the cell at +1. The argument is
  // coerced before the receiver's +1 is taken: a non-iterable argument
  // raises, and a +1 taken ahead of it would be left behind by the unwind.
  JitIterWalk w1(it1, id1, line, col);
  auto iv2 = _iter_coerce_iterable(it2, id2, line, col);
  auto iv1 = _iter_receiver_iterator(w1.v);
  auto* u1 = culebra_runtime_cell_new(iv1.tag, iv1.data);
  auto* u2 = culebra_runtime_cell_new(iv2.tag, iv2.data);
  auto* phase = culebra_runtime_cell_new(TAG_LONG, 0);
  auto c1 = _iter_cache_closure_cells(iv1);
  auto c2 = _iter_cache_closure_cells(iv2);
  return _iter_wrap_fast<&_iter_chain_fast_fn>(
      {u1, u2, phase, c1.has_next, c1.next, c2.has_next, c2.next}, /*n_upstreams=*/2);
}

// zip: captures iter1 + iter2 + has_next/next pair for each.
inline void _iter_zip_fast_fn(JitClosure* cls, bool* done,
                              int8_t* out_tag, int64_t* out_data) {
  auto up1 = cls->captures[0]->value;
  auto up2 = cls->captures[1]->value;
  auto* h1 = reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* n1 = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* h2 = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  auto* n2 = reinterpret_cast<JitClosure*>(cls->captures[5]->value.data);
  int8_t t1, t2;
  int64_t d1, d2;
  if (!_iter_advance_raw(h1, n1, up1, &t1, &d1)) {
    *done = true;
    return;
  }
  if (!_iter_advance_raw(h2, n2, up2, &t2, &d2)) {
    _culebra_value_release_impl(t1, d1);
    *done = true;
    return;
  }
  auto* pair = culebra_runtime_object_new();
  culebra_runtime_object_set(pair, "first", false, t1, d1, 0, 0);
  culebra_runtime_object_set(pair, "second", false, t2, d2, 0, 0);
  *done = false;
  *out_tag = TAG_OBJECT;
  *out_data = reinterpret_cast<int64_t>(pair);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_zip(
    int8_t it1, int64_t id1, int8_t it2, int64_t id2, int64_t line,
    int64_t col) {
  JitIterWalk w1(it1, id1, line, col);  // see iter_chain, for the order
  auto iv2 = _iter_coerce_iterable(it2, id2, line, col);
  auto iv1 = _iter_receiver_iterator(w1.v);
  auto* u1 = culebra_runtime_cell_new(iv1.tag, iv1.data);
  auto* u2 = culebra_runtime_cell_new(iv2.tag, iv2.data);
  auto c1 = _iter_cache_closure_cells(iv1);
  auto c2 = _iter_cache_closure_cells(iv2);
  return _iter_wrap_fast<&_iter_zip_fast_fn>(
      {u1, u2, c1.has_next, c1.next, c2.has_next, c2.next}, /*n_upstreams=*/2);
}

// --- String iterator wrappers --------------------------------------------
// String.code_points() and .graphemes() are implemented as iterator
// factories that wrap the underlying UTF-8 buffer. Each walks the
// String lazily — one decode per next() step — mirroring the interp
// behaviour in `string_builtins()`.

// One step of a code point walk: the scalar at the offset `cls` has reached
// (culebra::utf8_scalar_at, so an invalid byte is one U+FFFD), with that
// offset in `at`; false at the end.
inline bool _iter_code_point_step(JitClosure* cls, char32_t& cp,
                                  int64_t& at) {
  auto off_cell = cls->captures[1];
  const char* s = reinterpret_cast<const char*>(cls->captures[0]->value.data);
  int64_t len = cls->captures[2]->value.data;
  at = off_cell->value.data;
  if (at >= len) return false;
  size_t bytes;
  cp = culebra::utf8_scalar_at(std::string_view(s, static_cast<size_t>(len)),
                               static_cast<size_t>(at), bytes);
  off_cell->value.data = at + static_cast<int64_t>(bytes);
  return true;
}

inline void _iter_code_points_fast_fn(JitClosure* cls, bool* done,
                                      int8_t* out_tag, int64_t* out_data) {
  char32_t cp;
  int64_t at;
  *done = !_iter_code_point_step(cls, cp, at);
  if (*done) return;
  *out_tag = TAG_LONG;
  *out_data = static_cast<int64_t>(cp);
}

// code_point_indices: `(byte offset, code point)` per step, Rust's
// char_indices. The offset is the one `slice` and `index_of` count in.
inline void _iter_code_point_indices_fast_fn(JitClosure* cls, bool* done,
                                             int8_t* out_tag,
                                             int64_t* out_data) {
  char32_t cp;
  int64_t at;
  *done = !_iter_code_point_step(cls, cp, at);
  if (*done) return;
  auto* pair = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(pair, TAG_LONG, at);
  culebra_runtime_tuple_push(pair, TAG_LONG, static_cast<int64_t>(cp));
  *out_tag = TAG_TUPLE;
  *out_data = reinterpret_cast<int64_t>(pair);
}

// The captures a walk over a String's bytes steps through: [buffer, offset,
// length].
// The buffer is a TAG_STRING cell (not TAG_LONG) so the tracing collector
// roots it for the iterator's whole lifetime — each step reads `s + off`, so
// a traced-only String must not be swept while the iterator is live. (A
// literal / interned base is untracked: the extra root is a harmless no-op.)
// Lifetime is documented in §16.
extern "C++" template <JitIterFastFn FastFn>
inline JitObject* _iter_str_walk(const char* s) {
  auto* buf_cell = culebra_runtime_cell_new(
      TAG_STRING, reinterpret_cast<int64_t>(s));
  auto* off_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* len_cell = culebra_runtime_cell_new(
      TAG_LONG, static_cast<int64_t>(_str_len(s)));
  return _iter_wrap_source<FastFn>({buf_cell, off_cell, len_cell});
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_code_points(
    const char* s) {
  return _iter_str_walk<&_iter_code_points_fast_fn>(s);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_str_code_point_indices(const char* s) {
  return _iter_str_walk<&_iter_code_point_indices_fast_fn>(s);
}

// String.bytes(): yields the receiver's raw UTF-8 bytes as Long (0-255), one
// byte per step — no decoding, unlike code_points. Mirrors the interp's
// `bytes` entry in string_builtins().
inline void _iter_bytes_fast_fn(JitClosure* cls, bool* done,
                                 int8_t* out_tag, int64_t* out_data) {
  auto buf_cell = cls->captures[0];
  auto off_cell = cls->captures[1];
  auto len_cell = cls->captures[2];
  const char* s = reinterpret_cast<const char*>(buf_cell->value.data);
  int64_t off = off_cell->value.data;
  int64_t len = len_cell->value.data;
  if (off >= len) {
    *done = true;
    return;
  }
  off_cell->value.data = off + 1;
  *done = false;
  *out_tag = TAG_LONG;
  *out_data = static_cast<unsigned char>(s[off]);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_bytes(
    const char* s) {
  return _iter_str_walk<&_iter_bytes_fast_fn>(s);
}

// Like code_points, but yields each scalar as a 1-scalar StringView into
// the source buffer — matches interp's `s.iter()` (type StringView, zero
// copy). Invalid bytes yield as one-byte views (docs §17.1).
inline void _iter_str_scalars_fast_fn(JitClosure* cls, bool* done,
                                      int8_t* out_tag, int64_t* out_data) {
  auto buf_cell = cls->captures[0];
  auto off_cell = cls->captures[1];
  auto len_cell = cls->captures[2];
  const char* s = reinterpret_cast<const char*>(buf_cell->value.data);
  int64_t off = off_cell->value.data;
  int64_t len = len_cell->value.data;
  if (off >= len) {
    *done = true;
    return;
  }
  size_t bytes = culebra::utf8_scalar_len(std::string_view(s, len), off);
  auto* v = _culebra_heap_view(s + off, bytes, s);
  off_cell->value.data = off + static_cast<int64_t>(bytes);
  *done = false;
  *out_tag = TAG_STRINGVIEW;
  *out_data = reinterpret_cast<int64_t>(v);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_scalars(
    const char* s) {
  return _iter_str_walk<&_iter_str_scalars_fast_fn>(s);
}

// `for c in s` yields a StringView over the scalar at [off, off+len) of the
// source buffer (matches interp). The view borrows `s` (§16 lifetime).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitStringView* culebra_runtime_str_scalar_view(
    const char* s, int64_t off, int64_t len) {
  return _culebra_heap_view(s + off, static_cast<uint64_t>(len), s);
}

// graphemes: lazy walk yielding Extended Grapheme Cluster boundaries (UAX
// #29) as zero-copy StringViews — one user-perceived character per step.
// Streaming `graphemes` (the shape string_builtins
// `"graphemes"sv`): decode just enough of the source into a rolling window
// of codepoints to confirm the next cluster boundary, so `.take(n)` on a
// multi-MB string only touches the prefix it consumes.
//
// The window buffer is a traced-only String (TAG_STRING, GC-tracked, no
// manual free — see the traced-only-strings barrier work) reinterpreted as
// a char32_t[]. Growing it allocates a fresh buffer via `_str_alloc` and
// leaves the old one for the collector, the same mechanism transient String
// allocations already use; this sidesteps the "no cell tag owns delete of a
// non-trivial C++ type" limitation that kept the original implementation
// eager.
inline constexpr int64_t kGraphemeWindowExtendChunk = 16;

// Grow/refill the window so it holds at least `target` codepoints (or the
// source is exhausted), decoding further UTF-8 scalars from `s` as needed.
inline void _grapheme_window_extend(const char* s, int64_t src_len,
                                    JitCell* src_off_cell,
                                    JitCell* win_cap_cell,
                                    JitCell* win_buf_cell,
                                    JitCell* win_count_cell, int64_t target) {
  int64_t count = win_count_cell->value.data;
  int64_t cap = win_cap_cell->value.data;
  auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
  int64_t src_off = src_off_cell->value.data;
  while (count < target && src_off < src_len) {
    if (count >= cap) {
      int64_t new_cap = cap == 0 ? kGraphemeWindowExtendChunk : cap * 2;
      char* new_buf = _str_alloc(static_cast<uint64_t>(new_cap) *
                                 sizeof(char32_t));
      if (count > 0) {
        std::memcpy(new_buf, win, static_cast<size_t>(count) * sizeof(char32_t));
      }
      win = reinterpret_cast<char32_t*>(new_buf);
      win_buf_cell->value = JitValue{TAG_STRING, reinterpret_cast<int64_t>(new_buf)};
      cap = new_cap;
      win_cap_cell->value.data = cap;
    }
    size_t bytes;
    win[count] = culebra::utf8_scalar_at(
        std::string_view(s, static_cast<size_t>(src_len)),
        static_cast<size_t>(src_off), bytes);
    count++;
    src_off += static_cast<int64_t>(bytes);
  }
  win_count_cell->value.data = count;
  src_off_cell->value.data = src_off;
}

inline void _iter_graphemes_fast_fn(JitClosure* cls, bool* done,
                                    int8_t* out_tag, int64_t* out_data) {
  auto* buf_cell = cls->captures[0];
  auto* src_len_cell = cls->captures[1];
  auto* src_off_cell = cls->captures[2];
  auto* win_start_cell = cls->captures[3];
  auto* win_count_cell = cls->captures[4];
  auto* win_cap_cell = cls->captures[5];
  auto* win_buf_cell = cls->captures[6];

  const char* s = reinterpret_cast<const char*>(buf_cell->value.data);
  int64_t src_len = src_len_cell->value.data;

  _grapheme_window_extend(s, src_len, src_off_cell, win_cap_cell, win_buf_cell,
                          win_count_cell, win_count_cell->value.data + 1);
  if (win_count_cell->value.data == 0) {
    *done = true;
    return;
  }

  // Grow the window until `grapheme_length` returns strictly less than the
  // available codepoints (a boundary is confirmed inside the buffer) or the
  // source is exhausted — without lookahead a `len == avail` return could
  // still be truncated by a continuation codepoint (matches the interp).
  int64_t cluster_len;
  for (;;) {
    int64_t avail = win_count_cell->value.data;
    auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
    size_t len = unicode::grapheme_length(win, static_cast<size_t>(avail));
    if (len == 0) len = 1;
    cluster_len = static_cast<int64_t>(len);
    if (cluster_len < avail || src_off_cell->value.data >= src_len) break;
    _grapheme_window_extend(s, src_len, src_off_cell, win_cap_cell,
                            win_buf_cell, win_count_cell,
                            avail + kGraphemeWindowExtendChunk);
  }

  // Re-walk the confirmed cluster's codepoints from the window's start byte
  // offset to find its byte span in the ORIGINAL buffer, so it can be
  // yielded as a zero-copy StringView (matches interp — type StringView).
  // Cheap: cluster_len is almost always 1, rarely more than a handful for
  // ZWJ / regional-indicator sequences.
  std::string_view src(s, static_cast<size_t>(src_len));
  int64_t byte_off = win_start_cell->value.data;
  for (int64_t i = 0; i < cluster_len; i++) {
    byte_off += culebra::utf8_scalar_len(src, byte_off);
  }

  auto* v = _culebra_heap_view(s + win_start_cell->value.data,
                               byte_off - win_start_cell->value.data, s);

  // Drop the consumed cluster_len codepoints from the front of the window.
  auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
  int64_t remaining = win_count_cell->value.data - cluster_len;
  if (remaining > 0) {
    std::memmove(win, win + cluster_len,
                 static_cast<size_t>(remaining) * sizeof(char32_t));
  }
  win_count_cell->value.data = remaining;
  win_start_cell->value.data = byte_off;

  *done = false;
  *out_tag = TAG_STRINGVIEW;
  *out_data = reinterpret_cast<int64_t>(v);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_graphemes(
    const char* s) {
  // buf_cell roots the source for the iterator's lifetime, same reasoning as
  // code_points/bytes/scalars above. win_buf_cell holds the rolling
  // codepoint window as a traced-only String (grown via _str_alloc, no
  // leak); win_cap_cell==0 / win_buf_cell.data==0 means "not yet allocated".
  auto* buf_cell = culebra_runtime_cell_new(
      TAG_STRING, reinterpret_cast<int64_t>(s));
  auto* src_len_cell = culebra_runtime_cell_new(
      TAG_LONG, static_cast<int64_t>(_str_len(s)));
  auto* src_off_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_start_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_count_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_cap_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_buf_cell = culebra_runtime_cell_new(TAG_STRING, 0);
  return _iter_wrap_source<&_iter_graphemes_fast_fn>(
      {buf_cell, src_len_cell, src_off_cell, win_start_cell, win_count_cell,
       win_cap_cell, win_buf_cell});
}

// words: lazy walk yielding UAX #29 word boundary segments as `(text,
// is_word)` tuples. Every run between two word boundaries is its own
// segment — including whitespace/punctuation runs — so `is_word` flags
// whether the segment holds actual word content (at least one alphabetic
// or numeric scalar), the same heuristic Rust's `unicode_words()` and JS's
// `Intl.Segmenter` `isWordLike` use. Streaming shape mirrors `graphemes`
// above — see its comment for the windowing rationale; `_grapheme_window_
// extend` is boundary-agnostic so it is reused as-is.
inline void _iter_words_fast_fn(JitClosure* cls, bool* done,
                                int8_t* out_tag, int64_t* out_data) {
  auto* buf_cell = cls->captures[0];
  auto* src_len_cell = cls->captures[1];
  auto* src_off_cell = cls->captures[2];
  auto* win_start_cell = cls->captures[3];
  auto* win_count_cell = cls->captures[4];
  auto* win_cap_cell = cls->captures[5];
  auto* win_buf_cell = cls->captures[6];

  const char* s = reinterpret_cast<const char*>(buf_cell->value.data);
  int64_t src_len = src_len_cell->value.data;

  _grapheme_window_extend(s, src_len, src_off_cell, win_cap_cell, win_buf_cell,
                          win_count_cell, win_count_cell->value.data + 1);
  if (win_count_cell->value.data == 0) {
    *done = true;
    return;
  }

  int64_t seg_len;
  for (;;) {
    int64_t avail = win_count_cell->value.data;
    auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
    size_t len = unicode::word_length(win, static_cast<size_t>(avail));
    if (len == 0) len = 1;
    seg_len = static_cast<int64_t>(len);
    if (seg_len < avail || src_off_cell->value.data >= src_len) break;
    _grapheme_window_extend(s, src_len, src_off_cell, win_cap_cell,
                            win_buf_cell, win_count_cell,
                            avail + kGraphemeWindowExtendChunk);
  }

  auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
  bool is_word = false;
  for (int64_t i = 0; i < seg_len; i++) {
    if (unicode::is_alphabetic(win[i]) || unicode::is_number(win[i])) {
      is_word = true;
      break;
    }
  }

  std::string_view src(s, static_cast<size_t>(src_len));
  int64_t byte_off = win_start_cell->value.data;
  for (int64_t i = 0; i < seg_len; i++) {
    byte_off += culebra::utf8_scalar_len(src, byte_off);
  }

  auto* v = _culebra_heap_view(s + win_start_cell->value.data,
                               byte_off - win_start_cell->value.data, s);

  int64_t remaining = win_count_cell->value.data - seg_len;
  if (remaining > 0) {
    std::memmove(win, win + seg_len,
                 static_cast<size_t>(remaining) * sizeof(char32_t));
  }
  win_count_cell->value.data = remaining;
  win_start_cell->value.data = byte_off;

  // tuple_push takes ownership of the value's +1 (same as enumerate above).
  auto* pair = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(pair, TAG_STRINGVIEW, reinterpret_cast<int64_t>(v));
  culebra_runtime_tuple_push(pair, TAG_BOOL, is_word ? 1 : 0);

  *done = false;
  *out_tag = TAG_TUPLE;
  *out_data = reinterpret_cast<int64_t>(pair);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_words(
    const char* s) {
  auto* buf_cell = culebra_runtime_cell_new(
      TAG_STRING, reinterpret_cast<int64_t>(s));
  auto* src_len_cell = culebra_runtime_cell_new(
      TAG_LONG, static_cast<int64_t>(_str_len(s)));
  auto* src_off_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_start_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_count_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_cap_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_buf_cell = culebra_runtime_cell_new(TAG_STRING, 0);
  return _iter_wrap_source<&_iter_words_fast_fn>(
      {buf_cell, src_len_cell, src_off_cell, win_start_cell, win_count_cell,
       win_cap_cell, win_buf_cell});
}

// sentences: lazy walk yielding UAX #29 sentence boundary segments as
// zero-copy StringViews — one sentence per step, trailing whitespace stays
// attached to the sentence before it. Identical shape to `graphemes`
// above, just a different boundary predicate.
inline void _iter_sentences_fast_fn(JitClosure* cls, bool* done,
                                    int8_t* out_tag, int64_t* out_data) {
  auto* buf_cell = cls->captures[0];
  auto* src_len_cell = cls->captures[1];
  auto* src_off_cell = cls->captures[2];
  auto* win_start_cell = cls->captures[3];
  auto* win_count_cell = cls->captures[4];
  auto* win_cap_cell = cls->captures[5];
  auto* win_buf_cell = cls->captures[6];

  const char* s = reinterpret_cast<const char*>(buf_cell->value.data);
  int64_t src_len = src_len_cell->value.data;

  _grapheme_window_extend(s, src_len, src_off_cell, win_cap_cell, win_buf_cell,
                          win_count_cell, win_count_cell->value.data + 1);
  if (win_count_cell->value.data == 0) {
    *done = true;
    return;
  }

  int64_t seg_len;
  for (;;) {
    int64_t avail = win_count_cell->value.data;
    auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
    size_t len = unicode::sentence_length(win, static_cast<size_t>(avail));
    if (len == 0) len = 1;
    seg_len = static_cast<int64_t>(len);
    if (seg_len < avail || src_off_cell->value.data >= src_len) break;
    _grapheme_window_extend(s, src_len, src_off_cell, win_cap_cell,
                            win_buf_cell, win_count_cell,
                            avail + kGraphemeWindowExtendChunk);
  }

  std::string_view src(s, static_cast<size_t>(src_len));
  int64_t byte_off = win_start_cell->value.data;
  for (int64_t i = 0; i < seg_len; i++) {
    byte_off += culebra::utf8_scalar_len(src, byte_off);
  }

  auto* v = _culebra_heap_view(s + win_start_cell->value.data,
                               byte_off - win_start_cell->value.data, s);

  auto* win = reinterpret_cast<char32_t*>(win_buf_cell->value.data);
  int64_t remaining = win_count_cell->value.data - seg_len;
  if (remaining > 0) {
    std::memmove(win, win + seg_len,
                 static_cast<size_t>(remaining) * sizeof(char32_t));
  }
  win_count_cell->value.data = remaining;
  win_start_cell->value.data = byte_off;

  *done = false;
  *out_tag = TAG_STRINGVIEW;
  *out_data = reinterpret_cast<int64_t>(v);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_str_sentences(
    const char* s) {
  auto* buf_cell = culebra_runtime_cell_new(
      TAG_STRING, reinterpret_cast<int64_t>(s));
  auto* src_len_cell = culebra_runtime_cell_new(
      TAG_LONG, static_cast<int64_t>(_str_len(s)));
  auto* src_off_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_start_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_count_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_cap_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* win_buf_cell = culebra_runtime_cell_new(TAG_STRING, 0);
  return _iter_wrap_source<&_iter_sentences_fast_fn>(
      {buf_cell, src_len_cell, src_off_cell, win_start_cell, win_count_cell,
       win_cap_cell, win_buf_cell});
}

// Wrap a JitArray as a one-shot iterator Object. Used to drive
// flat_map callbacks that return Arrays.
inline void _iter_from_array_fast_fn(JitClosure* cls, bool* done,
                                     int8_t* out_tag, int64_t* out_data) {
  auto arr_cell = cls->captures[0];
  auto idx_cell = cls->captures[1];
  auto* arr = reinterpret_cast<JitArray*>(arr_cell->value.data);
  int64_t idx = idx_cell->value.data;
  if (static_cast<size_t>(idx) >= arr->size) {
    *done = true;
    return;
  }
  auto v = arr->items[idx];
  culebra_runtime_value_retain(v.tag, v.data);
  idx_cell->value.data = idx + 1;
  *done = false;
  *out_tag = v.tag;
  *out_data = v.data;
}

inline JitObject* _iter_from_array_obj(int8_t at, int64_t ad) {
  culebra_runtime_value_retain(at, ad);
  auto* arr_cell = culebra_runtime_cell_new(at, ad);
  auto* idx_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  return _iter_wrap_source<&_iter_from_array_fast_fn>({arr_cell, idx_cell});
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_array_iter(
    JitArray* arr) {
  return _iter_from_array_obj(TAG_ARRAY, reinterpret_cast<int64_t>(arr));
}

// `set.iter()`: the members are snapshotted into an Array the walker owns.
// array_iter takes its own +1, so the snapshot's fresh one is released here
// and the copy lives exactly as long as the iterator. The one owner of that
// pairing — every `.iter()` consumer (executor, lowering, the iterable
// coercion) calls this rather than spelling the release itself.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_set_iter(
    JitSet* set) {
  auto* members = culebra_runtime_set_to_array(set);
  auto* it = culebra_runtime_array_iter(members);
  culebra_runtime_value_release(TAG_ARRAY, reinterpret_cast<int64_t>(members));
  return it;
}



// `obj.iter()` dispatcher used by JIT — prefers a user-defined `iter`
// method (so an Object that already exposes the Iterator protocol
// returns itself / its underlying state) and only falls back to the
// key iterator from `ObjectValue::builtins()` for plain literals
// without a user iter. Mirrors interp's `_get_iterator`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_object_iter_dispatch(JitObject* obj);

// JitKeySnapshot (rt_value.inc.h). An Object holding non-String keys lists
// them all in key_order, so its keys and their hashes are read off the same
// entries in one pass; any other Object's keys are culebra_runtime_object_keys'.
inline JitKeySnapshot JitKeySnapshot::take(JitObject* obj) {
  _jit_require_own_entries(obj);
  if (!obj->non_string_props || obj->non_string_props->empty())
    return {culebra_runtime_object_keys(obj), {TAG_NIL, 0}};
  auto n = static_cast<int64_t>(obj->key_order->size());
  auto* keys = culebra_runtime_array_new_reserved(n);
  auto* hashes = culebra_runtime_array_new_reserved(n);
  for (const auto& k : *obj->key_order) {
    culebra_runtime_value_retain(k.value().tag, k.value().data);
    culebra_runtime_array_push(keys, k.value().tag, k.value().data);
    culebra_runtime_array_push(hashes, TAG_LONG, static_cast<int64_t>(k.hash()));
  }
  return {keys, {TAG_ARRAY, reinterpret_cast<int64_t>(hashes)}};
}

// A String key is looked up by name; any other by the hash it was stored
// under, so `hashes` is read only for those (and is nil when there are none).
inline bool JitKeySnapshot::value(JitObject* obj, JitArray* keys,
                                  JitValue hashes, size_t i, int8_t* out_tag,
                                  int64_t* out_data) {
  auto key = keys->items[i];
  // The slot the key was listed from, not `obj[key]`: a subscript is another
  // question for some receivers (a Regex match answers it with a capture).
  if (key.tag == TAG_STRING)
    return _jit_named_slot(obj, _culebra_str_view(key.tag, key.data), out_tag,
                           out_data);
  auto* hs = reinterpret_cast<JitArray*>(hashes.data);
  auto* entry = _jit_sidecar_at(
      obj, JitHashedKey::restore(key, static_cast<size_t>(hs->items[i].data)));
  if (!entry) return false;
  *out_tag = entry->second.value.tag;
  *out_data = entry->second.value.data;
  culebra_runtime_value_retain(*out_tag, *out_data);
  return true;
}

// The step the Object iterators share: past the keys removed since the
// snapshot to the next live entry — its key (borrowed from the snapshot) and
// its value (+1) — or false at the end. No structural-mutation guard: keys
// added during iteration are not in the snapshot (not visited), keys removed
// are skipped, and the value is read live. Captures: the object, the keys,
// the index, and — only when some key is not a String — the hashes.
inline bool _jit_obj_snapshot_next(JitClosure* cls, JitValue* key,
                                   int8_t* out_tag, int64_t* out_data) {
  auto* obj = reinterpret_cast<JitObject*>(cls->captures[0]->value.data);
  auto* arr = reinterpret_cast<JitArray*>(cls->captures[1]->value.data);
  auto idx_cell = cls->captures[2];
  while (static_cast<size_t>(idx_cell->value.data) < arr->size) {
    size_t i = static_cast<size_t>(idx_cell->value.data++);
    JitValue hashes = arr->items[i].tag == TAG_STRING ? JitValue{TAG_NIL, 0}
                                                      : cls->captures[3]->value;
    if (JitKeySnapshot::value(obj, arr, hashes, i, out_tag, out_data)) {
      *key = arr->items[i];
      return true;
    }
  }
  return false;
}

}  // extern "C" (close briefly for the template below)

// An Object iterator stepping through `obj`'s key snapshot with `FastFn`.
template <JitIterFastFn FastFn>
inline JitObject* _jit_obj_snapshot_iter(JitObject* obj) {
  auto snap = JitKeySnapshot::take(obj);
  culebra_runtime_value_retain(TAG_OBJECT, reinterpret_cast<int64_t>(obj));
  auto* obj_cell = culebra_runtime_cell_new(
      TAG_OBJECT, reinterpret_cast<int64_t>(obj));
  auto* arr_cell = culebra_runtime_cell_new(
      TAG_ARRAY, reinterpret_cast<int64_t>(snap.keys));
  auto* idx_cell = culebra_runtime_cell_new(TAG_LONG, 0);
  if (snap.hashes.tag == TAG_NIL)
    return _iter_wrap_source<FastFn>({obj_cell, arr_cell, idx_cell});
  // A non-String key is found again by its `eq`, the program's code.
  return _iter_wrap_fast<FastFn>(
      {obj_cell, arr_cell, idx_cell,
       culebra_runtime_cell_new(snap.hashes.tag, snap.hashes.data)});
}

extern "C" {

// Object for-in / .iter() fast fn — yields `(key, value)` tuples. The key
// gets a fresh +1 for the tuple (the snapshot array keeps its own).
inline void _iter_from_object_pairs_fast_fn(JitClosure* cls, bool* done,
                                            int8_t* out_tag, int64_t* out_data) {
  JitValue key;
  int8_t vt;
  int64_t vd;
  *done = !_jit_obj_snapshot_next(cls, &key, &vt, &vd);
  if (*done) return;
  culebra_runtime_value_retain(key.tag, key.data);
  auto* pair = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(pair, key.tag, key.data);
  culebra_runtime_tuple_push(pair, vt, vd);
  *out_tag = TAG_TUPLE;
  *out_data = reinterpret_cast<int64_t>(pair);
}

// Object.iter(): yield `(key, value)` pairs in insertion order (Ruby-style
// entries view). Mutating the object in the loop body is safe (adds not
// visited, removes skipped, value read live). (line, col) is where the walk
// was asked for: a handle has no entries to walk, and says so there.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_object_iter(
    JitObject* obj, int64_t line, int64_t col) {
  return _jit_at_pos(line, col, [&] {
    return _jit_obj_snapshot_iter<&_iter_from_object_pairs_fast_fn>(obj);
  });
}

// Object.values() fast fn — the value-only view of the pairs iterator.
inline void _iter_from_object_values_fast_fn(JitClosure* cls, bool* done,
                                             int8_t* out_tag, int64_t* out_data) {
  JitValue key;
  *done = !_jit_obj_snapshot_next(cls, &key, out_tag, out_data);
}

// Object.values(): lazy iterator over values in insertion order, read live
// over the same key snapshot as the pairs iterator.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_object_values(
    JitObject* obj) {
  return _jit_obj_snapshot_iter<&_iter_from_object_values_fast_fn>(obj);
}

// Dispatch helper: prefer the user `iter` method when present so an
// Object that already implements Iterator returns the right iterator
// (range/map/etc. wrapped iterators put `iter` on the instance; class
// instances put it on the proto or inherit a trait default —
// `_lookup_special` covers all three), and
// fall back to the key iterator for plain `{...}` literals via
// `ObjectValue::builtins()`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_object_iter_dispatch(JitObject* obj) {
  if (auto cls = _lookup_special(
          TAG_OBJECT, reinterpret_cast<int64_t>(obj), Special::Iter)) {
    auto self = JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(obj)};
    // `self` is borrowed: _culebra_invoke_method0 mints the callee's own +1, so
    // a throw from the user iter() body leaves this object's refcount alone.
    auto r = _culebra_invoke_method0(cls, self);
    // The user iter() returns an Object (+1) — caller takes that retain.
    return reinterpret_cast<JitObject*>(r.data);
  }
  return culebra_runtime_object_iter(obj, 0, 0);  // the method call's site
}

}  // extern "C" (close briefly for the flatten step)

// The six cells flat_map and flatten both walk. Both lay them out at captures
// 0-5, so one unpacker serves both; what follows differs (flat_map's callback,
// then each one's packed position cell).
struct _IterFlattenCells {
  JitCell* upstream;
  JitCell* inner;
  JitClosure* up_has_next;
  JitClosure* up_next;
  JitCell* inner_has_next;
  JitCell* inner_next;
};

inline _IterFlattenCells _iter_flatten_cells(JitClosure* cls) {
  return {cls->captures[0],
          cls->captures[1],
          reinterpret_cast<JitClosure*>(cls->captures[2]->value.data),
          reinterpret_cast<JitClosure*>(cls->captures[3]->value.data),
          cls->captures[4],
          cls->captures[5]};
}

// The step both flat_map and flatten run: drain the inner iterator if one is
// live, and when it ends, pull the next upstream element and open the inner
// iterator it stands for. `to_inner` is what "stands for" means — flatten
// coerces the element itself, flat_map coerces what its callback returns. It
// consumes the element's +1 and returns the inner iterable's.
template <typename ToInner>
inline void _iter_flatten_step(const _IterFlattenCells& c, bool* done,
                               int8_t* out_tag, int64_t* out_data,
                               ToInner&& to_inner) {
  for (;;) {
    auto inner_v = c.inner->value;
    if (inner_v.tag == TAG_OBJECT && inner_v.data != 0) {
      auto* inner_has_next =
          reinterpret_cast<JitClosure*>(c.inner_has_next->value.data);
      auto* inner_next =
          reinterpret_cast<JitClosure*>(c.inner_next->value.data);
      if (_iter_advance_raw(inner_has_next, inner_next, inner_v,
                            out_tag, out_data)) {
        *done = false;
        return;
      }
      _culebra_value_release_impl(inner_v.tag, inner_v.data);
      c.inner->value = {0, 0};
      _jit_replace_value(c.inner_has_next->value, TAG_NIL, 0);
      _jit_replace_value(c.inner_next->value, TAG_NIL, 0);
    }
    int8_t tag;
    int64_t data;
    if (!_iter_advance_raw(c.up_has_next, c.up_next, c.upstream->value, &tag,
                           &data)) {
      *done = true;
      return;
    }
    auto iv = to_inner(tag, data);
    c.inner->value = iv;
    _iter_replace_closure(c.inner_has_next, _iter_has_next_closure(iv));
    _iter_replace_closure(c.inner_next, _iter_next_closure(iv));
  }
}

extern "C" {

// flat_map captures: the six shared cells (see _IterFlattenCells), then fn,
// then a packed (line << 32 | col) cell for error reporting when the callback
// yields a non-iterable. The inner has_next/next pair is refreshed per element,
// as fn() returns a new iterable each time.
inline void _iter_flat_map_fast_fn(JitClosure* cls, bool* done,
                                   int8_t* out_tag, int64_t* out_data) {
  auto* fn_cls = reinterpret_cast<JitClosure*>(cls->captures[6]->value.data);
  auto [line, col] = _iter_unpack_pos(cls->captures[7]);
  _iter_flatten_step(
      _iter_flatten_cells(cls), done, out_tag, out_data,
      [&](int8_t tag, int64_t data) {
        culebra_runtime_set_call_site(line, col);
        // invoke1 consumes the pulled value's +1 (the callee frame takes
        // ownership on entry, per the calling convention) — do NOT release it
        // again here. An identity callback `fn(xs){xs}` returns that same heap
        // object, so a spurious release double-frees it; integer elements hid
        // the bug because releasing a Long is a no-op, and the
        // dispatch_arr_iter receiver leak masked it further by keeping the
        // heap alive.
        auto mapped = _culebra_invoke1(fn_cls, {tag, data});
        auto iv = _iter_coerce_iterable(mapped.tag, mapped.data, line, col);
        _culebra_value_release_impl(mapped.tag, mapped.data);
        return iv;
      });
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_flat_map(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line,
    int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "flat_map", "f", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* f = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto* inner = culebra_runtime_cell_new(TAG_NIL, 0);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* inner_has_next = culebra_runtime_cell_new(TAG_NIL, 0);
  auto* inner_next = culebra_runtime_cell_new(TAG_NIL, 0);
  return _iter_wrap_fast<&_iter_flat_map_fast_fn>(
      {up, inner, up_cells.has_next, up_cells.next, inner_has_next, inner_next,
       f, _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// flatten: flat_map's shape without the callback — the upstream element IS the
// inner iterable. The six shared cells, then the packed line|col.
inline void _iter_flatten_fast_fn(JitClosure* cls, bool* done,
                                  int8_t* out_tag, int64_t* out_data) {
  auto [line, col] = _iter_unpack_pos(cls->captures[6]);
  _iter_flatten_step(_iter_flatten_cells(cls), done, out_tag, out_data,
                     [&](int8_t tag, int64_t data) {
                       auto iv = _iter_coerce_iterable(tag, data, line, col);
                       _culebra_value_release_impl(tag, data);
                       return iv;
                     });
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_flatten(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* inner = culebra_runtime_cell_new(TAG_NIL, 0);
  auto up_cells = _iter_cache_closure_cells(up->value);
  auto* inner_has_next = culebra_runtime_cell_new(TAG_NIL, 0);
  auto* inner_next = culebra_runtime_cell_new(TAG_NIL, 0);
  return _iter_wrap_fast<&_iter_flatten_fast_fn>(
      {up, inner, up_cells.has_next, up_cells.next, inner_has_next, inner_next,
       _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// scan: threads an accumulator cell, yielding f(acc, x) each step. The cell
// owns the running value, so each update releases the previous one.
inline void _iter_scan_fast_fn(JitClosure* cls, bool* done,
                               int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto fnv = cls->captures[1]->value;
  auto* acc_cell = cls->captures[2];
  auto* up_has_next =
      reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  auto* fn_cls = reinterpret_cast<JitClosure*>(fnv.data);
  int8_t tag;
  int64_t data;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  _iter_publish_call_site(cls);
  auto acc = acc_cell->value;
  culebra_runtime_value_retain(acc.tag, acc.data);  // the call consumes one
  auto next_acc = _culebra_invoke2(fn_cls, acc, {tag, data});
  // The cell takes the +1 and drops the old running value.
  _jit_replace_value(acc_cell->value, static_cast<int8_t>(next_acc.tag),
                     next_acc.data);
  culebra_runtime_value_retain(next_acc.tag, next_acc.data);  // +1 for the yield
  *done = false;
  *out_tag = next_acc.tag;
  *out_data = next_acc.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_scan(
    int8_t it, int64_t id, int8_t init_tag, int64_t init_data, int8_t ft,
    int64_t fd, int64_t line, int64_t col) {
  // Own the codegen-consumed seed across the walk and the callback
  // validation so either throw releases it instead of stranding (see
  // iter_reduce).
  JitOwnedVal init_guard{init_tag, init_data};
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 2, "scan", "f", line, col);
  init_guard.consume();
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* f = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto* acc = culebra_runtime_cell_new(init_tag, init_data);
  auto up_cells = _iter_cache_closure_cells(up->value);
  return _iter_wrap_fast<&_iter_scan_fast_fn>(
      {up, f, acc, up_cells.has_next, up_cells.next,
       _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// An element a helper keeps using after the callback returns (filter's
// kept one, find's answer, min_by's running best, the pair assert_close
// compares, distinct's element across the Set's `__hash__` / `__eq__`), held
// owned across the call: the callback may pop it from the receiver, whose
// ref was the only one. The one borrow -> +1 crossing of the Array walks
// (check_rc_discipline).
inline JitOwnedVal _held_element(JitArray* arr, size_t i) {
  return JitOwnedVal::from_borrowed(arr->items[i]);
}

// distinct: a Set cell records what has been yielded. set_add absorbs the
// value's +1 on insert and releases it on a duplicate, so a hit needs its
// own retain for the yield.
// Whether `v` is new to `seen`, which then keeps it (a +1 of its own): the
// one rule distinct() keeps an element by, lazy or eager.
inline bool _distinct_admit(JitSet* seen, JitValue v, int64_t line,
                            int64_t col) {
  culebra_runtime_value_retain(v.tag, v.data);  // one for the set
  return culebra_runtime_set_add_method(seen, v.tag, v.data, line, col);
}

inline void _iter_distinct_fast_fn(JitClosure* cls, bool* done,
                                   int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto* seen = reinterpret_cast<JitSet*>(cls->captures[1]->value.data);
  auto* up_has_next =
      reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto [line, col] = _iter_unpack_pos(cls->captures[4]);
  for (;;) {
    int8_t tag;
    int64_t data;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
      *done = true;
      return;
    }
    JitValue v = {tag, data};
    JitOwnedVal vg(v);
    if (!_distinct_admit(seen, v, line, col))
      continue;  // vg releases the duplicate
    *done = false;
    auto kept = vg.consume();  // the original +1 goes to the caller
    *out_tag = kept.tag;
    *out_data = kept.data;
    return;
  }
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_distinct(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* seen = culebra_runtime_cell_new(
      TAG_SET, reinterpret_cast<int64_t>(culebra_runtime_set_new()));
  auto up_cells = _iter_cache_closure_cells(up->value);
  return _iter_wrap_fast<&_iter_distinct_fast_fn>(
      {up, seen, up_cells.has_next, up_cells.next, _iter_pos_cell(line, col)},
      /*n_upstreams=*/1);
}

// An Array's `distinct()`: each element's first occurrence, as a fresh Array
// at once (an Array's adapters are eager, docs/language.md §18.5), kept by
// the lazy one's rule (_distinct_admit).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_distinct(
    JitArray* arr, int64_t line, int64_t col) {
  auto* seen = culebra_runtime_set_new();
  JitOwnedVal seen_guard{TAG_SET, reinterpret_cast<int64_t>(seen)};
  auto* out = culebra_runtime_array_new();
  JitOwnedVal out_guard{TAG_ARRAY, reinterpret_cast<int64_t>(out)};
  for (size_t i = 0; i < arr->size; i++) {
    // A count of its own across the set's `__hash__` / `__eq__`, which may
    // change the Array; a kept element hands it to `out`.
    JitOwnedVal v = _held_element(arr, i);
    if (!_distinct_admit(seen, v.borrow(), line, col)) continue;
    const JitValue kept = v.consume();
    culebra_runtime_array_push(out, kept.tag, kept.data);  // absorbs the +1
  }
  out_guard.consume();
  return out;
}

// An Array's `flatten()`: the elements of each element, in order, as a fresh
// Array at once. An Array or Tuple element is read in place; any other goes
// through the coercion the lazy flatten opens its inner walks with
// (_iter_coerce_iterable), so both take the same elements and refuse the
// same ones.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_flatten(
    JitArray* arr, int64_t line, int64_t col) {
  auto* out = culebra_runtime_array_new();
  JitOwnedVal out_guard{TAG_ARRAY, reinterpret_cast<int64_t>(out)};
  for (size_t i = 0; i < arr->size; i++) {
    // Read before any user code runs: the copy below runs none, and the
    // walk owns what it opens.
    const JitValue v = arr->items[i];
    if (v.tag == TAG_ARRAY || v.tag == TAG_TUPLE) {
      auto* in = reinterpret_cast<JitArray*>(v.data);
      for (size_t j = 0; j < in->size; j++) {
        auto x = in->items[j];
        culebra_runtime_value_retain(x.tag, x.data);
        culebra_runtime_array_push(out, x.tag, x.data);  // absorbs the +1
      }
      continue;
    }
    JitOwnedVal inner{_iter_coerce_iterable(v.tag, v.data, line, col)};
    JitIterDrive drive{static_cast<int8_t>(inner.borrow().tag),
                       inner.borrow().data, line, col};
    while (auto x = drive.next()) {
      auto o = x->consume();
      culebra_runtime_array_push(out, o.tag, o.data);  // absorbs the +1
    }
    drive.finish();
  }
  out_guard.consume();
  return out;
}

// `x.distinct()` / `x.flatten()` on any receiver the gate lets through: an
// Array's at once, anything else's as a lazy Iterator.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_seq_distinct(
    int8_t t, int64_t d, int64_t line, int64_t col) {
  if (t == TAG_ARRAY)
    return {TAG_ARRAY, reinterpret_cast<int64_t>(culebra_runtime_array_distinct(
                           reinterpret_cast<JitArray*>(d), line, col))};
  return {TAG_OBJECT, reinterpret_cast<int64_t>(
                          culebra_runtime_iter_distinct(t, d, line, col))};
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_seq_flatten(
    int8_t t, int64_t d, int64_t line, int64_t col) {
  if (t == TAG_ARRAY)
    return {TAG_ARRAY, reinterpret_cast<int64_t>(culebra_runtime_array_flatten(
                           reinterpret_cast<JitArray*>(d), line, col))};
  return {TAG_OBJECT, reinterpret_cast<int64_t>(
                          culebra_runtime_iter_flatten(t, d, line, col))};
}

// tap: run the callback for its side effect, pass the element through.
inline void _iter_tap_fast_fn(JitClosure* cls, bool* done,
                              int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto fnv = cls->captures[1]->value;
  auto* up_has_next =
      reinterpret_cast<JitClosure*>(cls->captures[2]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* fn_cls = reinterpret_cast<JitClosure*>(fnv.data);
  int8_t tag;
  int64_t data;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  JitValue v = {tag, data};
  JitOwnedVal vg(v);                            // the pulled +1
  culebra_runtime_value_retain(v.tag, v.data);  // an extra one for the call
  _iter_publish_call_site(cls);
  auto r = _culebra_invoke1(fn_cls, v);
  _culebra_value_release_impl(r.tag, r.data);   // result discarded
  *done = false;
  auto kept = vg.consume();
  *out_tag = kept.tag;
  *out_data = kept.data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_tap(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "tap", "f", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* f = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto up_cells = _iter_cache_closure_cells(up->value);
  return _iter_wrap_fast<&_iter_tap_fast_fn>(
      {up, f, up_cells.has_next, up_cells.next, _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// step_by: yield the first element, then discard step-1 before each later
// one. The "started" cell distinguishes the first pull from the rest.
inline void _iter_step_by_fast_fn(JitClosure* cls, bool* done,
                                  int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  int64_t step = cls->captures[1]->value.data;
  auto* started_cell = cls->captures[2];
  auto* up_has_next =
      reinterpret_cast<JitClosure*>(cls->captures[3]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  int8_t tag;
  int64_t data;
  if (started_cell->value.data) {
    for (int64_t i = 1; i < step; i++) {
      if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
        *done = true;
        return;
      }
      _culebra_value_release_impl(tag, data);
    }
  }
  started_cell->value.data = 1;
  if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    *done = true;
    return;
  }
  *done = false;
  *out_tag = tag;
  *out_data = data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_step_by(
    int8_t it, int64_t id, int64_t n, int64_t line, int64_t col) {
  if (n < 1) {
    throw culebra::CulebraError("ValueError",
                                "step_by() n must be at least 1", line, col);
  }
  JitIterWalk walk(it, id, line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* step = culebra_runtime_cell_new(TAG_LONG, n);
  auto* started = culebra_runtime_cell_new(TAG_BOOL, 0);
  auto up_cells = _iter_cache_closure_cells(up->value);
  return _iter_wrap_fast<&_iter_step_by_fast_fn>(
      {up, step, started, up_cells.has_next, up_cells.next}, /*n_upstreams=*/1);
}

// chunk_by: groups ADJACENT elements sharing a key (unlike the group_by
// terminal, which hashes everything into one bucket per key). The element
// that ended the previous run is parked in `held` so the next step starts
// from what it already pulled.
inline void _iter_chunk_by_fast_fn(JitClosure* cls, bool* done,
                                   int8_t* out_tag, int64_t* out_data) {
  auto upstream = cls->captures[0]->value;
  auto fnv = cls->captures[1]->value;
  auto* held_cell = cls->captures[2];
  auto* done_cell = cls->captures[3];
  auto* up_has_next =
      reinterpret_cast<JitClosure*>(cls->captures[4]->value.data);
  auto* up_next = reinterpret_cast<JitClosure*>(cls->captures[5]->value.data);
  auto* fn_cls = reinterpret_cast<JitClosure*>(fnv.data);
  if (done_cell->value.data && held_cell->value.tag == 0) {
    *done = true;
    return;
  }
  int8_t tag;
  int64_t data;
  if (held_cell->value.tag != 0) {
    tag = held_cell->value.tag;
    data = held_cell->value.data;
    held_cell->value = {0, 0};  // the cell's +1 transfers to us
  } else if (!_iter_advance_raw(up_has_next, up_next, upstream, &tag, &data)) {
    done_cell->value.data = 1;
    *done = true;
    return;
  }
  auto* run = culebra_runtime_array_new();
  JitOwnedVal run_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(run)});
  _iter_publish_call_site(cls);
  JitOwnedVal head(JitValue{tag, data});    // the pulled +1
  culebra_runtime_value_retain(tag, data);  // an extra one for the key call
  auto key = _culebra_invoke1(fn_cls, {tag, data});
  JitOwnedVal key_guard(key);
  auto head_v = head.consume();
  culebra_runtime_array_push(run, head_v.tag, head_v.data);  // absorbs the +1
  for (;;) {
    int8_t nt;
    int64_t nd;
    if (!_iter_advance_raw(up_has_next, up_next, upstream, &nt, &nd)) {
      done_cell->value.data = 1;
      break;
    }
    JitOwnedVal cand(JitValue{nt, nd});  // the pulled +1
    culebra_runtime_value_retain(nt, nd);  // an extra one for the key call
    _iter_publish_call_site(cls);  // the previous key's body moved it
    auto k2 = _culebra_invoke1(fn_cls, {nt, nd});
    JitOwnedVal k2_guard(k2);
    if (!_culebra_value_equal(k2.tag, k2.data, key.tag, key.data)) {
      held_cell->value = cand.consume();  // park it (+1 moves to the cell)
      break;
    }
    auto cand_v = cand.consume();
    culebra_runtime_array_push(run, cand_v.tag, cand_v.data);
  }
  *done = false;
  *out_tag = TAG_ARRAY;
  *out_data = run_guard.consume().data;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_chunk_by(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  JitIterWalk walk(it, id, line, col, /*held=*/{ft, fd});
  auto* fn = _culebra_capture_callback(ft, fd, 1, "chunk_by", "f", line, col);
  culebra_runtime_value_retain(walk.v.tag, walk.v.data);
  auto* up = culebra_runtime_cell_new(walk.v.tag, walk.v.data);
  auto* f = culebra_runtime_cell_new(TAG_FUNC, reinterpret_cast<int64_t>(fn));
  auto* held = culebra_runtime_cell_new(0, 0);
  auto* done = culebra_runtime_cell_new(TAG_BOOL, 0);
  auto up_cells = _iter_cache_closure_cells(up->value);
  return _iter_wrap_fast<&_iter_chunk_by_fast_fn>(
      {up, f, held, done, up_cells.has_next, up_cells.next,
       _iter_pos_cell(line, col)}, /*n_upstreams=*/1);
}

// Captures: {current, end, step, inclusive, exhausted} — the fields of
// RangeBounds (range_bounds.h), which owns the sequence semantics shared
// with the interpreter and mirrored by the counted-range loop the JIT
// emits (compile_for_counted_range).
inline void _math_range_fast_fn(JitClosure* cls, bool* done,
                                int8_t* out_tag, int64_t* out_data) {
  auto* current_cell = cls->captures[0];
  auto* exhausted_cell = cls->captures[4];
  culebra::RangeBounds b{current_cell->value.data,
                         cls->captures[1]->value.data,
                         cls->captures[2]->value.data,
                         cls->captures[3]->value.data != 0,
                         exhausted_cell->value.data != 0};
  if (b.done()) {
    *done = true;
    return;
  }
  *done = false;
  *out_tag = TAG_LONG;
  *out_data = b.take();
  current_cell->value.data = b.cur;
  if (b.exhausted) exhausted_cell->value.data = 1;
}

// Entry point called from for-in codegen (`rt::iter_advance`): returns
// 1 on a value step with `*out_tag`/`*out_data` holding a +1 Value, 0
// on done. `next_cls` is the `iter.next` closure resolved once before
// the loop; forwarded as the `self` capture slab on the fast path.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_iter_advance(
    JitClosure* has_next_cls, JitClosure* next_cls,
    int8_t it, int64_t id, int8_t* out_tag, int64_t* out_data) {
  return _iter_advance_raw(has_next_cls, next_cls, {it, id},
                            out_tag, out_data) ? 1 : 0;
}

// A zero step never terminates. Sole owner of that diagnostic on this
// backend: both the iterator-building path below and the counted-range
// loop the JIT emits for `for i in a..b by s` call it, so the two cannot
// disagree on the message or the position it is reported at.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_range_step_check(
    int64_t step, int64_t line, int64_t col) {
  if (step == 0) {
    throw culebra::CulebraError("ValueError",
        "range() step must not be zero", line, col);
  }
}

// Shared builder behind Math.range (exclusive by definition) and the
// `a..b` / `a..=b` iterator (culebra_runtime_range_iter, which passes the
// range's own inclusive flag).
inline JitObject* _range_iter_new(int64_t start, int64_t end, int64_t step,
                                  bool inclusive, int64_t line, int64_t col) {
  culebra_runtime_range_step_check(step, line, col);
  auto* current_cell = culebra_runtime_cell_new(TAG_LONG, start);
  auto* end_cell = culebra_runtime_cell_new(TAG_LONG, end);
  auto* step_cell = culebra_runtime_cell_new(TAG_LONG, step);
  auto* incl_cell = culebra_runtime_cell_new(TAG_BOOL, inclusive ? 1 : 0);
  auto* exhausted_cell = culebra_runtime_cell_new(TAG_BOOL, 0);
  return _iter_wrap_source<&_math_range_fast_fn>(
      {current_cell, end_cell, step_cell, incl_cell, exhausted_cell});
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_math_range(
    int64_t start, int64_t end, int64_t step, int64_t line, int64_t col) {
  return _range_iter_new(start, end, step, /*inclusive=*/false, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_iota(int64_t start,
                                                            int64_t end) {
  // Reserved in one step: a span no machine holds is refused here rather
  // than pushed toward one element at a time until memory runs out.
  // (Unsigned subtraction: `end - start` overflows for a span past 2^63.)
  const uint64_t span =
      end > start ? static_cast<uint64_t>(end) - static_cast<uint64_t>(start)
                  : 0;
  auto* r = _jit_array_new_reserved(
      span > static_cast<uint64_t>(INT64_MAX) ? INT64_MAX
                                              : static_cast<int64_t>(span),
      "iota() result");
  for (int64_t i = start; i < end; i++) {
    culebra_runtime_array_push(r, /*tag Long*/ 2, i);
  }
  return r;
}

// Decode a `grid()` argument into its RangeBounds, mirroring the interp's
// range_bounds(): reject a non-Range value with the same
// "parameter 'x_range'/'y_range' expects Range" wording the interp's
// generic type check would give a Parameter-annotated arg, then the same
// "cannot iterate an unbounded range" / "step must not be zero" wording
// culebra_runtime_range_iter gives any other Range consumer. `ctx` is the
// pre-formatted "parameter 'x_range'" string — always one of two literals,
// so the caller passes it directly rather than formatting on every call.
inline culebra::RangeBounds _grid_bounds_from_range(int8_t t, int64_t d,
                                                     const char* ctx,
                                                     int64_t line,
                                                     int64_t col) {
  // Shape-gated (not just the class tag) so a hand-built partial Range
  // dict fails here instead of reading garbage bounds below.
  if (t != TAG_OBJECT ||
      !_jit_is_range_shaped(reinterpret_cast<JitObject*>(d))) {
    throw culebra::CulebraError(
        "TypeError", culebra::format("type error: {} expects Range", ctx), line,
        col);
  }
  auto b = _range_bounds_from_object(reinterpret_cast<JitObject*>(d),
                                     line, col);
  culebra_runtime_range_step_check(b.step, line, col);
  return b;
}

// grid: cartesian product of two RangeBounds, x varying fastest. Captures
// the x template (const: start/end/step/inclusive) plus a mutable x
// cursor and a mutable y cursor, mirroring the interp's _iter_over_grid
// state machine field-for-field so both lanes walk the
// identical sequence at the int64 boundary.
inline void _grid_fast_fn(JitClosure* cls, bool* done,
                          int8_t* out_tag, int64_t* out_data) {
  auto* xt_start = cls->captures[0];
  auto* xt_end = cls->captures[1];
  auto* xt_step = cls->captures[2];
  auto* xt_incl = cls->captures[3];
  auto* x_cur = cls->captures[4];
  auto* x_exh = cls->captures[5];
  auto* y_end = cls->captures[6];
  auto* y_step = cls->captures[7];
  auto* y_incl = cls->captures[8];
  auto* y_cur = cls->captures[9];
  auto* y_exh = cls->captures[10];
  auto* cur_y = cls->captures[11];
  auto* need_row = cls->captures[12];

  culebra::RangeBounds x{x_cur->value.data, xt_end->value.data,
                         xt_step->value.data, xt_incl->value.data != 0,
                         x_exh->value.data != 0};
  while (need_row->value.data != 0 || x.done()) {
    culebra::RangeBounds y{y_cur->value.data, y_end->value.data,
                           y_step->value.data, y_incl->value.data != 0,
                           y_exh->value.data != 0};
    if (y.done()) {
      *done = true;
      return;
    }
    int64_t yv = y.take();
    y_cur->value.data = y.cur;
    if (y.exhausted) y_exh->value.data = 1;
    cur_y->value.data = yv;
    x = culebra::RangeBounds{xt_start->value.data, xt_end->value.data,
                             xt_step->value.data, xt_incl->value.data != 0,
                             /*exhausted=*/false};
    need_row->value.data = 0;
  }
  int64_t xv = x.take();
  x_cur->value.data = x.cur;
  if (x.exhausted) x_exh->value.data = 1;
  *done = false;
  auto* tup = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(tup, TAG_LONG, xv);
  culebra_runtime_tuple_push(tup, TAG_LONG, cur_y->value.data);
  *out_tag = TAG_TUPLE;
  *out_data = reinterpret_cast<int64_t>(tup);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_grid_new(
    int8_t xt, int64_t xd, int8_t yt, int64_t yd, int64_t line, int64_t col) {
  auto xb = _grid_bounds_from_range(xt, xd, "parameter 'x_range'", line, col);
  auto yb = _grid_bounds_from_range(yt, yd, "parameter 'y_range'", line, col);
  auto* xt_start = culebra_runtime_cell_new(TAG_LONG, xb.cur);
  auto* xt_end = culebra_runtime_cell_new(TAG_LONG, xb.end);
  auto* xt_step = culebra_runtime_cell_new(TAG_LONG, xb.step);
  auto* xt_incl = culebra_runtime_cell_new(TAG_BOOL, xb.inclusive ? 1 : 0);
  auto* x_cur = culebra_runtime_cell_new(TAG_LONG, xb.cur);
  auto* x_exh = culebra_runtime_cell_new(TAG_BOOL, 0);
  auto* y_end = culebra_runtime_cell_new(TAG_LONG, yb.end);
  auto* y_step = culebra_runtime_cell_new(TAG_LONG, yb.step);
  auto* y_incl = culebra_runtime_cell_new(TAG_BOOL, yb.inclusive ? 1 : 0);
  auto* y_cur = culebra_runtime_cell_new(TAG_LONG, yb.cur);
  auto* y_exh = culebra_runtime_cell_new(TAG_BOOL, 0);
  auto* cur_y = culebra_runtime_cell_new(TAG_LONG, 0);
  auto* need_row = culebra_runtime_cell_new(TAG_LONG, 1);
  return _iter_wrap_source<&_grid_fast_fn>(
      {xt_start, xt_end, xt_step, xt_incl, x_cur, x_exh, y_end, y_step,
       y_incl, y_cur, y_exh, cur_y, need_row});
}

// --- Higher-order array helpers -------------------------------------------
//
// These invoke a user-supplied JIT-compiled closure per element. The call
// signatures below must match compile_function's emitted signature:
//
//   %Value fn(ptr __cls__, %Value this, %Value p1, ...)
//
// Closure arg ownership: each arg Value passed to the JIT'd function is
// consumed (released at function exit). So array elements must be retained
// before being handed to the closure.

// Type-check a higher-order callback argument. Returns the Closure or
// throws. Centralizes the identical preamble shared by all higher-order
// array runtime helpers.
// Forwarding body for the adapter closure that lets a callable class
// instance stand in for a function callback. captures[0] is the instance
// (bound as `self`), captures[1] is its resolved `__call__` closure
// (captured once so the per-element call skips the property lookup). Each
// call dispatches to __call__ with the callback args passed through.
inline void _culebra_callable_adapter(JitValue* __ret, JitClosure* self, int8_t, int64_t,
                                          int64_t n, JitValue* args) {
  JitValue inst = self->captures[0]->value;  // borrowed from the capture cell
  auto* m = reinterpret_cast<JitClosure*>(self->captures[1]->value.data);
  // The compiled __call__ frame consumes this retain on EVERY exit — its
  // `self` slot releases on a normal return, and its fn-level cleanup pad
  // releases it on a throw — so no guard belongs here. (A throw-path guard
  // used to sit here compensating for the codegen's stranded callback `+1`;
  // under the callee-consumes contract that `+1` lives in the capture cell,
  // and the extra release freed the instance out from under it — a teardown
  // use-after-free on a mid-iteration `__call__` throw, ASan-confirmed.)
  culebra_runtime_value_retain(inst.tag, inst.data);
  { *__ret = _jit_invoke(m, inst, n, args); return; }
}

// Whether `cls` accepts exactly `expected` positional callback args, using the
// shared callback-arity rule (interp parity). A builtin variadic ns-method
// closure (JIT_VARIADIC_ARITY) accepts any count — its trampoline validates
// the real arity. A user closure consults its registered param meta's
// cb_min/cb_max; absent meta (rare) falls back to exact match.
inline bool _culebra_callback_arity_ok(JitClosure* cls, size_t expected) {
  // A bound-method wrapper (detached read / `fn` handle) carries no meta of
  // its own; judge the underlying method, like the interp's wrapper, which
  // copies the underlying params. The call itself still goes through the
  // wrapper so `self` stays bound.
  cls = _jit_unwrap_bound_method(cls);
  // ns-method closures share one trampoline fn_ptr (no per-fn JitParamMeta)
  // and a kwarg-capable method is JIT_VARIADIC_ARITY, which would wrongly
  // accept any callback arity. Consult the hook for its real bounds first so
  // e.g. `map(JSON.stringify)` (1 required + 3 optional) is rejected like the
  // interp's gate.
  if (_jit_ns_callback_arity_hook) {
    int64_t cb_min, cb_max;
    if (_jit_ns_callback_arity_hook(cls, &cb_min, &cb_max)) {
      return culebra::callback_arity_accepts(cb_min, cb_max,
                                             static_cast<long>(expected));
    }
  }
  if (cls->arity == JIT_VARIADIC_ARITY) return true;
  // Without the body's own metadata a `*args` callback would read as its
  // bare slot count and a defaulted one as its full arity.
  const JitParamMeta* meta = cls->meta;
  if (meta) {
    return culebra::callback_arity_accepts(meta->cb_min, meta->cb_max,
                                           static_cast<long>(expected));
  }
  return cls->arity == expected;
}

// A callback parameter's declared `Function` type, checked on its own and
// borrowing. The interpreter binds every parameter — checking each declared
// type — before the body runs, so a builtin whose signature pairs a callback
// with a keyword-only parameter (`sort_by(f, reverse:)`) must report a
// non-callable `f` before `reverse:`'s Bool check, which the sorter's own
// _culebra_expect_callback (called from the body) would be too late for. The
// arity half stays there: interp checks it in the body too.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_check_callback_type(
    int8_t fn_tag, int64_t fn_data, const char* param_name) {
  if (fn_tag == TAG_FUNC || _culebra_has_call_operator(fn_tag, fn_data)) return;
  throw culebra::CulebraError(
      "TypeError",
      culebra::format("type error: parameter '{}' expects Function", param_name),
      _jit_thread.callback_line, _jit_thread.callback_col);
}

inline JitClosure* _culebra_expect_callback(int8_t fn_tag, int64_t fn_data,
                                            size_t expected_arity,
                                            const char* method_name,
                                            const char* param_name,
                                            int64_t line, int64_t col) {
  // Record the HOF call site so a callback invoked per element (which the
  // runtime calls through the bare closure ABI, no line/col) can report it on
  // a position-less throw — e.g. a builtin handed in as a value, `["x"].
  // map(Math.abs)`, whose ns trampoline backfills from this. Matches interp's
  // eval-wrapper, which attributes such errors to the enclosing HOF call.
  culebra_runtime_set_call_site(line, col);
  auto accepts = [&](JitClosure* cls) {
    return _culebra_callback_arity_ok(cls, expected_arity);
  };
  // Callee-consumes: the codegen hands the callback value at `+1` and never
  // releases it — this helper's caller (`JitHofCallback` for the eager
  // drivers, `_culebra_capture_callback` for the lazy factories) owns it from
  // here on every exit. A rejection throw is the one edge where neither has
  // taken over yet, so the guard is the sole releaser there — all tags.
  JitUnwindRelease g{JitValue{fn_tag, fn_data}};
  if (fn_tag != TAG_FUNC) {
    // A callable class instance (an own, class or trait-default `__call__`)
    // stands in for a function: synthesize an adapter closure that forwards
    // to __call__ with `self` bound (Option A: structural callable). Mirrors
    // interp's as_callback. proto-gated so a plain dict isn't callable.
    if (auto call_cls = _culebra_call_operator(fn_tag, fn_data)) {
      if (!accepts(call_cls)) {
        throw culebra::CulebraError("TypeError", culebra::format(
            "type error: {} expects a {}-parameter function",
            method_name, expected_arity), line, col);
      }
      // Capture the instance and its __call__ closure (each +1, released
      // when the adapter is collected). The instance's +1 is the incoming
      // callee-consumes ref, transferred into the capture cell; the
      // closure's is the lookup's own (take_value). Capturing the closure
      // lets the per-element forward skip the lookup.
      auto* adapter = culebra_runtime_closure_new(
          reinterpret_cast<void*>(&_culebra_callable_adapter), 2,
          expected_arity, JIT_CLOSURE_NATIVE, /*meta=*/nullptr);
      adapter->captures[0] = culebra_runtime_cell_new(fn_tag, fn_data);
      adapter->captures[1] =
          culebra_runtime_cell_new(TAG_FUNC, call_cls.take_value().data);
      return adapter;
    }
    // A non-Function (non-callable) argument: the interp routes it through
    // the method's typed-param check (`<param>: Function`), which reports
    // "parameter '<name>' expects Function" at the ARGUMENT's position. Match
    // both the param name (f/p, per method) and the position (the JIT stores
    // the argument site in _jit_thread.callback_* just before the HOF call).
    throw culebra::CulebraError("TypeError",
        culebra::format("type error: parameter '{}' expects Function", param_name),
        _jit_thread.callback_line, _jit_thread.callback_col);
  }
  auto* fn = reinterpret_cast<JitClosure*>(fn_data);
  if (!accepts(fn)) {
    throw culebra::CulebraError("TypeError", culebra::format(
        "type error: {} expects a {}-parameter function",
        method_name, expected_arity), line, col);
  }
  return fn;
}

// Validate + normalize a callback for a LAZY iterator combinator (map/filter/
// take_while/flat_map), which captures it in its wrapper and invokes it per
// element. Callee-consumes the incoming `+1` and returns a +1-owned closure
// for the combinator to capture: a plain Function (the incoming ref passes
// through), or — for a callable class instance (Option A) — an adapter that
// forwards to __call__ with `self` bound. Reuses _culebra_expect_callback
// (the eager-HOF path / interp's as_callback) so all iterator HOFs accept a
// callable identically. The caller transfers the returned reference into its
// capture cell with no extra retain.
inline JitClosure* _culebra_capture_callback(int8_t fn_tag, int64_t fn_data,
                                             size_t expected_arity,
                                             const char* method_name,
                                             const char* param_name,
                                             int64_t line, int64_t col) {
  auto* fn = _culebra_expect_callback(fn_tag, fn_data, expected_arity,
                                      method_name, param_name, line, col);
  // Callee-consumes: _expect_callback hands back the incoming `+1` (a plain
  // Function passes through; a callable instance becomes a fresh `+1`
  // adapter), which the capture cell takes over directly.
  return fn;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_map(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1,"map", "f", line, col);
  auto* out = culebra_runtime_array_new();
  // The accumulator is helper-owned (never handed to the callback), so freeing
  // it if a per-element call throws is unambiguous — it releases the elements
  // mapped so far too. (The element passed to the callback is a separate matter:
  // a throwing user callback leaks it, a builtin self-cleans it — that
  // asymmetry is a known follow-up, not guarded here.)
  JitOwnedVal out_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)});
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    JitValue r = _culebra_invoke1_at(fn, e, line, col);
    culebra_runtime_array_push(out, r.tag, r.data);
  }
  out_guard.consume();
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_filter(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1, "filter", "p", line, col);
  auto* out = culebra_runtime_array_new();
  JitOwnedVal out_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)});
  for (size_t i = 0; i < arr->size; i++) {
    auto e = _held_element(arr, i);
    culebra_runtime_value_retain(e.v.tag, e.v.data);  // the call consumes one
    JitValue r = _culebra_invoke1_at(fn, e.borrow(), line, col);
    bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    _culebra_value_release_impl(r.tag, r.data);
    if (keep) {
      auto v = e.consume();
      culebra_runtime_array_push(out, v.tag, v.data);
    }
  }
  out_guard.consume();
  return out;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_for_each(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1,"for_each", "f", line, col);
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    JitValue r = _culebra_invoke1_at(fn, e, line, col);
    _culebra_value_release_impl(r.tag, r.data);
  }
}

// find returns the first matching element (or nil) via out-params.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_find(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col,
    int8_t* out_tag, int64_t* out_data) {
  JitHofCallback fn(fn_tag, fn_data, 1, "find", "p", line, col);
  for (size_t i = 0; i < arr->size; i++) {
    auto e = _held_element(arr, i);
    culebra_runtime_value_retain(e.v.tag, e.v.data);  // the call consumes one
    JitValue r = _culebra_invoke1_at(fn, e.borrow(), line, col);
    bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    _culebra_value_release_impl(r.tag, r.data);
    if (keep) {
      auto v = e.consume();
      *out_tag = v.tag;
      *out_data = v.data;
      return;
    }
  }
  *out_tag = 0;
  *out_data = 0;
}

// The binary search both partition_points run (Rust's): the first k in
// [0, n) at which `holds(k)` is false, for a test that is true over a prefix
// and false after it; n when it holds everywhere. About log2(n) tests.
extern "C++" template <class Holds>
inline uint64_t _partition_point(uint64_t n, Holds holds) {
  uint64_t lo = 0, hi = n;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    if (holds(mid)) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

// `p(v)` for one value `v` (borrowed), kept as `filter` keeps it.
inline bool _partition_test(JitClosure* p, JitValue v, int64_t line,
                            int64_t col) {
  culebra_runtime_value_retain(v.tag, v.data);  // the call consumes one
  JitValue r = _culebra_invoke1_at(p, v, line, col);
  bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
  _culebra_value_release_impl(r.tag, r.data);
  return keep;
}

// `a.partition_point(p)`. A test past the end (a `p` that shrank the Array)
// is false, so no read leaves it.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_array_partition_point(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1, "partition_point", "p", line, col);
  return static_cast<int64_t>(_partition_point(arr->size, [&](uint64_t k) {
    return k < arr->size && _partition_test(fn, arr->items[k], line, col);
  }));
}

// How many values a range walks. At most 2^64 - 1: the one range with more,
// `INT64_MIN..=INT64_MAX`, loses its last value.
// The value a range's walk reaches after `i` steps, in a Long's wrapping
// arithmetic, which lands on the true value whenever that is a Long.
inline int64_t _range_value_at(const culebra::RangeBounds& b, uint64_t i) {
  return static_cast<int64_t>(static_cast<uint64_t>(b.cur) +
                              i * static_cast<uint64_t>(b.step));
}

inline uint64_t _range_count(const culebra::RangeBounds& b) {
  if (b.done()) return 0;
  const bool up = b.step > 0;
  const uint64_t span = up ? static_cast<uint64_t>(b.end) - static_cast<uint64_t>(b.cur)
                           : static_cast<uint64_t>(b.cur) - static_cast<uint64_t>(b.end);
  const uint64_t step = up ? static_cast<uint64_t>(b.step)
                           : 0 - static_cast<uint64_t>(b.step);
  const uint64_t q = (b.inclusive ? span : span - 1) / step;
  return q == UINT64_MAX ? q : q + 1;
}

// A Range method's own arity check: the closure ABI hands a native body
// whatever the call passed, and a built-in's count message is the one to give.
inline void _jit_range_method_arity(const char* name, int64_t want,
                                    int64_t got, int64_t line, int64_t col) {
  if (got != want) {
    throw culebra::CulebraError(
        "ArityError",
        culebra::builtin_arity_error_message(name, want, want, got), line,
        col);
  }
}

// `r.partition_point(p)` (a method of the Range meta, see _jit_range_fill):
// the search over the values the range walks, giving the first value for
// which `p` is false, or the one the walk would reach after its last when
// `p` holds for all (`end` for `a..b`). That one may not exist: a range that
// ends at a Long's limit has nothing after it.
inline void _jit_range_partition_point_fn(JitValue* ret, JitClosure*, int8_t,
                                          int64_t self_data,
                                          int64_t n_args, JitValue* args) {
  _jit_at_call_site([&] {
    const int64_t line = _jit_thread.call_line, col = _jit_thread.call_col;
    _jit_range_method_arity("partition_point", 1, n_args, line, col);
    culebra_runtime_value_retain(args[0].tag, args[0].data);  // fn adopts it
    JitHofCallback fn(static_cast<int8_t>(args[0].tag), args[0].data, 1,
                      "partition_point", "p", line, col);
    auto b = _range_bounds_from_object(reinterpret_cast<JitObject*>(self_data),
                                       line, col);
    culebra_runtime_range_step_check(b.step, line, col);
    const uint64_t n = _range_count(b);
    const uint64_t k = _partition_point(n, [&](uint64_t i) {
      return _partition_test(fn, JitValue{TAG_LONG, _range_value_at(b, i)},
                             line, col);
    });
    if (k > 0 && k == n) {  // past the last value, which is in range
      int64_t past;
      if (__builtin_add_overflow(_range_value_at(b, n - 1), b.step, &past)) {
        throw culebra::CulebraError(
            "ValueError",
            "partition_point: p holds for every value, and the range has no "
            "Long after its last",
            line, col);
      }
    }
    *ret = {TAG_LONG, _range_value_at(b, k)};
  });
}

// `r.reversed()`: an iterator over the values the range walks, last first
// (Rust's `rev`), as lazy as the walk of the range itself.
inline void _jit_range_reversed_fn(JitValue* ret, JitClosure*, int8_t,
                                   int64_t self_data, int64_t n_args,
                                   JitValue*) {
  _jit_at_call_site([&] {
    const int64_t line = _jit_thread.call_line, col = _jit_thread.call_col;
    _jit_range_method_arity("reversed", 0, n_args, line, col);
    auto b = _range_bounds_from_object(reinterpret_cast<JitObject*>(self_data),
                                       line, col);
    culebra_runtime_range_step_check(b.step, line, col);
    const uint64_t n = _range_count(b);
    JitObject* it;
    if (n == 0) {
      it = _range_iter_new(b.cur, b.cur, 1, false, line, col);
    } else {
      // One value walks the same either way; past one, the step turns round,
      // and the one Long step that has no negation spans at most two.
      if (n > 1 && b.step == INT64_MIN) {
        throw culebra::CulebraError(
            "ValueError", "reversed: the range's step has no negation in a Long",
            line, col);
      }
      it = _range_iter_new(_range_value_at(b, n - 1), b.cur,
                           n == 1 ? 1 : -b.step, /*inclusive=*/true, line, col);
    }
    *ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)};
  });
}

// The methods a Range has beyond the built-in table's (docs/language.md, the
// Range section): bound once, on the meta every Range shares. The one list of
// them: `culebra lint` reads the names from it too (cli/lint_members.h).
struct JitRangeMethod {
  std::string_view name;
  JitNativeFn fn;
  size_t arity;
};
inline constexpr JitRangeMethod kJitRangeMethods[] = {
    {"partition_point", _jit_native<_jit_range_partition_point_fn>, 1},
    {"reversed", _jit_native<_jit_range_reversed_fn>, 0},
};
inline void _jit_range_fill(JitObject* meta) {
  for (const auto& m : kJitRangeMethods)
    _jit_handle_bind_method(meta, m.name, m.fn, m.arity);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_array_any(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1, "any", "p", line, col);
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    JitValue r = _culebra_invoke1_at(fn, e, line, col);
    bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    _culebra_value_release_impl(r.tag, r.data);
    if (keep) return 1;
  }
  return 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_array_all(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1, "all", "p", line, col);
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    JitValue r = _culebra_invoke1_at(fn, e, line, col);
    bool keep = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    _culebra_value_release_impl(r.tag, r.data);
    if (!keep) return 0;
  }
  return 1;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_flat_map(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1,"flat_map", "f", line, col);
  auto* out = culebra_runtime_array_new();
  JitOwnedVal out_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(out)});
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    JitValue r = _culebra_invoke1_at(fn, e, line, col);
    if (r.tag != TAG_ARRAY) {
      _culebra_value_release_impl(r.tag, r.data);
      throw culebra::CulebraError("TypeError",
          "type error: flat_map callback must return an Array", line, col);
    }
    auto* inner = reinterpret_cast<JitArray*>(r.data);
    for (size_t j = 0; j < inner->size; j++) {
      auto ie = inner->items[j];
      culebra_runtime_value_retain(ie.tag, ie.data);
      culebra_runtime_array_push(out, ie.tag, ie.data);
    }
    _culebra_value_release_impl(r.tag, r.data);
  }
  out_guard.consume();
  return out;
}

// Comparison-class id for ordering_unobservable — mirrors the interpreter's
// _orderable_kind: Long and Float share one (the mixed pair coerces to
// double), String and StringView do not (that pair is a type error).
inline int _orderable_kind(const JitValue& v) {
  switch (v.tag) {
    case TAG_LONG:
    case TAG_FLOAT: return 1;
    case TAG_STRING: return 2;
    case TAG_STRINGVIEW: return 3;
    default: return 0;
  }
}

// Reorder an array's slots into `perm` order. Each element's ref moves with
// its slot, so no retain/release is involved.
inline void _apply_sort_permutation(JitArray* arr,
                                    const std::vector<size_t>& perm) {
  std::vector<JitValue> sorted(arr->size);
  for (size_t i = 0; i < arr->size; i++) sorted[i] = arr->items[perm[i]];
  std::copy(sorted.begin(), sorted.end(), arr->items);
}

// A +1 copy of an Array's elements in a fresh heap Array reached only from
// this frame. A sort that runs user code (a key function, a `__lt__`) works
// against the copy: the elements stay alive whatever that code does to the
// receiver, and stay GC-visible — a collection beneath the callback scans the
// machine stack, where the copy's pointer is, not a std::vector's buffer.
struct _ArraySnapshot {
  JitArray* arr;
  JitOwnedVal guard;
  explicit _ArraySnapshot(JitArray* src)
      : arr(culebra_runtime_array_new_reserved(
            static_cast<int64_t>(src->size))),
        guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(arr)}) {
    for (size_t i = 0; i < src->size; i++) {
      auto e = src->items[i];
      culebra_runtime_value_retain(e.tag, e.data);
      culebra_runtime_array_push(arr, e.tag, e.data);  // absorbs the +1
    }
  }
  // A fresh Array (a walk's collect) taken over as the copy, its +1 and all.
  struct Adopt {};
  _ArraySnapshot(JitArray* fresh, Adopt)
      : arr(fresh), guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(arr)}) {}
  size_t size() const { return arr->size; }
  JitValue operator[](size_t i) const { return arr->items[i]; }
  JitArray* release() {  // the copy's +1, to a caller that returns it
    guard.consume();
    return arr;
  }
};

// An in-place sort writes its order back only over the elements it sorted.
// A callback that resized or reassigned the receiver meanwhile has left it
// in a state the order no longer describes, so the sort refuses, as
// Python's list.sort does; the receiver keeps what the callback made of it.
inline void _require_unchanged_during(const JitArray* arr,
                                      const _ArraySnapshot& snap,
                                      const char* what, int64_t line,
                                      int64_t col) {
  bool same = arr->size == snap.size();
  for (size_t i = 0; same && i < arr->size; i++) {
    same = arr->items[i].tag == snap[i].tag &&
           arr->items[i].data == snap[i].data;
  }
  if (!same) {
    throw culebra::CulebraError(
        "ValueError", std::string("Array modified during ") + what, line, col);
  }
}

// Shared body of sort_by / sorted_by: the key of each snapshotted element,
// computed once into a second heap Array (reached from this frame like the
// snapshot, so a collection under a later key call sees every key — a String
// key has no owner but that Array), and the stable order of the indices by
// those keys. Mirrors the interpreter's _keyed_sort.
inline std::vector<size_t> _keyed_sort(const _ArraySnapshot& elems,
                                       JitHofCallback& fn, bool reverse,
                                       int64_t line, int64_t col) {
  auto* keys =
      culebra_runtime_array_new_reserved(static_cast<int64_t>(elems.size()));
  JitOwnedVal keys_guard(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(keys)});
  for (size_t i = 0; i < elems.size(); i++) {
    auto e = elems[i];
    culebra_runtime_value_retain(e.tag, e.data);  // the call consumes one
    auto k = _culebra_invoke1_at(fn, e, line, col);
    culebra_runtime_array_push(keys, k.tag, k.data);  // absorbs the +1
  }
  return culebra::stable_sort_permutation(
      elems.size(), [&](size_t a, size_t b) {
        return _culebra_value_less(keys->items[reverse ? b : a],
                                   keys->items[reverse ? a : b], line, col);
      });
}

// sort_by: evaluates the key function on each element once, stable-sorts
// in place by those keys. Mutates. Keys are released on every exit path
// (including during a throw from the key comparison).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_sort_by(
    JitArray* arr, int8_t fn_tag, int64_t fn_data, bool reverse, int64_t line,
    int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1,"sort_by", "f", line, col);
  _ArraySnapshot elems(arr);
  auto perm = _keyed_sort(elems, fn, reverse, line, col);
  _require_unchanged_during(arr, elems, "sort_by", line, col);
  _apply_sort_permutation(arr, perm);
}

// `x.sorted_by(f)` on any receiver that has it: the elements as a fresh
// Array (culebra_runtime_seq_to_array), ordered by `f`; the receiver is
// untouched, so it chains. The callback is checked before the walk starts,
// so a bad one leaves an iterator undrained.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_seq_sorted_by(
    int8_t t, int64_t d, int8_t fn_tag, int64_t fn_data, bool reverse,
    int64_t line, int64_t col) {
  JitHofCallback fn(fn_tag, fn_data, 1, "sorted_by", "f", line, col);
  _ArraySnapshot elems(culebra_runtime_seq_to_array(t, d),
                       _ArraySnapshot::Adopt{});
  auto perm = _keyed_sort(elems, fn, reverse, line, col);
  _apply_sort_permutation(elems.arr, perm);  // the copy is the result
  return elems.release();
}

// Keyless natural-order sort (in place). Elements compare by `<`'s own rule,
// which honors an Object's __lt__/cmp (so a Path array sorts) and throws for
// incomparable operands. It borrows (no ref consumed), so the array's
// elements stay owned by `arr` on the type-error edge too.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_sort(
    JitArray* arr, bool reverse, int64_t line, int64_t col) {
  if (culebra::ordering_unobservable(arr->items, arr->items + arr->size,
                                     _orderable_kind)) {
    std::stable_sort(arr->items, arr->items + arr->size,
                     [reverse, line, col](const JitValue& a,
                                          const JitValue& b) {
                       return _culebra_value_less(reverse ? b : a,
                                                  reverse ? a : b, line, col);
                     });
    return;
  }
  // Observable: a `__lt__` / `cmp` runs, so compare over a snapshot.
  _ArraySnapshot elems(arr);
  auto perm = culebra::stable_sort_permutation(
      elems.size(), [&](size_t a, size_t b) {
        return _culebra_value_less(elems[reverse ? b : a],
                                   elems[reverse ? a : b], line, col);
      });
  _require_unchanged_during(arr, elems, "sort", line, col);
  _apply_sort_permutation(arr, perm);
}

// `x.sorted()` on any receiver that has it: the elements as a fresh Array
// (culebra_runtime_seq_to_array), sorted in place.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_seq_sorted(
    int8_t t, int64_t d, bool reverse, int64_t line, int64_t col) {
  auto* out = culebra_runtime_seq_to_array(t, d);
  JitOwnedVal out_guard{TAG_ARRAY, reinterpret_cast<int64_t>(out)};
  culebra_runtime_array_sort(out, reverse, line, col);
  out_guard.consume();
  return out;
}

// reduce returns the final accumulator via out-params (avoids relying on
// cross-language struct-return ABI).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_reduce(
    JitArray* arr, int8_t init_tag, int64_t init_data, int8_t fn_tag,
    int64_t fn_data, int64_t line, int64_t col, int8_t* out_tag,
    int64_t* out_data) {
  // Codegen consumed the seed into this call (`+1` transferred). The callback
  // validation below throws before the seed is used, so own it across the
  // construction and release it on that throw; on success `.consume()` hands
  // it back to `acc` (consumed by the first fold step, or returned as-is for an
  // empty array). Declared first so a JitHofCallback ctor throw runs its dtor.
  JitOwnedVal init_guard{init_tag, init_data};
  JitHofCallback fn(fn_tag, fn_data, 2, "reduce", "f", line, col);
  init_guard.consume();
  JitValue acc = {init_tag, init_data};
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    acc = _culebra_invoke2_at(fn, acc, e, line, col);
  }
  *out_tag = acc.tag;
  *out_data = acc.data;
}

// Eager Array variants of sum/product/min/max. Same semantics as the
// iterator methods above (Long stays Long, a Float promotes the result,
// min/max return the winning element); empty min/max raise ValueError.
// Elements are borrowed from the Array.

inline JitValue _arr_sum_product(JitArray* arr, bool mul, int64_t line,
                                 int64_t col) {
  _JitNumAcc acc(mul ? 1 : 0);
  for (size_t i = 0; i < arr->size; i++)
    _agg_step(acc, arr->items[i], mul, line, col);
  return acc.value();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_sum(
    JitArray* arr, int64_t line, int64_t col) {
  return _arr_sum_product(arr, false, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_product(
    JitArray* arr, int64_t line, int64_t col) {
  return _arr_sum_product(arr, true, line, col);
}

// The running best and its challenger are held owned across the comparison:
// an element's `cmp` may pop either from the Array. A leading run of one
// orderable class reaches no such method (what ordering_unobservable says of
// a sort), so those compare where they sit and the holding starts after it.
inline JitValue _arr_minmax(JitArray* arr, bool want_max, const char* what,
                            int64_t line, int64_t col) {
  if (arr->size == 0) {
    throw culebra::CulebraError(
        "ValueError", std::string(what) + " of empty Array", line, col);
  }
  size_t at = 0, i = 1;
  if (const int kind = _orderable_kind(arr->items[0])) {
    JitValue run_best = arr->items[0];
    for (; i < arr->size && _orderable_kind(arr->items[i]) == kind; i++) {
      if (_beats(arr->items[i], run_best, want_max, line, col)) {
        at = i;
        run_best = arr->items[i];
      }
    }
  }
  auto best = _held_element(arr, at);
  for (; i < arr->size; i++) {
    auto cand = _held_element(arr, i);
    if (_beats(cand.borrow(), best.borrow(), want_max, line, col))
      best = std::move(cand);   // releases the old best
  }
  return best.consume();  // +1 for the caller
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_min(
    JitArray* arr, int64_t line, int64_t col) {
  return _arr_minmax(arr, false, "min", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_max(
    JitArray* arr, int64_t line, int64_t col) {
  return _arr_minmax(arr, true, "max", line, col);
}

// Keyed twin of _arr_minmax. The running best is held owned across the key
// calls (the callback may pop it from the Array), and so is its key.
inline JitValue _arr_minmax_by(JitArray* arr, int8_t ft, int64_t fd,
                               bool want_max, const char* what,
                               int64_t line, int64_t col) {
  JitHofCallback fn(ft, fd, 1, what, "f", line, col);
  if (arr->size == 0) {
    throw culebra::CulebraError(
        "ValueError", std::string(what) + " of empty Array", line, col);
  }
  auto best = _held_element(arr, 0);
  JitOwnedVal bestk = _minmax_key(fn, best.borrow(), line, col);
  for (size_t i = 1; i < arr->size; i++) {
    auto cand = _held_element(arr, i);
    JitOwnedVal k = _minmax_key(fn, cand.borrow(), line, col);
    if (_beats(k.borrow(), bestk.borrow(), want_max, line, col)) {
      best = std::move(cand);   // releases the old best
      bestk = std::move(k);
    }
  }
  return best.consume();  // +1 for the caller
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_min_by(
    JitArray* arr, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  return _arr_minmax_by(arr, ft, fd, false, "min_by", line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_array_max_by(
    JitArray* arr, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  return _arr_minmax_by(arr, ft, fd, true, "max_by", line, col);
}

// Length in UTF-8 bytes of the next scalar at `offset`, as
// culebra::utf8_scalar_len splits it; 0 once `offset >= len`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_utf8_scalar_len(
    const char* s, int64_t offset, int64_t len) {
  if (offset >= len) return 0;
  return culebra::utf8_scalar_len(std::string_view(s, len), offset);
}

// Heap-copy `scalar_len` bytes from `s + offset` into a new String.
// Used by JIT for-in over String to yield one-scalar Strings.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_scalar_at(
    const char* s, int64_t offset, int64_t scalar_len) {
  return _culebra_heap_str(std::string_view(s + offset,
                                            static_cast<size_t>(scalar_len)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_str_size(const char* s) {
  return static_cast<int64_t>(_str_len(s));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_upper(
    const char* s) {
  return _culebra_heap_str(culebra::str_upper(_str_sv(s)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_lower(
    const char* s) {
  return _culebra_heap_str(culebra::str_lower(_str_sv(s)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_capitalize(
    const char* s) {
  return _culebra_heap_str(culebra::str_capitalize(_str_sv(s)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_title(
    const char* s) {
  return _culebra_heap_str(culebra::str_title(_str_sv(s)));
}

// `s.normalize(form)` — shares culebra::str_normalize with the interp,
// including its unknown-form ValueError (positioned at the call site).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_normalize(
    const char* s, const char* form, int64_t line, int64_t col) {
  return _culebra_heap_str(culebra::str_normalize(
      _str_sv(s), _str_sv(form), static_cast<long>(line),
      static_cast<long>(col)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_reverse(
    const char* s) {
  return _culebra_heap_str(culebra::str_reverse(_str_sv(s)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_str_eq_ignore_case(
    const char* s, const char* other) {
  return culebra::str_eq_ignore_case(_str_sv(s), _str_sv(other));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_str_index_of(
    const char* s, const char* sub, int64_t start) {
  return culebra::str_index_of(_str_sv(s), _str_sv(sub), start);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_str_last_index_of(
    const char* s, const char* sub) {
  return culebra::str_last_index_of(_str_sv(s), _str_sv(sub));
}

// `s.byte_at(i)` — the byte at offset `i` (0-255), a negative `i` counting
// from the end as `a[i]` does, and the subscript's IndexError past either end.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_str_byte_at(
    int8_t tag, int64_t data, int64_t i, int64_t line, int64_t col) {
  auto s = _culebra_str_view(tag, data);
  return static_cast<unsigned char>(s[culebra::resolve_position_index(
      i, s.size(), /*allow_end=*/false, line, col)]);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_strip_prefix(
    const char* s, const char* prefix) {
  return _culebra_heap_str(
      std::string(culebra::str_strip_prefix(_str_sv(s), _str_sv(prefix))));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_strip_suffix(
    const char* s, const char* suffix) {
  return _culebra_heap_str(
      std::string(culebra::str_strip_suffix(_str_sv(s), _str_sv(suffix))));
}

// The `is_*` family — one entry point with a selector, so the five share a
// declaration and a lowering arm instead of five near-identical ones.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_str_is_class(
    const char* s, int64_t which) {
  auto sv = _str_sv(s);
  switch (which) {
    case 0: return culebra::str_is_digit(sv);
    case 1: return culebra::str_is_alpha(sv);
    case 2: return culebra::str_is_alnum(sv);
    case 3: return culebra::str_is_space(sv);
    default: return culebra::str_is_ascii(sv);
  }
}

// `s.repeat(n)` — shares culebra::str_repeat with the interp, including its
// negative-n / oversize ValueErrors (positioned at the call site).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_repeat(
    const char* s, int64_t n, int64_t line, int64_t col) {
  return _culebra_heap_str(culebra::str_repeat(
      _str_sv(s), n, static_cast<long>(line), static_cast<long>(col)));
}

// `s.truncate(max, ellipsis)` — shares culebra::str_truncate with the
// interp, including its negative-max / ellipsis-too-long ValueErrors
// (positioned at the call site).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_truncate(
    const char* s, int64_t max, const char* ellipsis, int64_t line,
    int64_t col) {
  return _culebra_heap_str(culebra::str_truncate(
      _str_sv(s), max, _str_sv(ellipsis), static_cast<long>(line),
      static_cast<long>(col)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_str_count(
    const char* s, const char* sub) {
  return culebra::str_count(_str_sv(s), _str_sv(sub));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_trim(
    const char* s) {
  return _culebra_heap_str(culebra::str_trim(_str_sv(s), "", true, true));
}

// `s.tr(from, to)` — per-scalar translation; shares culebra::str_tr with
// the interp so both backends agree byte-for-byte.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_tr(
    const char* s, const char* from, const char* to) {
  return _culebra_heap_str(
      culebra::str_tr(_str_sv(s), _str_sv(from), _str_sv(to)));
}

// `s.trim_start(chars)` / `s.trim_end(chars)` — empty `chars` trims Unicode
// whitespace. Shares culebra::str_trim with the interp.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_trim_start(
    const char* s, const char* chars) {
  return _culebra_heap_str(
      culebra::str_trim(_str_sv(s), _str_sv(chars), true, false));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_trim_end(
    const char* s, const char* chars) {
  return _culebra_heap_str(
      culebra::str_trim(_str_sv(s), _str_sv(chars), false, true));
}

// `s.split(sep, limit)` / `s.rsplit(sep, limit)` — `limit` 0 is uncapped
// (the default) and a negative one is a ValueError. Shares
// culebra::str_split_pieces with the interp so the pieces, and the order
// `rsplit` fills them in, agree.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_str_split(
    const char* s, const char* sep, int64_t limit, bool from_right,
    int64_t line, int64_t col) {
  if (limit < 0) {
    throw culebra::CulebraError("ValueError",
                                "split() limit must not be negative",
                                static_cast<long>(line),
                                static_cast<long>(col));
  }
  auto* r = culebra_runtime_array_new();
  for (auto piece :
       culebra::str_split_pieces(_str_sv(s), _str_sv(sep), limit, from_right)) {
    auto* v = _culebra_heap_view(piece.data(), piece.size(), s);
    culebra_runtime_array_push(r, TAG_STRINGVIEW, reinterpret_cast<int64_t>(v));
  }
  return r;
}

// `s.split_whitespace()` — runs of Unicode whitespace, no empty pieces.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray*
culebra_runtime_str_split_whitespace(const char* s) {
  auto* r = culebra_runtime_array_new();
  for (auto piece : culebra::str_split_whitespace(_str_sv(s))) {
    auto* v = _culebra_heap_view(piece.data(), piece.size(), s);
    culebra_runtime_array_push(r, TAG_STRINGVIEW, reinterpret_cast<int64_t>(v));
  }
  return r;
}

// `s.lines()` — Array<StringView> over the receiver's bytes, same boundaries
// as culebra::str_lines (and so as File.lines()). Views borrow `s`, like split.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_str_lines(
    const char* s) {
  auto* r = culebra_runtime_array_new();
  for (auto piece : culebra::str_lines(_str_sv(s))) {
    auto* v = _culebra_heap_view(piece.data(), piece.size(), s);
    culebra_runtime_array_push(r, TAG_STRINGVIEW, reinterpret_cast<int64_t>(v));
  }
  return r;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_str_contains(
    const char* s, const char* sub) {
  return _str_sv(s).find(_str_sv(sub)) != std::string_view::npos;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_str_starts_with(
    const char* s, const char* prefix) {
  return _str_sv(s).starts_with(_str_sv(prefix));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_str_ends_with(
    const char* s, const char* suffix) {
  return _str_sv(s).ends_with(_str_sv(suffix));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_str_slice(
    const char* s, int64_t start, int64_t end) {
  int64_t size = static_cast<int64_t>(_str_len(s));
  if (start < 0) start += size;
  if (end < 0) end += size;
  if (start < 0) start = 0;
  if (start > size) start = size;
  if (end < start) end = start;
  if (end > size) end = size;
  return _culebra_heap_str(
      std::string_view(s + start, static_cast<size_t>(end - start)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitStringView*
culebra_runtime_strlike_view(int8_t tag, int64_t data) {
  auto sv = _culebra_str_view(tag, data);
  return _culebra_heap_view(sv.data(), sv.size(), _view_owner_base(tag, data));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitStringView*
culebra_runtime_strlike_slice_view(int8_t tag, int64_t data,
                                   int64_t start, int64_t end) {
  auto sv = _culebra_str_view(tag, data);
  int64_t size = static_cast<int64_t>(sv.size());
  if (start < 0) start += size;
  if (end < 0) end += size;
  if (start < 0) start = 0;
  if (start > size) start = size;
  if (end < start) end = start;
  if (end > size) end = size;
  return _culebra_heap_view(sv.data() + start,
                            static_cast<size_t>(end - start),
                            _view_owner_base(tag, data));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char*
culebra_runtime_strlike_to_cstr(int8_t tag, int64_t data) {
  if (tag == TAG_STRING) return reinterpret_cast<const char*>(data);
  auto* v = reinterpret_cast<const JitStringView*>(data);
  return _culebra_heap_str(std::string_view(v->ptr, v->len));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_pop(
    JitArray* arr, int8_t* out_tag, int64_t* out_data) {
  if (arr->size == 0) {
    *out_tag = 0;
    *out_data = 0;
    return;
  }
  auto& last = arr->items[arr->size - 1];
  *out_tag = last.tag;
  *out_data = last.data;
  arr->size--;
}

// Slice with negative indices and clamping. Returns a new array with retained
// elements (independent refcount).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_slice2(
    JitArray* src, int64_t start, int64_t end) {
  int64_t size = static_cast<int64_t>(src->size);
  if (start < 0) start += size;
  if (end < 0) end += size;
  if (start < 0) start = 0;
  if (start > size) start = size;
  if (end < start) end = start;
  if (end > size) end = size;
  auto* r = culebra_runtime_array_new();
  for (int64_t i = start; i < end; i++) {
    auto& e = src->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    culebra_runtime_array_push(r, e.tag, e.data);
  }
  return r;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_array_join(
    JitArray* arr, const char* sep) {
  std::string out;
  for (size_t i = 0; i < arr->size; i++) {
    if (i > 0) out += sep;
    auto tag = arr->items[i].tag;
    auto data = arr->items[i].data;
    if (tag == TAG_STRING || tag == TAG_STRINGVIEW) {
      out += _culebra_str_view(tag, data);
    } else {
      out += _culebra_value_to_str_impl(tag, data);
    }
  }
  return _culebra_heap_str(out);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_array_index_of(
    JitArray* arr, int8_t tag, int64_t data) {
  for (size_t i = 0; i < arr->size; i++) {
    if (_culebra_value_equal(arr->items[i].tag, arr->items[i].data, tag, data))
      return static_cast<int64_t>(i);
  }
  return -1;
}

// `a.last_index_of(x)`: the last index whose element is `== x`, else -1.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_array_last_index_of(
    JitArray* arr, int8_t tag, int64_t data) {
  for (size_t i = arr->size; i > 0;) {
    // An `__eq__` may have shrunk the Array: go on from its end as it is now.
    i = std::min(i, arr->size);
    if (i-- == 0) break;
    if (_culebra_value_equal(arr->items[i].tag, arr->items[i].data, tag, data))
      return static_cast<int64_t>(i);
  }
  return -1;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_array_contains(
    JitArray* arr, int8_t tag, int64_t data) {
  return culebra_runtime_array_index_of(arr, tag, data) >= 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_reverse(JitArray* arr) {
  if (arr->size < 2) return;
  for (size_t i = 0, j = arr->size - 1; i < j; i++, j--) {
    auto tmp = arr->items[i];
    arr->items[i] = arr->items[j];
    arr->items[j] = tmp;
  }
}

// `a.reversed()`: a fresh Array of the elements, last first; the receiver
// stays as it was (`reverse()` is the in-place one).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_reversed(
    JitArray* arr) {
  auto* out = culebra_runtime_array_new_reserved(static_cast<int64_t>(arr->size));
  for (size_t i = arr->size; i-- > 0;) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    culebra_runtime_array_push(out, e.tag, e.data);  // absorbs the +1
  }
  return out;
}

// `a.clear()`: the Array emptied in place. It is empty before any element
// goes, as a slot is replaced before its old value is released
// (_jit_replace_value): a `drop` the release runs may reach the Array, and
// what it pushes stays.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_array_clear(
    JitArray* arr) {
  std::vector<JitValue> gone(arr->items, arr->items + arr->size);
  arr->size = 0;
  for (auto v : gone) _culebra_value_release_impl(v.tag, v.data);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_object_keys(
    JitObject* obj) {
  auto* r = culebra_runtime_array_new();
  // Walk key_order when populated so String and non-String keys come
  // out interleaved in insertion order. Fall back to the shape walk
  // for objects built via direct slot append (class instances).
  if (obj->key_order && !obj->key_order->empty()) {
    for (auto& k : *obj->key_order) {
      culebra_runtime_value_retain(k.value().tag, k.value().data);
      culebra_runtime_array_push(r, k.value().tag, k.value().data);
    }
    return r;
  }
  for (size_t i = 0; obj->shape && i < obj->prop_size(); i++) {
    auto k = obj->prop_name(i);
    auto* buf = _culebra_heap_str(k);
    culebra_runtime_array_push(r, TAG_STRING, reinterpret_cast<int64_t>(buf));
  }
  return r;
}

// True if a TAG_OBJECT receiver is a Shared.new view (the O(1) flag).
// Lets compile_user_method_over_builtin route every builtin-named method
// on a view to the interp's "read the field, then fail to call it" path
// instead of running the builtin.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_is_shared_val(
    int64_t data) {
  return reinterpret_cast<JitObject*>(data)->is_shared_val ? 1 : 0;
}

// `??=`'s upfront receiver-kind guard for a TAG_OBJECT lval, in one call
// instead of asking for an array view / a Shared view / a SharedBuffer / a
// record view separately — mirrors the single-call style
// object_get_any / object_set_any already use for these same flags in
// their own C++ bodies (rt_fixed.inc.h). None of `??=`'s receiver kinds have
// a clean `nil` sentinel to coalesce against (a packed scalar can't read
// back as nil; Shared.new is unconditionally immutable), so each is
// rejected outright before the plain-dict/class-instance path runs.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_nc_receiver_kind(
    int64_t data) {
  auto* obj = reinterpret_cast<JitObject*>(data);
  if (_jit_array_view(obj)) return 1;
  if (obj->is_shared_val) return 2;
  if (obj->is_shared_buffer) return 3;
  if (_jit_record_view(obj)) return 4;
  return 0;
}

// The read half of `o.k op= v` (Op::PropWr): the cache miss of the executor
// and the JIT alike. The Shared-view reject runs ahead of the existence
// check (the interp's order) at the statement; the miss anchors at the DOT
// node (`dot_pos`, packed). The value comes back borrowed.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_prop_wr(
    JitObject* obj, const char* key, JitPropIC* ic, int64_t line, int64_t col,
    int64_t dot_pos) {
  int8_t kind =
      culebra_runtime_nc_receiver_kind(reinterpret_cast<int64_t>(obj));
  if (kind == 2)
    culebra_runtime_throw_error("ImmutableError", "Shared values are immutable",
                                line, col);
  // An own slot of a receiver that is no view answers presence and value in
  // one lookup. Only this arm primes the site, so its cache holds a plain
  // Object's shape, which no view shares: the JIT's shape test is enough.
  if (kind == 0) {
    auto idx = obj->find_slot(JitKeyName::source(key));
    if (idx != static_cast<size_t>(-1)) {
      ic->prime_own(obj->shape, idx);
      return obj->slots[idx].value;
    }
  }
  if (!culebra_runtime_object_has(obj, key)) {
    auto [dline, dcol] = _jit_unpack_pos(dot_pos);
    culebra::throw_compound_missing_property_at(dline, dcol);
  }
  JitPropIC unprimed{};
  return culebra_runtime_object_get_ic(obj, key, &unprimed, line, col);
}

// True if a TAG_OBJECT receiver is a builtin stdlib namespace (IO, Sys, ...).
// A namespace answers every member itself — an unknown one is an AttributeError
// (culebra_runtime_prop_get), never a UFCS candidate — so the builtin-receiver
// test claims all of them.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int8_t culebra_runtime_is_namespace(
    int64_t data) {
  return reinterpret_cast<JitObject*>(data)->is_namespace ? 1 : 0;
}

// A Shared.new view exposes only its own reader methods (`get` is one, so the
// gate never brings a view to the dict's). A dict builtin it lacks
// (`remove`/`get_or_put`) compiled against the view must behave
// like the interp: the name reads from the frozen tree (functions can't
// be in a tree, so the result is data or nil) and calling that fails —
// reproduce that exact TypeError instead of running the builtin (which
// would otherwise read or even MUTATE the handle's marker slots).
[[noreturn]] inline void _jit_shared_val_builtin_reject(JitObject* obj,
                                                        const char* name,
                                                        int64_t line,
                                                        int64_t col) {
  JitValue v = culebra::_jit_shared_val_prop(obj, name, line, col);
  const char* got = _culebra_tag_name(v.tag);
  _culebra_value_release_impl(v.tag, v.data);
  throw culebra::CulebraError(
      "TypeError", culebra::type_mismatch_message("Function", got),
      line, col);
}

// Removes the slot named `key`, every byte of it; the C ABI's
// culebra_runtime_object_remove hands over a name codegen spelled.
inline void _jit_object_remove(JitObject* obj, JitKeyName key) {
  if (obj->is_shared_val) _jit_shared_val_builtin_reject(obj, "remove", 0, 0);
  // The other direction of a `@value` instance's frozen field set: dropping a
  // field would break the fixed shape the contract exists to guarantee, so it
  // is refused for the same reason an add is (positionless, like the reject
  // above — the call site backfills).
  if (obj->frozen || obj->module_loading)
    throw culebra::CulebraError(
        "ImmutableError",
        culebra::format("cannot remove property '{}' from {}", key.view(),
                        _jit_closed_noun(obj)));
  auto idx = obj->find_slot(key);
  if (idx == static_cast<size_t>(-1)) return;
  // A declared field's type is a contract a reader may trust
  // (docs/language.md §10), and a field that can vanish is no contract at
  // all — the same reason the frozen check above refuses one.
  if (obj->shape && obj->shape->type_at(idx) != culebra::FieldType::Any)
    throw culebra::CulebraError(
        "ImmutableError",
        culebra::format("cannot remove declared field '{}'", key.view()));
  _culebra_value_release_impl(obj->slots[idx].value.tag,
                              obj->slots[idx].value.data);
  obj->erase(key);
  if (key.view() == culebra::kDropHook) _jit_owned_unbind_drop(obj);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_object_remove(
    JitObject* obj, const char* key) {
  _jit_object_remove(obj, JitKeyName::source(key));
}

// Whether `key_order`, once it exists, names every key the object holds and
// no other: what a removal must leave behind.
inline bool _jit_key_order_whole(const JitObject* obj) {
  return !obj->key_order ||
         obj->key_order->size() ==
             obj->prop_size() +
                 (obj->non_string_props ? obj->non_string_props->size() : 0);
}

// Drop a sidecar key from `key_order` (JitObject::erase drops a String
// key's): by the very value the sidecar stored (the two hold the same key),
// so no user `eq` runs. A refcounted (Tuple) key holds a +1 there.
inline void _key_order_erase(JitObject* obj, const JitValue& key) {
  if (obj->drop_order_entry(key) && _is_refcounted_value_tag(key.tag))
    _culebra_value_release_impl(key.tag, key.data);
}

// dict.get(key, fallback): read-only. Returns the stored value (retained +1)
// for `key`, else `fallback`. Never mutates the object. Consumes the key's +1
// and, on a hit, the fallback's +1 — mirroring the interp builtin's ownership.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_object_get_default(
    JitObject* obj, int8_t kt, int64_t kd, int8_t ft, int64_t fd,
    int64_t line, int64_t col) {
  // A view answers `get` itself, ahead of this. Should one arrive all the
  // same, its slots are not entries to read.
  if (obj->is_shared_val) {
    _culebra_value_release_impl(ft, fd);
    if (kt != TAG_STRING) _culebra_value_release_impl(kt, kd);
    _jit_shared_val_builtin_reject(obj, "get", line, col);
  }
  (void)line;
  (void)col;
  bool found = false;
  JitValue stored{TAG_NIL, 0};
  if (auto name = _jit_key_name(kt, kd)) {
    auto idx = obj->find_slot(*name);
    if (idx != static_cast<size_t>(-1)) {
      stored = obj->slots[idx].value;
      found = true;
    }
  } else {
    // An unhashable key raises from the lookup; the key and the fallback
    // are this call's to release on that exit too.
    JitUnwindRelease guard{JitValue{kt, kd}, JitValue{ft, fd}};
    if (auto* entry = _jit_sidecar_find(obj, {kt, kd})) {
      stored = entry->second.value;
      found = true;
    }
  }
  // The value is the caller's before the key goes: letting go of a key can
  // run its `drop`, which may take this very entry out.
  if (found) culebra_runtime_value_retain(stored.tag, stored.data);
  // Release the key once: no-op for a String, a view or a Long, frees a
  // refcounted (e.g. Tuple) key.
  _culebra_value_release_impl(kt, kd);
  if (found) {
    _culebra_value_release_impl(ft, fd);  // fallback unused
    return stored;
  }
  return JitValue{ft, fd};  // transfer the fallback's +1 to the caller
}

// dict.get_or_put(key, init): return the value for `key`; on a miss, store
// `init` and return it (sharing storage, so the accumulator idiom
// `d.get_or_put(k, || []).push(x)` grows the dict's array). `init` is invoked
// lazily when it is a function — only a miss pays for it.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_object_get_or_put(
    JitObject* obj, int8_t kt, int64_t kd, int8_t it_tag, int64_t it_data,
    int64_t line, int64_t col) {
  if (obj->is_shared_val) {
    _culebra_value_release_impl(it_tag, it_data);
    if (kt != TAG_STRING) _culebra_value_release_impl(kt, kd);
    _jit_shared_val_builtin_reject(obj, "get_or_put", line, col);
  }
  bool found = false;
  JitValue stored{TAG_NIL, 0};
  std::optional<JitHashedKey> hashed;  // a non-String key, for the store too
  auto name = _jit_key_name(kt, kd);
  if (name) {
    auto idx = obj->find_slot(*name);
    if (idx != static_cast<size_t>(-1)) {
      stored = obj->slots[idx].value;
      found = true;
    }
  } else {
    // An unhashable key raises from the lookup; the key and the init are
    // this call's to release on that exit too.
    JitUnwindRelease guard{JitValue{kt, kd}, JitValue{it_tag, it_data}};
    hashed = JitHashedKey::of({kt, kd});
    if (auto* entry = _jit_sidecar_at(obj, *hashed)) {
      stored = entry->second.value;
      found = true;
    }
  }
  if (found) {
    culebra_runtime_value_retain(stored.tag, stored.data);
    _culebra_value_release_impl(it_tag, it_data);  // init unused
    _culebra_value_release_impl(kt, kd);           // release key; no-op for String/Long
    return stored;
  }
  // Miss: the key's `+1` is owned by the slot store at the bottom (a String
  // key is not refcounted — see object_set_any), and the init thunk between
  // here and there can raise. Hold it so a Tuple key can't strand.
  JitOwnedVal key_guard(kt == TAG_STRING ? JitValue{TAG_NIL, 0}
                                         : JitValue{kt, kd});
  // Evaluate init lazily when it is a function (zero-arg thunk).
  JitValue v;
  if (it_tag == TAG_FUNC) {
    // The thunk can raise — a callee with a required parameter
    // (`d.get_or_put(k, |a| a)`), or a throwing body — and a tail release
    // would sit past that edge. RAII so the closure dies exactly once either
    // way.
    // No receiver, as the higher-order helpers call theirs: a thunk written
    // in a method reads that method's `self`.
    JitOwnedVal init_guard(JitValue{it_tag, it_data});
    v = culebra_runtime_call_with_kwargs(
        reinterpret_cast<JitClosure*>(it_data), TAG_NO_SELF, int64_t{0}, 0,
        nullptr, 0, nullptr, nullptr, 0, nullptr, line, col);
  } else {
    v = JitValue{it_tag, it_data};  // use as-is (already +1)
  }
  // Two refs: one consumed by the slot store, one returned to the caller.
  // Mutable slot, matching a normal runtime-inserted dict entry (`d[k] = v`).
  // The store owns both the key and the slot's ref on every exit, including
  // its own throw (`d.get_or_put([1, 2], …)` is an unhashable key), so hand
  // those over and keep only the caller's ref under RAII.
  JitOwnedVal ret_guard(v);
  culebra_runtime_value_retain(v.tag, v.data);
  key_guard.consume();
  // The store reuses the name and the hash the lookup computed.
  _jit_object_set_any(obj, name, kt, kd, hashed, /*mut*/ true, v.tag, v.data,
                      line, col, /*is_init*/ false);
  return ret_guard.consume();
}

// Generic remove. String keys go through the shape (TAG_STRING data
// is a borrowed cstring, no refcount to manage); non-String keys go
// through the sidecar, where the caller's +1 to the lookup key is
// consumed, and the entry is erased before the stored key's +1 and its
// value's are released. `_key_order_erase` drops the key_order entry's +1.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_object_remove_any(
    JitObject* obj, int8_t tag, int64_t data, int64_t line, int64_t col) {
  // A Shared view's entries are not this heap's, and a handle has none (a
  // Listener's address is the runtime's): the key is released, then refused.
  if (_jit_is_handle(obj)) {
    if (tag != TAG_STRING) _culebra_value_release_impl(tag, data);
    if (obj->is_shared_val)
      _jit_shared_val_builtin_reject(obj, "remove", line, col);
    _jit_handle_refuse_field(obj, "remove", line, col);
  }
  // Every normal exit below releases the key, so the unwind edges owe the same
  // — and hashing it is exactly where an unhashable key raises
  // (`({a: 1}).remove([1])` stranded the array otherwise). Armed after the
  // refusals above, which release the key themselves.
  JitUnwindRelease key_guard{JitValue{tag, data}};
  if (auto name = _jit_key_name(tag, data)) {
    if (obj->find_slot(*name) != static_cast<size_t>(-1)) {
      _jit_object_remove(obj, *name);
      assert(_jit_key_order_whole(obj));
    }
    return;
  }
  JitValue key{tag, data};
  auto found =
      _jit_at_pos(line, col, [&] { return _jit_sidecar_find(obj, key); });
  if (!found) {
    _culebra_value_release_impl(tag, data);
    return;
  }
  JitValue stored = found->first.value();
  JitValue value = found->second.value;
  obj->non_string_props->erase(found);
  _key_order_erase(obj, stored);
  assert(_jit_key_order_whole(obj));
  _culebra_value_release_impl(value.tag, value.data);
  _culebra_value_release_impl(stored.tag, stored.data);
  _culebra_value_release_impl(tag, data);
}

}  // extern "C" (close briefly for C++ impl helpers)

// --- to_set / group_by / partition ---------------------------------------
//
// Each is written once over an element source. A source hands `emit` a value
// that already carries a +1, so every sink below simply consumes it (stores
// it or lets a guard release it) without caring which receiver it came from:
// the Array source retains each borrowed element, the iterator source passes
// the +1 its pull produced.

template <typename Emit>
inline void _each_of_jit_array(JitArray* arr, Emit emit) {
  for (size_t i = 0; i < arr->size; i++) {
    auto e = arr->items[i];
    culebra_runtime_value_retain(e.tag, e.data);
    emit(e);
  }
}

// The drive is built by the ENTRY POINT (after the callback type precheck,
// before the sink's arity check) so the dispose boundary matches the interp:
// a non-callable callback reports without disposing, a wrong-arity one
// disposes via the drive's dtor.
template <typename Emit>
inline void _each_of_jit_iter(JitIterDrive& drive, Emit emit) {
  while (auto v = drive.next()) emit(v->consume());
  // finish() before returning into the sink's consume/handoff: the sink's
  // own accumulator guard is still armed, so a throwing dispose frees it.
  drive.finish();
}

// Duplicates collapse; first-seen order is kept. set_add consumes each +1 on
// every exit, an unhashable element's throw included.
template <typename Each>
inline JitSet* _collect_set_jit(Each each, int64_t line, int64_t col) {
  auto* out = culebra_runtime_set_new();
  JitOwnedVal out_guard(JitValue{TAG_SET, reinterpret_cast<int64_t>(out)});
  each([&](JitValue v) {
    _jit_at_pos(line, col, [&] {
      culebra_runtime_set_add(out, v.tag, v.data);
      return 0;
    });
  });
  out_guard.consume();
  return out;
}

// `(key, value)` pairs into an Object. Keys keep first-seen order and a
// repeat overwrites in place (is_init, matching the interp's `initialize`);
// entries are mutable, like a runtime-inserted dict entry. The hashability
// check runs before either half is handed off, so an unhashable key strands
// nothing.
template <typename Each>
inline JitObject* _collect_to_object_jit(Each each, int64_t line, int64_t col) {
  auto* out = culebra_runtime_object_new();
  JitOwnedVal out_guard(JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(out)});
  each([&](JitValue v) {
    JitOwnedVal vg(v);
    auto* pair =
        v.tag == TAG_TUPLE ? reinterpret_cast<JitArray*>(v.data) : nullptr;
    if (pair == nullptr || pair->size != 2) {
      throw culebra::CulebraError(
          "TypeError", "type error: to_object expects (key, value) tuples",
          line, col);
    }
    auto k = pair->items[0];
    auto val = pair->items[1];
    // set_any consumes one ref of each half on every exit, an unhashable
    // key's throw included; the tuple still holds its own.
    culebra_runtime_value_retain(k.tag, k.data);
    culebra_runtime_value_retain(val.tag, val.data);
    culebra_runtime_object_set_any(out, k.tag, k.data, /*mut*/ true,
                                   val.tag, val.data, line, col,
                                   /*is_init*/ true);
  });
  out_guard.consume();
  return out;
}

// Buckets are Arrays in first-seen key order. An unhashable key reports at
// this call site; get_or_put consumes the key and the fresh bucket when it
// does.
template <typename Each>
inline JitObject* _collect_group_by_jit(Each each, int8_t ft, int64_t fd,
                                        int64_t line, int64_t col) {
  JitHofCallback fn(ft, fd, 1, "group_by", "f", line, col);
  auto* out = culebra_runtime_object_new();
  JitOwnedVal out_guard(JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(out)});
  each([&](JitValue v) {
    JitOwnedVal vg(v);
    culebra_runtime_value_retain(v.tag, v.data);  // the call consumes one
    auto k = _culebra_invoke1_at(fn, v, line, col);
    JitOwnedVal kg(k);
    auto* fresh = culebra_runtime_array_new();
    kg.consume();
    // get_or_put consumes the key and the fresh bucket, and hands back the
    // stored bucket with a +1 (the fresh one when this key is new).
    auto bucket = _jit_at_pos(line, col, [&] {
      return culebra_runtime_object_get_or_put(
          out, k.tag, k.data, TAG_ARRAY, reinterpret_cast<int64_t>(fresh),
          line, col);
    });
    JitOwnedVal bg(bucket);
    auto owned = vg.consume();
    culebra_runtime_array_push(reinterpret_cast<JitArray*>(bucket.data),
                               owned.tag, owned.data);
  });
  out_guard.consume();
  return out;
}

// One pass into `(matching, non_matching)`, order preserved in both halves.
template <typename Each>
inline JitArray* _collect_partition_jit(Each each, int8_t pt, int64_t pd,
                                        int64_t line, int64_t col) {
  JitHofCallback fn(pt, pd, 1, "partition", "p", line, col);
  auto* yes = culebra_runtime_array_new();
  JitOwnedVal yg(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(yes)});
  auto* no = culebra_runtime_array_new();
  JitOwnedVal ng(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(no)});
  each([&](JitValue v) {
    JitOwnedVal vg(v);
    culebra_runtime_value_retain(v.tag, v.data);  // the call consumes one
    auto r = _culebra_invoke1_at(fn, v, line, col);
    JitOwnedVal rg(r);
    bool hit = (r.tag == TAG_BOOL || r.tag == TAG_LONG) ? (r.data != 0) : false;
    auto owned = vg.consume();
    culebra_runtime_array_push(hit ? yes : no, owned.tag, owned.data);
  });
  auto* out = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(out, TAG_ARRAY, yg.consume().data);
  culebra_runtime_tuple_push(out, TAG_ARRAY, ng.consume().data);
  return out;
}

// Split `(a, b)` pairs into `(Array of a's, Array of b's)` — the inverse
// of zip. Duck-typed, like the interp: a 2-element Tuple (the general pair
// spelling) or an Object with `first`/`second` (what zip yields) are both
// accepted. Each half is read borrowed out of the pair and retained fresh;
// the pair's own +1 releases when `vg` goes out of scope, same as
// `_collect_to_object_jit`'s tuple.
template <typename Each>
inline JitArray* _collect_unzip_jit(Each each, int64_t line, int64_t col) {
  auto* firsts = culebra_runtime_array_new();
  JitOwnedVal fg(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(firsts)});
  auto* seconds = culebra_runtime_array_new();
  JitOwnedVal sg(JitValue{TAG_ARRAY, reinterpret_cast<int64_t>(seconds)});
  each([&](JitValue v) {
    JitOwnedVal vg(v);
    JitValue a, b;
    const JitObjectEntry* fe = nullptr;
    const JitObjectEntry* se = nullptr;
    auto* pair =
        v.tag == TAG_TUPLE ? reinterpret_cast<JitArray*>(v.data) : nullptr;
    if (v.tag == TAG_OBJECT) {
      auto* obj = reinterpret_cast<JitObject*>(v.data);
      fe = _find_property(obj, "first");
      se = _find_property(obj, "second");
    }
    if (pair != nullptr && pair->size == 2) {
      a = pair->items[0];
      b = pair->items[1];
    } else if (fe != nullptr && se != nullptr) {
      a = fe->value;
      b = se->value;
    } else {
      throw culebra::CulebraError(
          "TypeError",
          "type error: unzip expects (a, b) tuples or {first, second} "
          "objects",
          line, col);
    }
    culebra_runtime_value_retain(a.tag, a.data);
    culebra_runtime_value_retain(b.tag, b.data);
    culebra_runtime_array_push(firsts, a.tag, a.data);
    culebra_runtime_array_push(seconds, b.tag, b.data);
  });
  auto* out = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(out, TAG_ARRAY, fg.consume().data);
  culebra_runtime_tuple_push(out, TAG_ARRAY, sg.consume().data);
  return out;
}

// The six exported entry points; the templates above stay C++.
extern "C" {

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_iter_to_set(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterDrive drive{it, id, line, col};
  return _collect_set_jit(
      [&](auto emit) { _each_of_jit_iter(drive, emit); }, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitSet* culebra_runtime_array_to_set(
    JitArray* arr, int64_t line, int64_t col) {
  return _collect_set_jit(
      [&](auto emit) { _each_of_jit_array(arr, emit); }, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_to_object(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterDrive drive{it, id, line, col};
  return _collect_to_object_jit(
      [&](auto emit) { _each_of_jit_iter(drive, emit); }, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_array_to_object(
    JitArray* arr, int64_t line, int64_t col) {
  return _collect_to_object_jit(
      [&](auto emit) { _each_of_jit_array(arr, emit); }, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_iter_group_by(
    int8_t it, int64_t id, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  _culebra_callback_type_precheck(ft, fd, "f");
  JitIterDrive drive{it, id, line, col, /*held=*/{ft, fd}};
  return _collect_group_by_jit(
      [&](auto emit) { _each_of_jit_iter(drive, emit); }, ft, fd, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_array_group_by(
    JitArray* arr, int8_t ft, int64_t fd, int64_t line, int64_t col) {
  return _collect_group_by_jit(
      [&](auto emit) { _each_of_jit_array(arr, emit); }, ft, fd, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_iter_partition(
    int8_t it, int64_t id, int8_t pt, int64_t pd, int64_t line, int64_t col) {
  _culebra_callback_type_precheck(pt, pd, "p");
  JitIterDrive drive{it, id, line, col, /*held=*/{pt, pd}};
  return _collect_partition_jit(
      [&](auto emit) { _each_of_jit_iter(drive, emit); }, pt, pd, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_partition(
    JitArray* arr, int8_t pt, int64_t pd, int64_t line, int64_t col) {
  return _collect_partition_jit(
      [&](auto emit) { _each_of_jit_array(arr, emit); }, pt, pd, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_iter_unzip(
    int8_t it, int64_t id, int64_t line, int64_t col) {
  JitIterDrive drive{it, id, line, col};
  return _collect_unzip_jit(
      [&](auto emit) { _each_of_jit_iter(drive, emit); }, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_array_unzip(
    JitArray* arr, int64_t line, int64_t col) {
  return _collect_unzip_jit(
      [&](auto emit) { _each_of_jit_array(arr, emit); }, line, col);
}

}  // extern "C"

