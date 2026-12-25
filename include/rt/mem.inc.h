#pragma once

// Reference counting impl helpers, deterministic-drop scope-exit
// resolution, and the rt namespace. (The Windows JIT memory managers that
// used to close this file derive from an LLVM class, so they live in jit.h.)
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.

// --- Reference counting (C++ impl helpers, not extern "C") ---
//
// Only heap-allocated refcounted types have refcount headers:
//   TAG_FUNC (closure), TAG_ARRAY, TAG_OBJECT, and JitCell (internal).
// Strings (TAG_STRING) are NOT refcounted in this implementation and leak.
// Nil/Bool/Long are value types and have no refcount.

inline void _culebra_cell_release(JitCell* c);

// RAII drop: if `o` has a 0-arg `__drop__` Function property (its release
// hook), invoke it with `self` bound to `o` before any child values are
// released. Called from the normal refcount-0 path and from the cycle
// collector. The contract (the hook must be a 0-arg Function) is validated
// at assignment time, so a mis-shaped one is silently skipped here as a
// belt-and-braces check.
//
// The call is an ordinary one: `self` goes to the body's frame at +1, as a
// receiver goes to any callee, and the frame consumes it. This function
// holds a second reference of its own for as long as the body runs, so
// nothing the body releases can free `o` under it (CPython's
// PyObject_CallFinalizerFromDealloc holds one the same way). What the body
// does to the count beyond those two is what it did, and stays: a reference
// to `o` it lets go of — `self.me = nil` breaking its own cycle edge — is
// gone, one it stores somewhere is counted.
//
// Returns whether the body ran. At zero the caller is this object's teardown,
// about to begin: this function's reference then comes off without a release,
// and a count still above zero on return says the body kept the object — the
// caller calls the teardown off.
inline bool _culebra_call_drop_if_present(JitObject* o) {
  if (!o || !o->has_drop) return false;
  if (o->dropped) return false;  // already ran (explicit or backstop)
  if (_jit_drop_suppressed()) return false;  // program exit — no finalizer
  // A Shared view's drop is the runtime's own: there is no body to look up,
  // and nothing it can throw or keep.
  if (o->is_shared_val) {
    o->dropped = true;
    culebra::_jit_shared_val_drop(o);
    return true;
  }
  // Walks proto so class-sugar instances find their inherited hook.
  // Held: a body may replace its own hook slot, whose reference is then
  // the only other one.
  auto cls = _protocol_member(o, culebra::kDropHook);
  if (!cls || cls->arity != 0) return false;

  o->dropped = true;  // set before running: re-entrancy-safe, at-most-once

  // Everywhere but at zero — an explicit release, a scope's exit, the
  // collector's finalize pass — references remain, each caller holding one
  // of its own.
  const bool dying = o->refcount == 0;
  [[maybe_unused]] const bool native = cls->flags & JIT_CLOSURE_NATIVE;
  o->refcount += 2;  // the body's `self`, and this function's
  JitValue self_val{GC_TAG_OBJECT, reinterpret_cast<int64_t>(o)};
  // What the body throws is logged and swallowed (§17), so the rest of the
  // cascade proceeds — but the thrown/pending carriers are globals its
  // `throw` overwrites even when the C++ exception dies here, which would
  // hand the unwind in progress the wrong payload. Save them across the call,
  // as JitIterDrive does for a throwing dispose(); the restore also releases
  // the swallowed payload, since this catch is its handler.
  int8_t saved_flag, saved_tag;
  int64_t saved_data;
  culebra_runtime_save_thrown(&saved_flag, &saved_tag, &saved_data);
  try {
    JitBorrowedCallSite site{0, 0};  // a release, not a call: no site
    auto r = _jit_invoke(cls, self_val, 0, nullptr);
    _culebra_value_release_impl(r.tag, r.data);
  } catch (const culebra::Interrupted&) {
    // A press is not the drop body's error, and this is a release path: the
    // throw would cross whatever is already unwinding. Put it back for the
    // next safepoint, and log nothing -- nothing failed.
    culebra::rearm_interrupt();
  } catch (const CulebraException& e) {
    // Same line the interpreter logs for a user throw (str_display).
    std::cerr << culebra::kDropHook << ": "
              << _culebra_uncaught_display(e.tag, e.data) << std::endl;
  } catch (const std::exception& e) {
    std::cerr << culebra::kDropHook << ": " << e.what() << std::endl;
  } catch (...) {
    std::cerr << culebra::kDropHook << ": unknown error" << std::endl;
  }
  culebra_runtime_restore_thrown(saved_flag, saved_tag, saved_data);
  cls = {};
  // A drop the runtime wrote consumes its `self` like any method, and keeps
  // nothing: one that did not would leave a count here nobody holds.
  assert(!(dying && native) || o->refcount == 1);
  if (dying) --o->refcount;
  else _culebra_value_release_impl(self_val.tag, self_val.data);
  return true;
}

// An explicit release from compiled code (`obj.__drop__()`, or `obj.drop()`
// where takes_drop_guard says so): the at-most-once guard, so the release
// suppresses the automatic one later. Does not consume the receiver
// reference — the caller releases it per the method-call ownership
// convention.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_explicit_drop(
    int8_t tag, int64_t data) {
  if (tag == TAG_OBJECT)
    _culebra_call_drop_if_present(reinterpret_cast<JitObject*>(data));
}

// Whether a call with no arguments is the guard above: `recv.__drop__()`
// on an instance with a release hook, and `recv.drop()` (`via_drop`) on one
// that resolves no `drop` of its own besides. Everything else is an ordinary
// member call. What a declaration binds — a class object, an enum's, a
// namespace — stands outside the instance protocol (§17: a static
// `__drop__` is an ordinary function). The hook is asked for as a Function,
// not by the flag: data under the name registers the object too.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool
culebra_runtime_takes_drop_guard(int8_t tag, int64_t data, bool via_drop) {
  if (tag != TAG_OBJECT) return false;
  auto* o = reinterpret_cast<JitObject*>(data);
  if (o->is_class || o->is_enum || o->is_namespace || !o->has_drop)
    return false;
  if (!o->is_shared_val && !_has_protocol_member(o, culebra::kDropHook))
    return false;
  return !via_drop ||
         !culebra_runtime_object_has_or_trait_default(o, culebra::kDropCall);
}

// --- Deterministic drop: scope-exit resolution ---

// GC backstop finalize (exactly-once backstop, PEP 442
// style): runs once per collection, before any sweep, over the intact
// dead set. Pin every dead struct's refcount first — a drop body that
// breaks its own cycle would otherwise free a sibling ahead of its
// finalize/sweep — then fire each pending `drop`, and take the pins off
// again: the counts are then what the bodies left, which is what the
// collector reads to tell an object a body handed to the living from one
// that is still garbage (gc.h's FinalizeFn). A pin coming off frees nothing —
// an object left at zero is the sweep's. The `dropped` flag keeps the union
// with every other drop path exactly-once. Finalization order within one
// collection is unspecified (matches PEP 442). The suppressed-drop window
// (program exit) is honored inside _culebra_call_drop_if_present.
inline bool _jit_gc_finalize_dead(
    const std::vector<culebra::gc::Heap::Counted>& dead) {
  // All refcounted heap types share the i64 refcount first field. (The heap
  // leaves the traced-only ones out: a String's first bytes are content, a
  // view's its borrowed `ptr`.)
  auto count = [](void* p) -> int64_t& { return *static_cast<int64_t*>(p); };
  for (auto [p, tag] : dead) {
    count(p)++;
    if (tag == GC_TAG_OBJECT) _jit_enum_forget(static_cast<JitObject*>(p));
  }
  bool ran = false;
  for (auto [p, tag] : dead) {
    // has_drop / dropped / suppressed gating lives in
    // _culebra_call_drop_if_present, which holds a reference of its own
    // for the call — the pass consumes none of the dead set's pins.
    if (tag == GC_TAG_OBJECT)
      ran |= _culebra_call_drop_if_present(static_cast<JitObject*>(p));
  }
  for (auto [p, tag] : dead) count(p)--;
  return ran;
}

// One reference a swept object held on a survivor, given back (gc.h's
// ReleaseFn). A cell is the one refcounted type that is not a value.
inline void _jit_gc_release_edge(void* obj, uint8_t tag) {
  if (tag == GC_TAG_CELL) _culebra_cell_release(static_cast<JitCell*>(obj));
  else
    _culebra_value_release_impl(static_cast<int8_t>(tag),
                                reinterpret_cast<int64_t>(obj));
}

// Resolve the owned-stack region registered above `mark` (the scope's
// entry snapshot of next_id, loaded inline). Codegen reaches here only
// when the inline top_stamp check saw a non-empty region, and only
// AFTER the scope's slot release, so anything held only by the
// scope's bindings is already gone (its entry tombstoned by the
// ordinary refcount-0 release — that path stays the primary one and
// keeps its timing). What remains is escaped or cyclic; a localized
// trial deletion (Bacon-Rajan style, mirroring the interp's
// _owned_resolve_ambiguous without the binding credit) decides:
// unreachable from outside the subgraph → drop (newest first — reverse
// creation order, cycle members included); reachable → survives,
// pushed back in original order for the parent scope's region to
// inherit. Closures are walked precisely (captures → cells → values,
// dispatcher → table-held bodies), so a cycle through a resource's own
// closure slot resolves here too; the cycle's memory is still left to
// the backstop collector, which never re-runs a `dropped` body. (The
// interp force-pins a self-captured env instead — whole-env capture
// can't be walked per-variable — so these shapes fire one collect
// later there; the drop count stays symmetric, the timing is not.)
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_owned_scope_exit(int64_t mark_arg) {
  const uint64_t mark = static_cast<uint64_t>(mark_arg);
  auto& stack = _jit_owned_stack();
  auto& st = stack.entries;
  // Common case: nothing registered under this scope. (Compiled code
  // already checked top_stamp <= mark inline; other callers land here.)
  if (st.empty() || st.back().id < mark) return;

  std::vector<JitOwnedStack::Entry> pending;  // newest first
  while (!st.empty() && st.back().id >= mark) {
    auto e = st.back();
    st.pop_back();
    if (!e.obj) continue;          // tombstone: died via release/sweep
    e.obj->owned_idx = -1;         // detached while pending
    if (e.obj->dropped) continue;  // explicit drop already ran
    // Analysis pin (mirrors the interp's OwnedPending::sp lock): an
    // earlier candidate's drop body may break the cycle that keeps a
    // later one alive — without the pin its memory would be freed
    // before we fire (or skip) it. Credited via the seed's explained++.
    e.obj->refcount++;
    pending.push_back(e);
  }
  stack.refresh_top();
  if (pending.empty()) return;

  // Localized trial deletion over the candidates' subgraph. Containers
  // (Object/Array/Tuple/Set) become nodes; every reference occurrence
  // from within the subgraph is "explained". A node with references
  // beyond that is pinned from outside; whatever a pinned node reaches
  // is externally reachable. No user code runs during the analysis, so
  // the refcounts it reads are stable.
  struct Node {
    int64_t use_count = 0;
    long explained = 0;
    std::vector<size_t> out;
  };
  std::vector<Node> nodes;
  std::unordered_map<const void*, size_t> index;
  auto add_node = [&](const void* p, int64_t use_count, bool& fresh) {
    auto [it, inserted] = index.try_emplace(p, nodes.size());
    fresh = inserted;
    if (inserted) nodes.push_back({use_count, 0, {}});
    return it->second;
  };
  constexpr size_t npos = static_cast<size_t>(-1);
  // Runaway guard (mirrors the interp's kNodeBudget): resource graphs
  // are small; if discovery exceeds the budget, bail out and let every
  // candidate survive (safe direction — the backstop covers them).
  constexpr size_t kNodeBudget = 4096;
  bool overflow = false;
  auto walk_value = [&](const JitValue& v, size_t from, auto&& self) -> void {
    if (overflow || nodes.size() > kNodeBudget) {
      overflow = true;
      return;
    }
    switch (v.tag) {
      case TAG_OBJECT:
      case TAG_ARRAY:
      case TAG_TUPLE:
      case TAG_SET:
      case TAG_FUNC:
        break;
      default:
        return;  // primitives / Tensor (no script references inside)
    }
    if (!v.data) return;
    auto* p = reinterpret_cast<void*>(v.data);
    bool fresh;
    // All refcounted heap types share the i64 refcount first field.
    size_t id = add_node(p, *reinterpret_cast<int64_t*>(p), fresh);
    nodes[id].explained++;
    if (from != npos) nodes[from].out.push_back(id);
    if (!fresh) return;
    // A cell is a node and its value its one edge: a closure's capture, and
    // a generator frame's cell slot.
    auto walk_cell = [&](JitCell* cell) {
      bool cell_fresh;
      size_t cid = add_node(cell, cell->refcount, cell_fresh);
      nodes[cid].explained++;
      nodes[id].out.push_back(cid);
      if (cell_fresh) self(cell->value, cid, self);
    };
    switch (v.tag) {
      case TAG_OBJECT: {
        auto* o = reinterpret_cast<JitObject*>(p);
        for (auto& entry : o->slots) self(entry.value, id, self);
        _jit_handle_each_value(o, [&](JitValue& v) { self(v, id, self); });
        // A suspended generator's frame holds what its registers own, so
        // a cycle through one resolves here like any other.
        if (auto* frame = o->generator_frame()) {
          std::vector<JitValue> vals;
          std::vector<JitCell*> cells;
          _jit_gen_frame_edges(frame, vals, cells);
          for (auto& v : vals) self(v, id, self);
          for (auto* cell : cells) walk_cell(cell);
        }
        // Each sidecar's own refs, walked apart as the release cascade drops
        // them: key_order's one per key, the map's one per stored key and
        // one per value. No key is looked up, so none is asked for its `eq`.
        if (o->key_order)
          for (const auto& k : *o->key_order) self(k.value(), id, self);
        if (o->non_string_props) {
          for (const auto& [k, entry] : *o->non_string_props) {
            self(k.value(), id, self);
            self(entry.value, id, self);
          }
        }
        // The proto edge keeps the class meta pinned (its class binding
        // is outside the subgraph, so the meta stays externally
        // reachable and everything it owns survives with it) — following
        // it keeps the counts exact for instance-only cycles.
        if (o->proto()) {
          self(JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(o->proto())}, id,
               self);
          if (auto* cls = o->built_by())
            self(JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(cls)}, id,
                 self);
        }
        if (auto* meta = o->class_meta_of())
          self(JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(meta)}, id, self);
        break;
      }
      case TAG_ARRAY:
      case TAG_TUPLE: {
        auto* a = reinterpret_cast<JitArray*>(p);
        for (size_t i = 0; i < a->size; i++) self(a->items[i], id, self);
        break;
      }
      case TAG_SET: {
        auto* s = reinterpret_cast<JitSet*>(p);
        for (auto& m : s->members) self(m.value(), id, self);
        break;
      }
      case TAG_FUNC: {
        // A closure holds one ref per capture cell; the cell holds one
        // ref to its value. Walking both makes a self-capture cycle
        // (`res.me = fn () { res.id }`: res → closure → cell → res)
        // fully explained, so it drops at scope exit instead of parking
        // for the backstop. Cells share the i64-refcount-first layout.
        auto* c = reinterpret_cast<JitClosure*>(p);
        for (size_t i = 0; i < c->n_captures; i++)
          if (auto* cell = c->captures[i]) walk_cell(cell);
        // A multifn dispatcher owns its overload bodies through the
        // thread-local table (+1 each, invisible to slot walks) — the
        // same edges the mark phase uses.
        if (_jit_is_multifn_dispatcher(c)) {
          std::vector<void*> bodies;
          _jit_multifn_push_bodies(c, bodies);
          for (void* b : bodies)
            self(JitValue{TAG_FUNC, reinterpret_cast<int64_t>(b)}, id, self);
        }
        break;
      }
      default:
        break;
    }
  };

  // Seed: each candidate. The generic walk's explained++ accounts for
  // exactly one reference — our analysis pin above.
  std::vector<size_t> cand_ids(pending.size(), npos);
  for (size_t i = 0; i < pending.size(); i++) {
    walk_value(
        JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(pending[i].obj)}, npos,
        walk_value);
    // Past the budget the walk adds no nodes, so a later candidate may have
    // none; an overflow keeps every candidate anyway.
    if (auto it = index.find(pending[i].obj); it != index.end())
      cand_ids[i] = it->second;
  }

  std::vector<char> reachable(nodes.size(), 0);
  std::vector<size_t> q;
  for (size_t i = 0; i < nodes.size(); i++) {
    if (overflow || nodes[i].use_count > nodes[i].explained) {
      reachable[i] = 1;
      q.push_back(i);
    }
  }
  while (!q.empty()) {
    size_t i = q.back();
    q.pop_back();
    for (size_t t : nodes[i].out) {
      if (!reachable[t]) {
        reachable[t] = 1;
        q.push_back(t);
      }
    }
  }
  auto survives = [&](size_t i) { return overflow || reachable[cand_ids[i]]; };

  // Survivors return first, in original (creation) order, inherited by
  // the parent scope's region — BEFORE any drop fires: a drop body may
  // register new (higher-id) entries, and appending older survivor ids
  // after those would break the stack's id ordering. Then drops fire
  // newest-first on the pre-drop snapshot decisions, and finally the
  // analysis pins come off (the at-most-once `dropped` flag makes any
  // resulting refcount-0 re-entry into drop a no-op).
  for (size_t i = pending.size(); i-- > 0;) {
    if (survives(i)) {
      pending[i].obj->owned_idx =
          static_cast<int64_t>(stack.entries.size());
      stack.entries.push_back(pending[i]);
    }
  }
  stack.refresh_top();
  for (size_t i = 0; i < pending.size(); i++) {
    // The chokepoint holds a reference of its own for the call: firing
    // consumes none of the cycle member's remaining references, and one the
    // body lets go of itself is gone for the release below to see.
    if (!survives(i)) _culebra_call_drop_if_present(pending[i].obj);
  }
  for (auto& p : pending) {
    _culebra_value_release_impl(GC_TAG_OBJECT,
                                reinterpret_cast<int64_t>(p.obj));
  }
}

// CPython-trashcan release: a deep chain (`a = [a]`×100k) would recurse
// this function to a C-stack overflow (~56B/level; dies near 150k on an
// 8MB stack). Beyond the budget the release is deferred to a thread-local
// list drained at the outermost level. A release cannot throw, so unlike
// the value walkers this bound is structural. The skeleton is shared with
// interp's ~Value and tensor.h's ~TensorImpl (shared.h's Trashcan); what is
// specific here is that the handle is a plain tagged word, so dropping the
// last reference is an explicit call rather than a payload destructor.
inline void _culebra_value_release_node(int8_t tag, int64_t data);

inline void _jit_release_one(JitValue& v) {
  _culebra_value_release_node(v.tag, v.data);
}

using JitReleaseTrashcan = culebra::Trashcan<JitValue, &_jit_release_one>;

// The last reference going: the teardown, kept out of line so that
// _culebra_value_release_impl's two cheap answers inline into every caller,
// as Py_DECREF's do (GCC declines the whole at this many callers).
[[gnu::noinline]] inline void _culebra_value_release_last(int8_t tag,
                                                          int64_t data) {
  JitReleaseTrashcan::release(JitValue{tag, data});
}

[[gnu::always_inline]] inline void _culebra_value_release_impl(
    int8_t tag, int64_t data) {
  // Non-refcounted tags are a no-op in the release switch, so they skip
  // the trashcan bookkeeping entirely (this is the hottest release path).
  if (!_is_refcounted_value(tag, data)) return;
  // So does a value still shared after this release — by far the common
  // case, and the one the trashcan has nothing to say about: its bookkeeping
  // is for a teardown, and a teardown is what happens only at zero. Every
  // refcounted type keeps its count at offset 0 (the collector relies on it
  // too), so the answer needs no dispatch on the tag.
  auto* refcount = reinterpret_cast<int64_t*>(data);
  if (*refcount > 1) {
    --*refcount;
    return;
  }
  _culebra_value_release_last(tag, data);
}

inline void _culebra_value_release_node(int8_t tag, int64_t data) {
  switch (tag) {
    case GC_TAG_FUNC: {
      auto* c = reinterpret_cast<JitClosure*>(data);
      if (--c->refcount == 0) {
        auto& heap = _gc_note_teardown(c);
        // A dispatcher reaching refcount 0 is non-recursive (a recursive one
        // sits in a dispatcher↔body cycle and is reclaimed by sweep instead),
        // so releasing its bodies' table-held +1 cannot re-enter this closure.
        if (_jit_is_multifn_dispatcher(c))
          _jit_multifn_forget(c, /*release_bodies=*/true);
        for (size_t i = 0; i < c->n_captures; i++) {
          _culebra_cell_release(c->captures[i]);
        }
        std::free(c->captures);
        _gc_note_free(heap, c, GC_TAG_FUNC);
        delete c;
      }
      break;
    }
    case GC_TAG_ARRAY:
    case GC_TAG_TUPLE: {
      auto* a = reinterpret_cast<JitArray*>(data);
      if (--a->refcount == 0) {
        auto& heap = _gc_note_teardown(a);
        for (size_t i = 0; i < a->size; i++) {
          _culebra_value_release_impl(a->items[i].tag, a->items[i].data);
        }
        // The tag it was made under, not `tag`: a Tuple read as an Array (an
        // iterator over it, for one) is released as one.
        _jit_array_free(a, static_cast<int8_t>(_gc_note_free(heap, a, tag)));
      }
      break;
    }
    case GC_TAG_OBJECT: {
      auto* o = reinterpret_cast<JitObject*>(data);
      if (--o->refcount == 0) {
        auto& heap = _gc_note_teardown(o);
        _jit_enum_forget(o);
        _culebra_call_drop_if_present(o);
        // The body stored a reference to the object it was dropping: the
        // object stays for whoever holds that, dropped and never dropped
        // again, and nothing of it has been released yet (CPython's
        // PyObject_CallFinalizerFromDealloc calls its dealloc off the same
        // way).
        if (o->refcount != 0) {
          heap.abort_teardown(o);
          break;
        }
        if (o->proto()) {
          auto* proto = o->proto();
          auto* cls = o->built_by();
          o->set_proto(nullptr);
          if (cls) o->cls = nullptr;  // a generator's frame sits there
          _culebra_value_release_impl(GC_TAG_OBJECT,
                                       reinterpret_cast<int64_t>(proto));
          if (cls)
            _culebra_value_release_impl(GC_TAG_OBJECT,
                                         reinterpret_cast<int64_t>(cls));
        }
        if (auto* meta = o->class_meta_of()) {
          o->instance_meta = nullptr;
          _culebra_value_release_impl(GC_TAG_OBJECT,
                                       reinterpret_cast<int64_t>(meta));
        }
        for (auto& entry : o->slots) {
          _culebra_value_release_impl(entry.value.tag, entry.value.data);
        }
        _jit_handle_each_value(o, [](JitValue& v) {
          _culebra_value_release_impl(v.tag, v.data);
        });
        // The frame's own references go, then the frame.
        if (auto* frame = o->generator_frame()) {
          _jit_gen_frame_release(frame);
          o->gen_frame = nullptr;
        }
        if (auto* handle = o->handle_of()) {
          delete handle;
          o->handle = nullptr;
        }
        if (auto* et = o->error_trace_of()) {  // its Array went with the edges
          delete et;
          o->error_trace = nullptr;
        }
        // Sidecar teardown. Both `key_order` and the AnyKeyMap hold
        // a +1 ref on each refcounted (Tuple) key, plus the map holds
        // a +1 on each entry value. Each loop drops its own ref so the
        // refcount lands at zero for keys that go fully unreachable.
        if (o->key_order) {
          for (auto& k : *o->key_order) {
            if (_is_refcounted_value_tag(k.value().tag)) {
              _culebra_value_release_impl(k.value().tag, k.value().data);
            }
          }
          delete o->key_order;
          o->key_order = nullptr;
        }
        if (o->non_string_props) {
          // Release both the entry's value AND the entry's stored key.
          // The key release drops the +1 transferred from the original
          // `object_set_any` insert; `key_order` separately released
          // its own +1 above, so the two stored refs are balanced.
          for (auto& [k, entry] : *o->non_string_props) {
            _culebra_value_release_impl(entry.value.tag, entry.value.data);
            _culebra_value_release_impl(k.value().tag, k.value().data);
          }
          delete o->non_string_props;
          o->non_string_props = nullptr;
        }
        if (o->is_dict) {
          delete o->dict_;
          o->dict_ = nullptr;
          o->is_dict = false;
        }
        _gc_note_free(heap, o, GC_TAG_OBJECT);
        if (o->is_class_meta) delete o->specials;
        delete o;
      }
      break;
    }
    case GC_TAG_TENSOR: {
      auto* t = reinterpret_cast<JitTensor*>(data);
      if (--t->refcount == 0) {
        _gc_note_free(_gc_heap(), t, GC_TAG_TENSOR);
        delete t;  // ~JitTensor releases the shared_ptr<TensorImpl>
      }
      break;
    }
    case GC_TAG_SET: {
      auto* s = reinterpret_cast<JitSet*>(data);
      if (--s->refcount == 0) {
        auto& heap = _gc_note_teardown(s);
        for (auto& m : s->members) {
          _culebra_value_release_impl(m.value().tag, m.value().data);
        }
        delete s->index;
        _gc_note_free(heap, s, GC_TAG_SET);
        delete s;
      }
      break;
    }
    default:
      break;  // TAG_NIL/BOOL/LONG/STRING: no-op
  }
}

inline void _culebra_cell_release(JitCell* c) {
  if (!c) return;
  if (--c->refcount == 0) {
    auto& heap = _gc_note_teardown(c);
    _culebra_value_release_impl(c->value.tag, c->value.data);
    _gc_note_free(heap, c, GC_TAG_CELL);
    delete c;
  }
}

// The retain's body, inlinable like _culebra_value_release_impl: the VM calls
// it directly, and culebra_runtime_value_retain below — the symbol the JIT
// resolves by name — wraps it.
inline void _culebra_value_retain_impl(int8_t tag, int64_t data) {
  // Same guard as the release side, and for the same reason twice over: it is
  // the fast exit for a value type, and it is the one predicate the lowering's
  // peephole drops settled retains on the authority of (see
  // JIT::is_settled_refcount). The switch below must never widen past it.
  if (!_is_refcounted_value(tag, data)) return;
  switch (tag) {
    case TAG_FUNC:
      reinterpret_cast<JitClosure*>(data)->refcount++;
      break;
    case TAG_ARRAY:
    case TAG_TUPLE:
      reinterpret_cast<JitArray*>(data)->refcount++;
      break;
    case TAG_OBJECT:
      reinterpret_cast<JitObject*>(data)->refcount++;
      break;
    case TAG_TENSOR:
      reinterpret_cast<JitTensor*>(data)->refcount++;
      break;
    case TAG_SET:
      reinterpret_cast<JitSet*>(data)->refcount++;
      break;
  }
}

extern "C" {

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_value_retain(int8_t tag,
                                                               int64_t data) {
  _culebra_value_retain_impl(tag, data);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_value_release(int8_t tag,
                                                                int64_t data) {
  _culebra_value_release_impl(tag, data);
}

// Fused retain(rhs) + release(lhs); halves runtime call overhead in
// the postfix loop's per-step ownership swap.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_value_swap_owned(
    int8_t lt, int64_t ld, int8_t rt, int64_t rd) {
  _culebra_value_retain_impl(rt, rd);
  _culebra_value_release_impl(lt, ld);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_cell_retain(JitCell* c) {
  if (c) c->refcount++;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_cell_release(JitCell* c) {
  _culebra_cell_release(c);
}

}  // extern "C"

namespace culebra {

// ---------------------------------------------------------------------------
// Runtime function names
//
// Centralized so: a typo fails to compile (unknown identifier) instead
// of silently producing an unresolved LLVM declaration; renames happen
// once; the full runtime ABI is scannable in one place.
// ---------------------------------------------------------------------------
namespace rt {
inline constexpr auto array_all           = "culebra_runtime_array_all";
inline constexpr auto array_any           = "culebra_runtime_array_any";
inline constexpr auto array_partition_point = "culebra_runtime_array_partition_point";
inline constexpr auto array_contains      = "culebra_runtime_array_contains";
inline constexpr auto array_insert        = "culebra_runtime_array_insert";
inline constexpr auto array_remove_at     = "culebra_runtime_array_remove_at";
inline constexpr auto array_min_by        = "culebra_runtime_array_min_by";
inline constexpr auto array_max_by        = "culebra_runtime_array_max_by";
inline constexpr auto array_to_set        = "culebra_runtime_array_to_set";
inline constexpr auto array_to_object     = "culebra_runtime_array_to_object";
inline constexpr auto array_group_by      = "culebra_runtime_array_group_by";
inline constexpr auto array_partition     = "culebra_runtime_array_partition";
inline constexpr auto array_unzip         = "culebra_runtime_array_unzip";
inline constexpr auto array_filter        = "culebra_runtime_array_filter";
inline constexpr auto array_find          = "culebra_runtime_array_find";
inline constexpr auto array_flat_map      = "culebra_runtime_array_flat_map";
inline constexpr auto array_for_each      = "culebra_runtime_array_for_each";
inline constexpr auto array_get           = "culebra_runtime_array_get";
inline constexpr auto array_get_default   = "culebra_runtime_array_get_default";
inline constexpr auto array_index_of      = "culebra_runtime_array_index_of";
inline constexpr auto array_last_index_of = "culebra_runtime_array_last_index_of";
inline constexpr auto array_join          = "culebra_runtime_array_join";
inline constexpr auto array_map           = "culebra_runtime_array_map";
inline constexpr auto array_new           = "culebra_runtime_array_new";
inline constexpr auto array_new_reserved  = "culebra_runtime_array_new_reserved";
inline constexpr auto array_pop           = "culebra_runtime_array_pop";
inline constexpr auto array_push          = "culebra_runtime_array_push";
inline constexpr auto array_max           = "culebra_runtime_array_max";
inline constexpr auto array_min           = "culebra_runtime_array_min";
inline constexpr auto array_product       = "culebra_runtime_array_product";
inline constexpr auto array_reduce        = "culebra_runtime_array_reduce";
inline constexpr auto array_sum           = "culebra_runtime_array_sum";
inline constexpr auto array_resize        = "culebra_runtime_array_resize";
inline constexpr auto array_reverse       = "culebra_runtime_array_reverse";
inline constexpr auto array_reversed      = "culebra_runtime_array_reversed";
inline constexpr auto array_clear         = "culebra_runtime_array_clear";
inline constexpr auto array_set           = "culebra_runtime_array_set";
inline constexpr auto array_set_or_push   = "culebra_runtime_array_set_or_push";
inline constexpr auto array_extend        = "culebra_runtime_array_extend";
inline constexpr auto object_merge        = "culebra_runtime_object_merge";
inline constexpr auto object_rest         = "culebra_runtime_object_rest";
inline constexpr auto object_is_plain     = "culebra_runtime_object_is_plain";
inline constexpr auto array_size          = "culebra_runtime_array_size";
inline constexpr auto tensor_zeros        = "culebra_runtime_tensor_zeros";
inline constexpr auto tensor_ones         = "culebra_runtime_tensor_ones";
inline constexpr auto tensor_randn        = "culebra_runtime_tensor_randn";
inline constexpr auto tensor_from         = "culebra_runtime_tensor_from";
inline constexpr auto tensor_concat       = "culebra_runtime_tensor_concat";
inline constexpr auto tensor_shape        = "culebra_runtime_tensor_shape";
inline constexpr auto tensor_binop        = "culebra_runtime_tensor_binop";
inline constexpr auto tensor_eval_one     = "culebra_runtime_tensor_eval_one";
inline constexpr auto tensor_transpose    = "culebra_runtime_tensor_transpose";
inline constexpr auto tensor_permute      = "culebra_runtime_tensor_permute";
inline constexpr auto tensor_narrow       = "culebra_runtime_tensor_narrow";
inline constexpr auto tensor_clamp        = "culebra_runtime_tensor_clamp";
inline constexpr auto tensor_rope         = "culebra_runtime_tensor_rope";
inline constexpr auto tensor_causal_attention = "culebra_runtime_tensor_causal_attention";
inline constexpr auto tensor_layer_norm   = "culebra_runtime_tensor_layer_norm";
inline constexpr auto tensor_clone        = "culebra_runtime_tensor_clone";
inline constexpr auto tensor_slice        = "culebra_runtime_tensor_slice";
inline constexpr auto tensor_reshape      = "culebra_runtime_tensor_reshape";
inline constexpr auto tensor_unfold       = "culebra_runtime_tensor_unfold";
inline constexpr auto tensor_pad          = "culebra_runtime_tensor_pad";
inline constexpr auto tensor_fold         = "culebra_runtime_tensor_fold";
inline constexpr auto tensor_reduce_axis  = "culebra_runtime_tensor_reduce_axis";
inline constexpr auto tensor_reduce_all   = "culebra_runtime_tensor_reduce_all";
inline constexpr auto tensor_to_array     = "culebra_runtime_tensor_to_array";
inline constexpr auto tensor_item         = "culebra_runtime_tensor_item";
inline constexpr auto tensor_no_grad      = "culebra_runtime_tensor_no_grad";
inline constexpr auto tensor_dot          = "culebra_runtime_tensor_dot";
inline constexpr auto tensor_index_select = "culebra_runtime_tensor_index_select";
inline constexpr auto tensor_from_csv     = "culebra_runtime_tensor_from_csv";
inline constexpr auto tensor_unary        = "culebra_runtime_tensor_unary";
inline constexpr auto tensor_linear_sigmoid = "culebra_runtime_tensor_linear_sigmoid";
inline constexpr auto tensor_softmax_cross_entropy =
    "culebra_runtime_tensor_softmax_cross_entropy";
inline constexpr auto tensor_requires_grad = "culebra_runtime_tensor_requires_grad";
inline constexpr auto tensor_grad         = "culebra_runtime_tensor_grad";
inline constexpr auto tensor_backward     = "culebra_runtime_tensor_backward";
inline constexpr auto tensor_zero_grad    = "culebra_runtime_tensor_zero_grad";
inline constexpr auto tensor_detach       = "culebra_runtime_tensor_detach";
inline constexpr auto array_slice         = "culebra_runtime_array_slice";
inline constexpr auto slice               = "culebra_runtime_slice";
inline constexpr auto index_get           = "culebra_runtime_index_get";
inline constexpr auto make_range          = "culebra_runtime_make_range";
inline constexpr auto is_range            = "culebra_runtime_is_range";
inline constexpr auto is_sequence_object  = "culebra_runtime_is_sequence_object";
inline constexpr auto range_iter          = "culebra_runtime_range_iter";
inline constexpr auto range_step_check    = "culebra_runtime_range_step_check";
inline constexpr auto range_contains      = "culebra_runtime_range_contains";
inline constexpr auto array_slice2        = "culebra_runtime_array_slice2";
inline constexpr auto check_callback_type = "culebra_runtime_check_callback_type";
inline constexpr auto array_sort_by       = "culebra_runtime_array_sort_by";
inline constexpr auto array_sort          = "culebra_runtime_array_sort";
// Tuple allocates a JitArray and returns it tagged TAG_TUPLE; storage
// is shared with Array but the tag forbids mutation everywhere
// downstream.
inline constexpr auto tuple_new           = "culebra_runtime_tuple_new";
inline constexpr auto tuple_push          = "culebra_runtime_tuple_push";
inline constexpr auto set_contains        = "culebra_runtime_set_contains";
inline constexpr auto set_size            = "culebra_runtime_set_size";
inline constexpr auto set_union           = "culebra_runtime_set_union";
inline constexpr auto set_intersect       = "culebra_runtime_set_intersect";
inline constexpr auto set_diff            = "culebra_runtime_set_diff";
inline constexpr auto set_sym_diff        = "culebra_runtime_set_sym_diff";
inline constexpr auto set_subset          = "culebra_runtime_set_subset";
inline constexpr auto set_superset        = "culebra_runtime_set_superset";
inline constexpr auto set_add_method      = "culebra_runtime_set_add_method";
inline constexpr auto set_remove          = "culebra_runtime_set_remove";
inline constexpr auto set_to_array        = "culebra_runtime_set_to_array";
inline constexpr auto tuple_to_array      = "culebra_runtime_tuple_to_array";
inline constexpr auto array_to_tuple      = "culebra_runtime_array_to_tuple";
inline constexpr auto array_into_tuple    = "culebra_runtime_array_into_tuple";
inline constexpr auto tuple_contains      = "culebra_runtime_tuple_contains";
inline constexpr auto json_stringify      = "culebra_runtime_json_stringify";
inline constexpr auto json_parse          = "culebra_runtime_json_parse";
inline constexpr auto proc_run_kw         = "culebra_runtime_proc_run_kw";
inline constexpr auto ns_method_call_kw   = "culebra_runtime_ns_method_call_kw";
inline constexpr auto proc_all_kw         = "culebra_runtime_proc_all_kw";
inline constexpr auto proc_spawn_kw       = "culebra_runtime_proc_spawn_kw";
inline constexpr auto proc_race           = "culebra_runtime_proc_race";
inline constexpr auto proc_race_kw        = "culebra_runtime_proc_race_kw";
inline constexpr auto set_call_site       = "culebra_runtime_set_call_site";
inline constexpr auto set_call_site_at    = "culebra_runtime_set_call_site_at";
inline constexpr auto set_call_positions_at
    = "culebra_runtime_set_call_positions_at";
inline constexpr auto thread_state        = "culebra_runtime_thread_state";
inline constexpr auto set_call_boundary   = "culebra_runtime_set_call_boundary";
inline constexpr auto set_op_pos          = "culebra_runtime_set_op_pos";
inline constexpr auto set_callback_arg_site = "culebra_runtime_set_callback_arg_site";
inline constexpr auto set_arg_pos         = "culebra_runtime_set_arg_pos";
inline constexpr auto set_call_positions  = "culebra_runtime_set_call_positions";
inline constexpr auto recursion_enter     = "culebra_runtime_recursion_enter";
inline constexpr auto recursion_leave     = "culebra_runtime_recursion_leave";
inline constexpr auto recursion_depth     = "culebra_runtime_recursion_depth";
inline constexpr auto recursion_restore   = "culebra_runtime_recursion_restore";
inline constexpr auto param_pos           = "culebra_runtime_param_pos";
inline constexpr auto type_check_param    = "culebra_runtime_type_check_param";
// Trailing underscore on `throw_` dodges C++ keyword collision.
inline constexpr auto cell_new            = "culebra_runtime_cell_new";
inline constexpr auto fn_handle           = "culebra_runtime_fn_handle";
inline constexpr auto self_merge          = "culebra_runtime_self_merge";
inline constexpr auto cell_release        = "culebra_runtime_cell_release";
inline constexpr auto cell_retain         = "culebra_runtime_cell_retain";
inline constexpr auto closure_new         = "culebra_runtime_closure_new";
inline constexpr auto fn_introspect_get    = "culebra_runtime_fn_introspect_get";
inline constexpr auto call_with_kwargs    = "culebra_runtime_call_with_kwargs";
inline constexpr auto call_with_kwargs_held =
    "culebra_runtime_call_with_kwargs_held";
inline constexpr auto debugger_break      = "culebra_runtime_debugger_break";
inline constexpr auto defer_mark          = "culebra_runtime_defer_mark";
inline constexpr auto defer_push          = "culebra_runtime_defer_push";
inline constexpr auto defer_run_to        = "culebra_runtime_defer_run_to";
inline constexpr auto reanchor            = "culebra_runtime_reanchor";
inline constexpr auto set_drop_suppressed = "culebra_runtime_set_drop_suppressed";
inline constexpr auto div_zero            = "culebra_runtime_div_zero";
inline constexpr auto input               = "culebra_runtime_input";
inline constexpr auto math_pow            = "culebra_runtime_math_pow";
inline constexpr auto math_clamp          = "culebra_runtime_math_clamp";
inline constexpr auto math_wrap           = "culebra_runtime_math_wrap";
inline constexpr auto math_f32            = "culebra_runtime_math_f32";
inline constexpr auto math_log            = "culebra_runtime_math_log";
inline constexpr auto math_exp            = "culebra_runtime_math_exp";
inline constexpr auto math_log2           = "culebra_runtime_math_log2";
inline constexpr auto math_sqrt           = "culebra_runtime_math_sqrt";
inline constexpr auto math_sin            = "culebra_runtime_math_sin";
inline constexpr auto math_cos            = "culebra_runtime_math_cos";
inline constexpr auto math_tan            = "culebra_runtime_math_tan";
inline constexpr auto math_asin           = "culebra_runtime_math_asin";
inline constexpr auto math_acos           = "culebra_runtime_math_acos";
inline constexpr auto math_atan           = "culebra_runtime_math_atan";
inline constexpr auto math_atan2          = "culebra_runtime_math_atan2";
inline constexpr auto math_floor          = "culebra_runtime_math_floor";
inline constexpr auto math_ceil           = "culebra_runtime_math_ceil";
inline constexpr auto math_round          = "culebra_runtime_math_round";
inline constexpr auto math_abs            = "culebra_runtime_math_abs";
inline constexpr auto math_min            = "culebra_runtime_math_min";
inline constexpr auto math_max            = "culebra_runtime_math_max";
// Arithmetic entries are all borrow-contract: full semantics, no operand
// release on throw — the frame's registers stay the owners, a region's
// release ladder owns the throw path.
inline constexpr auto num_add_borrow      = "culebra_runtime_num_add_borrow";
inline constexpr auto num_sub_borrow      = "culebra_runtime_num_sub_borrow";
inline constexpr auto num_mul_borrow      = "culebra_runtime_num_mul_borrow";
inline constexpr auto num_matmul_borrow   = "culebra_runtime_num_matmul_borrow";
inline constexpr auto num_div_borrow      = "culebra_runtime_num_div_borrow";
inline constexpr auto num_mod_borrow      = "culebra_runtime_num_mod_borrow";
inline constexpr auto num_pow_borrow      = "culebra_runtime_num_pow_borrow";
inline constexpr auto num_neg_borrow      = "culebra_runtime_num_neg_borrow";
inline constexpr auto to_bool_borrow      = "culebra_runtime_to_bool_borrow";
// In-place variants for compound assignment (`t += x`). Tensor lhs
// mutates in place and returns the same Tensor; non-Tensor lhs is
// equivalent to the plain num_OP helper.
inline constexpr auto num_inplace_add_borrow = "culebra_runtime_num_inplace_add_borrow";
inline constexpr auto num_inplace_sub_borrow = "culebra_runtime_num_inplace_sub_borrow";
inline constexpr auto num_inplace_mul_borrow = "culebra_runtime_num_inplace_mul_borrow";
inline constexpr auto num_inplace_div_borrow = "culebra_runtime_num_inplace_div_borrow";
inline constexpr auto num_inplace_pow_borrow = "culebra_runtime_num_inplace_pow_borrow";
inline constexpr auto sys_argv            = "culebra_runtime_sys_argv";
inline constexpr auto sys_env             = "culebra_runtime_sys_env";
inline constexpr auto sys_exit            = "culebra_runtime_sys_exit";
inline constexpr auto sys_time            = "culebra_runtime_sys_time";
inline constexpr auto sys_getcwd          = "culebra_runtime_sys_getcwd";
inline constexpr auto sys_chdir           = "culebra_runtime_sys_chdir";
inline constexpr auto sys_set_env         = "culebra_runtime_sys_set_env";
inline constexpr auto sys_data_dir        = "culebra_runtime_sys_data_dir";
inline constexpr auto random_seed         = "culebra_runtime_random_seed";
inline constexpr auto random_int          = "culebra_runtime_random_int";
inline constexpr auto random_uniform      = "culebra_runtime_random_uniform";
inline constexpr auto random_gauss        = "culebra_runtime_random_gauss";
inline constexpr auto random_shuffle      = "culebra_runtime_random_shuffle";
inline constexpr auto random_weighted_choice =
    "culebra_runtime_random_weighted_choice";
inline constexpr auto io_exists           = "culebra_runtime_io_exists";
inline constexpr auto hash_any            = "culebra_runtime_hash_any";
inline constexpr auto fs_join             = "culebra_runtime_fs_join";
inline constexpr auto fs_basename         = "culebra_runtime_fs_basename";
inline constexpr auto fs_dirname          = "culebra_runtime_fs_dirname";
inline constexpr auto fs_extension        = "culebra_runtime_fs_extension";
inline constexpr auto fs_stem             = "culebra_runtime_fs_stem";
inline constexpr auto fs_is_file          = "culebra_runtime_fs_is_file";
inline constexpr auto fs_is_dir           = "culebra_runtime_fs_is_dir";
inline constexpr auto fs_size             = "culebra_runtime_fs_size";
inline constexpr auto fs_list_dir         = "culebra_runtime_fs_list_dir";
inline constexpr auto fs_mkdir            = "culebra_runtime_fs_mkdir";
inline constexpr auto fs_remove           = "culebra_runtime_fs_remove";
inline constexpr auto fs_remove_all        = "culebra_runtime_fs_remove_all";
inline constexpr auto fs_stat             = "culebra_runtime_fs_stat";
inline constexpr auto fs_rename           = "culebra_runtime_fs_rename";
inline constexpr auto fs_copy             = "culebra_runtime_fs_copy";
inline constexpr auto fs_normpath         = "culebra_runtime_fs_normpath";
inline constexpr auto fs_is_abs           = "culebra_runtime_fs_is_abs";
inline constexpr auto fs_abspath          = "culebra_runtime_fs_abspath";
inline constexpr auto fs_realpath         = "culebra_runtime_fs_realpath";
inline constexpr auto fs_is_symlink       = "culebra_runtime_fs_is_symlink";
inline constexpr auto fs_symlink          = "culebra_runtime_fs_symlink";
inline constexpr auto fs_readlink         = "culebra_runtime_fs_readlink";
inline constexpr auto fs_walk             = "culebra_runtime_fs_walk";
inline constexpr auto fs_glob             = "culebra_runtime_fs_glob";
inline constexpr auto time_monotonic       = "culebra_runtime_time_monotonic";
inline constexpr auto time_sleep           = "culebra_runtime_time_sleep";
inline constexpr auto time_now_nanos       = "culebra_runtime_time_now_nanos";
inline constexpr auto time_from_iso_nanos  = "culebra_runtime_time_from_iso_nanos";
inline constexpr auto time_parse_nanos     = "culebra_runtime_time_parse_nanos";
inline constexpr auto time_iso_nanos       = "culebra_runtime_time_iso_nanos";
inline constexpr auto time_format_nanos    = "culebra_runtime_time_format_nanos";
inline constexpr auto time_weekday_nanos   = "culebra_runtime_time_weekday_nanos";
inline constexpr auto time_parts_nanos     = "culebra_runtime_time_parts_nanos";
inline constexpr auto time_from_parts_nanos = "culebra_runtime_time_from_parts_nanos";
inline constexpr auto time_add_nanos       = "culebra_runtime_time_add_nanos";
inline constexpr auto time_start_of_nanos  = "culebra_runtime_time_start_of_nanos";
inline constexpr auto term_cols            = "culebra_runtime_term_cols";
inline constexpr auto term_rows            = "culebra_runtime_term_rows";
inline constexpr auto term_raw_on          = "culebra_runtime_term_raw_on";
inline constexpr auto term_raw_off         = "culebra_runtime_term_raw_off";
inline constexpr auto term_flush           = "culebra_runtime_term_flush";
inline constexpr auto term_resized         = "culebra_runtime_term_resized";
inline constexpr auto term_width           = "culebra_runtime_term_width";
inline constexpr auto term_color_level     = "culebra_runtime_term_color_level";
inline constexpr auto term_read_key        = "culebra_runtime_term_read_key";
inline constexpr auto term_attach_tty      = "culebra_runtime_term_attach_tty";
inline constexpr auto canvas_coord         = "culebra_runtime_canvas_coord";
inline constexpr auto canvas_init          = "culebra_runtime_canvas_init";
inline constexpr auto canvas_clear         = "culebra_runtime_canvas_clear";
inline constexpr auto canvas_set_pixel     = "culebra_runtime_canvas_set_pixel";
inline constexpr auto canvas_get_pixel     = "culebra_runtime_canvas_get_pixel";
inline constexpr auto canvas_rect          = "culebra_runtime_canvas_rect";
inline constexpr auto canvas_line          = "culebra_runtime_canvas_line";
inline constexpr auto canvas_ellipse       = "culebra_runtime_canvas_ellipse";
inline constexpr auto canvas_font_load     = "culebra_runtime_canvas_font_load";
inline constexpr auto canvas_glyph         = "culebra_runtime_canvas_glyph";
inline constexpr auto canvas_sprite_load   = "culebra_runtime_canvas_sprite_load";
inline constexpr auto canvas_sprite_from_png = "culebra_runtime_canvas_sprite_from_png";
inline constexpr auto canvas_sprite_to_png = "culebra_runtime_canvas_sprite_to_png";
inline constexpr auto canvas_sprite_blank  = "culebra_runtime_canvas_sprite_blank";
inline constexpr auto canvas_sprite_free   = "culebra_runtime_canvas_sprite_free";
inline constexpr auto canvas_ttf_load      = "culebra_runtime_canvas_ttf_load";
inline constexpr auto canvas_ttf_free      = "culebra_runtime_canvas_ttf_free";
inline constexpr auto canvas_ttf_glyph     = "culebra_runtime_canvas_ttf_glyph";
inline constexpr auto canvas_ttf_glyph_screen = "culebra_runtime_canvas_ttf_glyph_screen";
inline constexpr auto canvas_screen_width  = "culebra_runtime_canvas_screen_width";
inline constexpr auto canvas_screen_height = "culebra_runtime_canvas_screen_height";
inline constexpr auto canvas_get_screen_pixel = "culebra_runtime_canvas_get_screen_pixel";
inline constexpr auto canvas_screen_scale  = "culebra_runtime_canvas_screen_scale";
inline constexpr auto canvas_ttf_advance   = "culebra_runtime_canvas_ttf_advance";
inline constexpr auto canvas_ttf_ascent    = "culebra_runtime_canvas_ttf_ascent";
inline constexpr auto canvas_target        = "culebra_runtime_canvas_target";
inline constexpr auto canvas_sprite_width  = "culebra_runtime_canvas_sprite_width";
inline constexpr auto canvas_sprite_height = "culebra_runtime_canvas_sprite_height";
inline constexpr auto canvas_triangle      = "culebra_runtime_canvas_triangle";
inline constexpr auto canvas_polygon       = "culebra_runtime_canvas_polygon";
inline constexpr auto canvas_blit          = "culebra_runtime_canvas_blit";
inline constexpr auto canvas_blit_scaled   = "culebra_runtime_canvas_blit_scaled";
inline constexpr auto canvas_present       = "culebra_runtime_canvas_present";
inline constexpr auto canvas_buttons       = "culebra_runtime_canvas_buttons";
inline constexpr auto canvas_mouse_x       = "culebra_runtime_canvas_mouse_x";
inline constexpr auto canvas_mouse_y       = "culebra_runtime_canvas_mouse_y";
inline constexpr auto canvas_mouse_buttons = "culebra_runtime_canvas_mouse_buttons";
inline constexpr auto canvas_key           = "culebra_runtime_canvas_key";
inline constexpr auto canvas_title         = "culebra_runtime_canvas_title";
inline constexpr auto canvas_key_pop       = "culebra_runtime_canvas_key_pop";
inline constexpr auto canvas_char_pop      = "culebra_runtime_canvas_char_pop";
inline constexpr auto canvas_closing       = "culebra_runtime_canvas_closing";
inline constexpr auto canvas_windowed      = "culebra_runtime_canvas_windowed";
inline constexpr auto canvas_width         = "culebra_runtime_canvas_width";
inline constexpr auto canvas_height        = "culebra_runtime_canvas_height";
inline constexpr auto object_get          = "culebra_runtime_object_get";
inline constexpr auto object_get_default  = "culebra_runtime_object_get_default";
inline constexpr auto object_get_or_put   = "culebra_runtime_object_get_or_put";
inline constexpr auto object_get_ic       = "culebra_runtime_object_get_ic";
inline constexpr auto prop_get            = "culebra_runtime_prop_get";
inline constexpr auto member_set_reject   = "culebra_runtime_member_set_reject";
inline constexpr auto bind_method_value   = "culebra_runtime_bind_method_value";
inline constexpr auto prop_value          = "culebra_runtime_prop_value";
inline constexpr auto call_receiver       = "culebra_runtime_call_receiver";
inline constexpr auto class_call_method_checked =
    "culebra_runtime_class_call_method_checked";
inline constexpr auto call_held           = "culebra_runtime_call_held";
inline constexpr auto class_new_method    = "culebra_runtime_class_new_method";
inline constexpr auto mark_class          = "culebra_runtime_mark_class";
inline constexpr auto explicit_drop       = "culebra_runtime_explicit_drop";
inline constexpr auto gen_ramp            = "culebra_runtime_gen_ramp";
inline constexpr auto gen_resnap_site     = "culebra_runtime_gen_resnap_site";
inline constexpr auto takes_drop_guard    = "culebra_runtime_takes_drop_guard";
inline constexpr auto ufcs_takes          = "culebra_runtime_ufcs_takes";
inline constexpr auto mono_admits         = "culebra_runtime_mono_admits";
inline constexpr auto owned_hot           = "culebra_runtime_owned_hot";
inline constexpr auto owned_scope_exit    = "culebra_runtime_owned_scope_exit";
inline constexpr auto object_has          = "culebra_runtime_object_has";
inline constexpr auto pattern_has         = "culebra_runtime_pattern_has";
inline constexpr auto has_iter_method     = "culebra_runtime_has_iter_method";
inline constexpr auto object_has_or_trait_default
    = "culebra_runtime_object_has_or_trait_default";
inline constexpr auto object_has_own_field
    = "culebra_runtime_object_has_own_field";
inline constexpr auto bare_builtin_reject
    = "culebra_runtime_bare_builtin_reject";
inline constexpr auto object_class_matches
    = "culebra_runtime_object_class_matches";
inline constexpr auto object_has_value    = "culebra_runtime_object_has_value";
inline constexpr auto object_keys         = "culebra_runtime_object_keys";
inline constexpr auto object_values       = "culebra_runtime_object_values";
inline constexpr auto object_new          = "culebra_runtime_object_new";
inline constexpr auto object_new_shaped   = "culebra_runtime_object_new_shaped";
inline constexpr auto object_slot_init    = "culebra_runtime_object_slot_init";
inline constexpr auto object_fields_init  = "culebra_runtime_object_fields_init";
inline constexpr auto field_type_reject   = "culebra_runtime_field_type_reject";
inline constexpr auto object_remove       = "culebra_runtime_object_remove";
inline constexpr auto is_shared_val       = "culebra_runtime_is_shared_val";
inline constexpr auto nc_receiver_kind    = "culebra_runtime_nc_receiver_kind";
inline constexpr auto is_namespace        = "culebra_runtime_is_namespace";
inline constexpr auto object_remove_any   = "culebra_runtime_object_remove_any";
inline constexpr auto build_class_instance
    = "culebra_runtime_build_class_instance";
inline constexpr auto materialize_value
    = "culebra_runtime_materialize_value";
inline constexpr auto run_field_init
    = "culebra_runtime_run_field_init";
inline constexpr auto object_is_instance  = "culebra_runtime_object_is_instance";
inline constexpr auto enum_define_variant
    = "culebra_runtime_enum_define_variant";
inline constexpr auto make_derived_method
    = "culebra_runtime_make_derived_method";
inline constexpr auto build_class_meta
    = "culebra_runtime_build_class_meta";
inline constexpr auto is_of_decl          = "culebra_runtime_is_of_decl";
inline constexpr auto prop_peek           = "culebra_runtime_prop_peek";
inline constexpr auto value_store         = "culebra_runtime_value_store";
inline constexpr auto object_set          = "culebra_runtime_object_set";
inline constexpr auto check_namespace_write
    = "culebra_runtime_check_namespace_write";
inline constexpr auto object_bind_static  = "culebra_runtime_object_bind_static";
inline constexpr auto wk_contract_error   = "culebra_runtime_wk_contract_error";
inline constexpr auto object_set_fast     = "culebra_runtime_object_set_fast";
inline constexpr auto object_set_update
    = "culebra_runtime_object_set_update";
inline constexpr auto object_set_ic       = "culebra_runtime_object_set_ic";
inline constexpr auto object_set_any      = "culebra_runtime_object_set_any";
inline constexpr auto object_get_any      = "culebra_runtime_object_get_any";
inline constexpr auto prop_wr             = "culebra_runtime_prop_wr";
inline constexpr auto prop_co             = "culebra_runtime_prop_co";
inline constexpr auto object_get_for_coalesce
    = "culebra_runtime_object_get_for_coalesce";
inline constexpr auto register_packable   = "culebra_runtime_register_packable";
inline constexpr auto register_packable_enum =
    "culebra_runtime_register_packable_enum";
inline constexpr auto object_size         = "culebra_runtime_object_size";
inline constexpr auto print               = "culebra_runtime_print";
inline constexpr auto println             = "culebra_runtime_println";
inline constexpr auto inspect             = "culebra_runtime_inspect";
inline constexpr auto iota                = "culebra_runtime_iota";
inline constexpr auto math_range           = "culebra_runtime_math_range";
inline constexpr auto grid_new             = "culebra_runtime_grid_new";
inline constexpr auto check_pos_count_cls  =
    "culebra_runtime_check_pos_count_cls";
inline constexpr auto iter_collect         = "culebra_runtime_iter_collect";
inline constexpr auto seq_to_array         = "culebra_runtime_seq_to_array";
inline constexpr auto seq_sorted           = "culebra_runtime_seq_sorted";
inline constexpr auto seq_sorted_by        = "culebra_runtime_seq_sorted_by";
inline constexpr auto iter_join            = "culebra_runtime_iter_join";
inline constexpr auto iter_count           = "culebra_runtime_iter_count";
inline constexpr auto iter_for_each        = "culebra_runtime_iter_for_each";
inline constexpr auto iter_reduce          = "culebra_runtime_iter_reduce";
inline constexpr auto iter_find            = "culebra_runtime_iter_find";
inline constexpr auto iter_position        = "culebra_runtime_iter_position";
inline constexpr auto iter_contains        = "culebra_runtime_iter_contains";
inline constexpr auto iter_first           = "culebra_runtime_iter_first";
inline constexpr auto iter_last            = "culebra_runtime_iter_last";
inline constexpr auto iter_nth             = "culebra_runtime_iter_nth";
inline constexpr auto iter_any             = "culebra_runtime_iter_any";
inline constexpr auto iter_all             = "culebra_runtime_iter_all";
inline constexpr auto iter_max             = "culebra_runtime_iter_max";
inline constexpr auto iter_min_by          = "culebra_runtime_iter_min_by";
inline constexpr auto iter_max_by          = "culebra_runtime_iter_max_by";
inline constexpr auto iter_to_set          = "culebra_runtime_iter_to_set";
inline constexpr auto iter_to_object       = "culebra_runtime_iter_to_object";
inline constexpr auto iter_group_by        = "culebra_runtime_iter_group_by";
inline constexpr auto iter_partition       = "culebra_runtime_iter_partition";
inline constexpr auto iter_unzip           = "culebra_runtime_iter_unzip";
inline constexpr auto iter_min             = "culebra_runtime_iter_min";
inline constexpr auto iter_product         = "culebra_runtime_iter_product";
inline constexpr auto iter_sum             = "culebra_runtime_iter_sum";
inline constexpr auto iter_map             = "culebra_runtime_iter_map";
inline constexpr auto iter_filter          = "culebra_runtime_iter_filter";
inline constexpr auto iter_take            = "culebra_runtime_iter_take";
inline constexpr auto iter_skip            = "culebra_runtime_iter_skip";
inline constexpr auto iter_take_while      = "culebra_runtime_iter_take_while";
inline constexpr auto iter_skip_while      = "culebra_runtime_iter_skip_while";
inline constexpr auto iter_flatten         = "culebra_runtime_iter_flatten";
inline constexpr auto iter_scan            = "culebra_runtime_iter_scan";
inline constexpr auto iter_distinct        = "culebra_runtime_iter_distinct";
inline constexpr auto seq_distinct         = "culebra_runtime_seq_distinct";
inline constexpr auto seq_flatten          = "culebra_runtime_seq_flatten";
inline constexpr auto iter_tap             = "culebra_runtime_iter_tap";
inline constexpr auto iter_step_by         = "culebra_runtime_iter_step_by";
inline constexpr auto iter_chunk_by        = "culebra_runtime_iter_chunk_by";
inline constexpr auto iter_chunks          = "culebra_runtime_iter_chunks";
inline constexpr auto iter_windows         = "culebra_runtime_iter_windows";
inline constexpr auto iter_chain           = "culebra_runtime_iter_chain";
inline constexpr auto iter_zip             = "culebra_runtime_iter_zip";
inline constexpr auto iter_enumerate       = "culebra_runtime_iter_enumerate";
inline constexpr auto iter_flat_map        = "culebra_runtime_iter_flat_map";
inline constexpr auto iter_advance         = "culebra_runtime_iter_advance";
inline constexpr auto iter_protocol_open   = "culebra_runtime_iter_protocol_open";
inline constexpr auto for_call_iter        = "culebra_runtime_for_call_iter";
inline constexpr auto for_dispose          = "culebra_runtime_for_dispose";
inline constexpr auto shared_for_open      = "culebra_runtime_shared_for_open";
inline constexpr auto shared_for_next      = "culebra_runtime_shared_for_next";
inline constexpr auto str_code_points      = "culebra_runtime_str_code_points";
inline constexpr auto str_code_point_indices
    = "culebra_runtime_str_code_point_indices";
inline constexpr auto str_scalars          = "culebra_runtime_str_scalars";
inline constexpr auto str_scalar_view      = "culebra_runtime_str_scalar_view";
inline constexpr auto str_graphemes        = "culebra_runtime_str_graphemes";
inline constexpr auto str_words            = "culebra_runtime_str_words";
inline constexpr auto str_sentences        = "culebra_runtime_str_sentences";
inline constexpr auto str_bytes            = "culebra_runtime_str_bytes";
inline constexpr auto array_iter           = "culebra_runtime_array_iter";
inline constexpr auto set_iter             = "culebra_runtime_set_iter";
inline constexpr auto object_iter          = "culebra_runtime_object_iter";
inline constexpr auto object_iter_dispatch =
    "culebra_runtime_object_iter_dispatch";
inline constexpr auto read_file           = "culebra_runtime_read_file";
inline constexpr auto rethrow             = "culebra_runtime_rethrow";
inline constexpr auto rethrow_caught      = "culebra_runtime_rethrow_caught";
inline constexpr auto get_thrown_pos      = "culebra_runtime_get_thrown_pos";
inline constexpr auto str_cmp             = "culebra_runtime_str_cmp";
inline constexpr auto str_concat          = "culebra_runtime_str_concat";
inline constexpr auto str_eq              = "culebra_runtime_str_eq";
inline constexpr auto str_lower           = "culebra_runtime_str_lower";
inline constexpr auto str_scalar_at       = "culebra_runtime_str_scalar_at";
inline constexpr auto str_size            = "culebra_runtime_str_size";
inline constexpr auto utf8_scalar_len     = "culebra_runtime_utf8_scalar_len";
inline constexpr auto str_slice           = "culebra_runtime_str_slice";
inline constexpr auto str_split           = "culebra_runtime_str_split";
inline constexpr auto strlike_view        = "culebra_runtime_strlike_view";
inline constexpr auto strlike_slice_view  = "culebra_runtime_strlike_slice_view";
inline constexpr auto strlike_to_cstr     = "culebra_runtime_strlike_to_cstr";
inline constexpr auto str_contains        = "culebra_runtime_str_contains";
inline constexpr auto str_starts_with     = "culebra_runtime_str_starts_with";
inline constexpr auto str_ends_with       = "culebra_runtime_str_ends_with";
inline constexpr auto str_trim            = "culebra_runtime_str_trim";
inline constexpr auto str_tr              = "culebra_runtime_str_tr";
inline constexpr auto str_trim_start      = "culebra_runtime_str_trim_start";
inline constexpr auto str_trim_end        = "culebra_runtime_str_trim_end";
inline constexpr auto str_upper           = "culebra_runtime_str_upper";
inline constexpr auto str_capitalize      = "culebra_runtime_str_capitalize";
inline constexpr auto str_repeat          = "culebra_runtime_str_repeat";
inline constexpr auto str_truncate        = "culebra_runtime_str_truncate";
inline constexpr auto str_lines           = "culebra_runtime_str_lines";
inline constexpr auto str_count           = "culebra_runtime_str_count";
inline constexpr auto str_title           = "culebra_runtime_str_title";
inline constexpr auto str_normalize       = "culebra_runtime_str_normalize";
inline constexpr auto str_reverse         = "culebra_runtime_str_reverse";
inline constexpr auto str_eq_ignore_case
    = "culebra_runtime_str_eq_ignore_case";
inline constexpr auto str_index_of        = "culebra_runtime_str_index_of";
inline constexpr auto str_last_index_of
    = "culebra_runtime_str_last_index_of";
inline constexpr auto str_byte_at         = "culebra_runtime_str_byte_at";
inline constexpr auto str_strip_prefix    = "culebra_runtime_str_strip_prefix";
inline constexpr auto str_strip_suffix    = "culebra_runtime_str_strip_suffix";
inline constexpr auto str_split_whitespace
    = "culebra_runtime_str_split_whitespace";
inline constexpr auto str_is_class        = "culebra_runtime_str_is_class";
inline constexpr auto safepoint           = "culebra_runtime_safepoint";
inline constexpr auto throw_              = "culebra_runtime_throw";
inline constexpr auto to_long             = "culebra_runtime_to_long";
inline constexpr auto to_long_any         = "culebra_runtime_to_long_any";
inline constexpr auto to_float_any        = "culebra_runtime_to_float_any";
inline constexpr auto ns_call             = "culebra_runtime_ns_call";
inline constexpr auto type_check          = "culebra_runtime_type_check";
inline constexpr auto type_matches        = "culebra_runtime_type_matches";
inline constexpr auto ctor_matches        = "culebra_runtime_ctor_matches";
inline constexpr auto register_trait_default
    = "culebra_runtime_register_trait_default";
inline constexpr auto trait_defaults_reset
    = "culebra_runtime_trait_defaults_reset";
inline constexpr auto register_trait      = "culebra_runtime_register_trait";
inline constexpr auto type_error          = "culebra_runtime_type_error";
inline constexpr auto destructure_mismatch
    = "culebra_runtime_destructure_mismatch";
inline constexpr auto immutable_assign
    = "culebra_runtime_immutable_assign";
inline constexpr auto module_register
    = "culebra_runtime_module_register";
inline constexpr auto module_get
    = "culebra_runtime_module_get";
inline constexpr auto namespace_get
    = "culebra_runtime_namespace_get";
inline constexpr auto lazy_ns_register
    = "culebra_runtime_lazy_ns_register";
inline constexpr auto unknown_kwarg
    = "culebra_runtime_unknown_kwarg";
inline constexpr auto missing_required_arg
    = "culebra_runtime_missing_required_arg";
inline constexpr auto throw_error
    = "culebra_runtime_throw_error";
inline constexpr auto type_error_typed    = "culebra_runtime_type_error_typed";
inline constexpr auto method_not_callable =
    "culebra_runtime_method_not_callable";
inline constexpr auto class_parameters_walk =
    "culebra_runtime_class_parameters_walk";
inline constexpr auto multifn_register_and_install =
    "culebra_runtime_multifn_register_and_install";
inline constexpr auto multifn_self        = "culebra_runtime_multifn_self";
inline constexpr auto class_self          = "culebra_runtime_class_self";
inline constexpr auto arity_error         = "culebra_runtime_arity_error";
inline constexpr auto arity_missing       = "culebra_runtime_arity_missing";
inline constexpr auto args_slice_to_array =
    "culebra_runtime_args_slice_to_array";
inline constexpr auto release_overflow_args =
    "culebra_runtime_release_overflow_args";
inline constexpr auto type_of             = "culebra_runtime_type_of";
// Borrow-contract entries (see num_*_borrow above).
inline constexpr auto value_equal_borrow  = "culebra_runtime_value_equal_borrow";
inline constexpr auto value_less_borrow   = "culebra_runtime_value_less_borrow";
inline constexpr auto value_leq_borrow    = "culebra_runtime_value_leq_borrow";
inline constexpr auto value_greater_borrow =
    "culebra_runtime_value_greater_borrow";
inline constexpr auto value_geq_borrow    = "culebra_runtime_value_geq_borrow";
inline constexpr auto value_release       = "culebra_runtime_value_release";
inline constexpr auto value_retain        = "culebra_runtime_value_retain";
inline constexpr auto value_swap_owned    = "culebra_runtime_value_swap_owned";
inline constexpr auto value_to_display    = "culebra_runtime_value_to_display";
inline constexpr auto format_value        = "culebra_runtime_format_value";
inline constexpr auto write_file          = "culebra_runtime_write_file";
}  // namespace rt

}  // namespace culebra

