#pragma once

// Effects: the frames a `handle` body and the effect fns it calls run in, how
// a driver steps them, which clause answers a `perform`, and how a
// continuation is resumed twice.
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.
//
// A computation is a generator's frame (rt/gen.inc.h) suspended at a
// `perform`, whose request `[op, args, at]` it yields, or at a call of another
// effect fn, whose computation it yields. The frames suspended in one another
// are a stack, an Array, bottom first. What a suspension is answered with
// arrives there as if the call had returned or thrown, so a `try`, a `defer`
// and a scope in the body need nothing of their own.

// A reference of its own to what something else here goes on holding: a clause's
// arguments, a continuation's captures, what two forks both reach.
inline JitOwnedVal _jit_eff_share(const JitValue& v) {
  return JitOwnedVal::from_borrowed(v);
}

inline JitGenFrame* _jit_eff_of(const JitValue& v) {
  if (v.tag != TAG_OBJECT || !v.data) return nullptr;
  auto* g = reinterpret_cast<JitObject*>(v.data)->generator_frame();
  return g && g->is_effect ? g : nullptr;
}

inline JitValue _jit_eff_pop(JitArray* stack) {
  return stack->items[--stack->size];
}

// Leave a suspended frame as a `return` there would. What its defers throw
// replaces what `sent` brings.
inline void _jit_eff_close(JitGenFrame& g, JitGenSent& sent) {
  try {
    _jit_gen_close(g);
  } catch (...) {
    // thrown value: thrown again as it is, at the frame below's call.
    sent.error = std::current_exception();
  }
}

// The frame, not started yet, is one of the computation `id`. The cells of its
// parameters were made before it was.
inline void _jit_eff_join(JitGenFrame& g, int64_t id) {
  g.jit.computation = id;
  for (int32_t e : _jit_gen_point(g).owned)
    if (e & 1)
      if (auto* c = reinterpret_cast<JitCell*>(
              g.regs[static_cast<size_t>(e >> 1)].data))
        c->computation = id;
}

// Step the stack until the program has something to answer: the request of a
// `perform` (the stack is as it suspended), or the bottom frame's result (the
// stack is empty). `sent` answers the top frame first, and is empty after. What
// a frame throws is thrown at the call the frame below is suspended at.
inline JitValue _jit_eff_run(JitArray* stack, JitGenSent& sent) {
  culebra::gc::SafepointUnsafeScope unsafe;  // as _jit_invoke holds it
  JitThreadState& t = _jit_thread;
  const int64_t depth = t.depth;
  for (;;) {
    JitGenFrame* g = _jit_eff_of(stack->items[stack->size - 1]);
    JitValue out{TAG_NIL, 0};
    bool yielded = false;
    try {
      // The frames below count as the calls they are.
      t.depth = depth + static_cast<int64_t>(stack->size) - 1;
      g->jit.sent = &sent;
      yielded = g->resume(*g, out, /*closing=*/false);
      t.depth = depth;
    } catch (...) {
      t.depth = depth;
      g->jit.sent = nullptr;
      JitOwnedVal done(_jit_eff_pop(stack));
      const JitValue unread = std::exchange(sent.value, {TAG_NIL, 0});
      _culebra_value_release_impl(static_cast<int8_t>(unread.tag), unread.data);
      // A RecursionError at the door, the frame still as it suspended: it is
      // left from there, as its own body would be.
      const bool left = g->state != JitGenFrame::Suspended;
      if (left && stack->size == 0) throw;
      sent.error = std::current_exception();
      if (!left) _jit_eff_close(*g, sent);
      if (stack->size == 0) std::rethrow_exception(sent.error);
      continue;
    }
    if (!yielded) {
      JitOwnedVal done(_jit_eff_pop(stack));
      if (stack->size == 0) return out;
      sent.value = out;
    } else if (auto* callee = _jit_eff_of(out)) {
      _jit_eff_join(*callee, g->jit.computation);
      culebra_runtime_array_push(stack, out.tag, out.data);
    } else if (_jit_gen_point(*g).flags & JitGenPoint::kAtCall) {
      sent.value = out;  // the name was no effect fn's after all
    } else {
      return out;
    }
  }
}

// Leave the computation: nothing answers the `perform` it is suspended at, as
// its clause gave `signal`'s value for the whole `handle`. Each frame closes,
// top first. One that stands inside a `try` is thrown the signal instead,
// since a `defer` that throws on the way is that `try`'s to catch. Empty when
// every frame closed; else the program goes on with what it holds, as from
// _jit_eff_run.
inline std::optional<JitValue> _jit_eff_leave(JitArray* stack,
                                              const CulebraEffAbort& signal) {
  culebra::gc::SafepointUnsafeScope unsafe;
  JitGenSent sent;
  while (stack->size > 0 && !sent.error) {
    JitGenFrame& g = *_jit_eff_of(stack->items[stack->size - 1]);
    if (_jit_gen_point(g).flags & JitGenPoint::kInTry) {
      sent.error = std::make_exception_ptr(signal);
      break;
    }
    JitOwnedVal top(_jit_eff_pop(stack));
    _jit_eff_close(g, sent);
  }
  if (!sent.error) return std::nullopt;
  if (stack->size == 0) std::rethrow_exception(sent.error);
  return _jit_eff_run(stack, sent);
}

// A table of pointers, walked while it is short: a fork rarely meets more
// than a few.
template <class V>
class JitPtrMap {
  std::vector<std::pair<const void*, V>> v_;
  std::unordered_map<const void*, size_t> ix_;
  static constexpr size_t kWalked = 16;

 public:
  V* find(const void* k) {
    if (v_.size() > kWalked) {
      auto it = ix_.find(k);
      return it == ix_.end() ? nullptr : &v_[it->second].second;
    }
    for (auto& [p, v] : v_)
      if (p == k) return &v;
    return nullptr;
  }
  // False when `k` is in already.
  bool insert(const void* k, V v = {}) {
    if (find(k)) return false;
    v_.emplace_back(k, std::move(v));
    if (v_.size() > kWalked)
      for (size_t i = ix_.size(); i < v_.size(); i++) ix_.emplace(v_[i].first, i);
    return true;
  }
  auto begin() { return v_.begin(); }
  auto end() { return v_.end(); }
};

// What a copied frame is told of a for-in cursor. Its registers, from its base
// (vm.h ForSlot, which checks them): whether it is done with its iterator, the
// iterator, and the closures the walk read off it.
inline constexpr int32_t kJitForDisposed = 0;
inline constexpr int32_t kJitForIter = 4;
inline constexpr int32_t kJitForHasNext = 10;
inline constexpr int32_t kJitForNext = 11;
// The native fields of a lowered walk (jit/lowering.h for_cursor): words a
// cursor, and which of them is what it steps.
inline constexpr size_t kJitForScratch = 6;
inline constexpr size_t kJitForScratchSrc = 1;

template <JitIterFastFn... Steps>
inline bool _iter_steps_by(const JitIter* it) {
  return ((it->step == Steps) || ...);
}
// Whether a copy of `it`'s values is an iterator at the same place: its step
// keeps all it has in them and never writes into one, as `windows` does into
// its buffer.
inline bool _iter_is_its_values(const JitIter* it) {
  return it->is_its_values ||
         _iter_steps_by<
             &_iter_from_array_fast_fn, &_math_range_fast_fn, &_grid_fast_fn,
             &_iter_str_scalars_fast_fn, &_iter_code_points_fast_fn,
             &_iter_code_point_indices_fast_fn, &_iter_bytes_fast_fn,
             &_iter_from_object_pairs_fast_fn,
             &_iter_from_object_values_fast_fn>(it) ||
         _iter_steps_by<
             &_iter_guarded_step<&_iter_from_object_pairs_fast_fn>,
             &_iter_guarded_step<&_iter_from_object_values_fast_fn>,
             &_iter_guarded_step<&_iter_map_fast_fn>,
             &_iter_guarded_step<&_iter_filter_fast_fn>,
             &_iter_guarded_step<&_iter_take_fast_fn>,
             &_iter_guarded_step<&_iter_skip_fast_fn>,
             &_iter_guarded_step<&_iter_take_while_fast_fn>,
             &_iter_guarded_step<&_iter_skip_while_fast_fn>,
             &_iter_guarded_step<&_iter_enumerate_fast_fn>,
             &_iter_guarded_step<&_iter_chain_fast_fn>,
             &_iter_guarded_step<&_iter_zip_fast_fn>,
             &_iter_guarded_step<&_iter_step_by_fast_fn>,
             &_iter_guarded_step<&_iter_chunks_fast_fn>,
             &_iter_guarded_step<&_iter_chunk_by_fast_fn>,
             &_iter_guarded_step<&_iter_scan_fast_fn>,
             &_iter_guarded_step<&_iter_tap_fast_fn>>(it);
}

// A copy of a stack of suspended frames, for one more resume of it: a new
// computation, each variable of theirs the copy's own. A variable a closure
// reaches is a cell. The cells of the computation are copied, with the closures
// that reach one; anything else a frame holds is the value both hold. A
// literal half built is copied with what it holds so far. A `for`'s iterator is
// copied where the frame alone holds it, its variables included, and it is all
// its own values (_iter_is_its_values).
class JitEffFork {
  int64_t from_ = 0, to_ = 0;  // the computations' numbers
  JitPtrMap<bool> seen_, moves_;
  std::vector<JitClosure*> closures_;  // each in reach, walked in this order
  std::vector<JitCell*> cells_;
  // {p, q}: q is copied if p is.
  std::vector<std::pair<const void*, const void*>> follows_;
  JitPtrMap<JitClosure*> new_closure_;
  JitPtrMap<JitCell*> new_cell_;
  JitPtrMap<JitOwnedVal> new_iter_;

  static JitClosure* closure_of(const JitValue& v) {
    if (v.tag != TAG_FUNC || !v.data) return nullptr;
    // A method read off an object (`o.f`) is the closure it binds.
    auto* c = reinterpret_cast<JitClosure*>(v.data);
    return !(c->flags & JIT_CLOSURE_NATIVE) ||
                   c->fn_ptr == reinterpret_cast<void*>(&_jit_bound_method_thunk)
               ? c
               : nullptr;
  }
  void reach(JitClosure* c) {
    if (c && seen_.insert(c)) closures_.push_back(c);
  }
  void reach(JitCell* c) {
    if (!c || !seen_.insert(c)) return;
    cells_.push_back(c);
    if (c->computation == from_) moves_.insert(c);
    if (auto* f = closure_of(c->value)) {
      follows_.emplace_back(f, c);
      reach(f);
    }
  }
  void reach_from(JitClosure* c) {
    if (_jit_is_multifn_dispatcher(c)) {
      std::vector<void*> bodies;
      _jit_multifn_push_bodies(c, bodies);
      for (void* p : bodies) {
        follows_.emplace_back(p, c);
        follows_.emplace_back(c, p);
        reach(static_cast<JitClosure*>(p));
      }
      return;
    }
    for (size_t i = 0; i < c->n_captures; i++) {
      if (!c->captures[i]) continue;
      follows_.emplace_back(c->captures[i], c);
      reach(c->captures[i]);
    }
  }

  // The slot holds a closure a walk read off an iterator that is not copied
  // (one that is copied answers with natives): the walk's, as it is.
  static bool walks_by(const JitGenFrame& g, int32_t slot) {
    return std::ranges::any_of(_jit_gen_point(g).cursors, [&](int32_t base) {
      return slot == base + kJitForHasNext || slot == base + kJitForNext;
    });
  }

  // Each value an iterator and those below it hold.
  template <class F>
  static void each_iter_value(const JitValue& it, F&& f) {
    _jit_handle_each_value(
        reinterpret_cast<JitObject*>(it.data), [&](JitValue& v) {
          f(v);
          if (v.tag == TAG_OBJECT && _jit_iter_of(v)) each_iter_value(v, f);
        });
  }
  // `to` is the copy of `from`, and each iterator it pulls from of that one's:
  // a variable may hold one.
  void map_iter(const JitValue& from, const JitValue& to) {
    if (!new_iter_.insert(reinterpret_cast<const void*>(from.data),
                          _jit_eff_share(to)))
      return;
    auto *a = _jit_iter_of(from), *b = _jit_iter_of(to);
    for (size_t k = 0; k < a->n_ups; k++) map_iter(a->up(k).iter, b->up(k).iter);
  }
  void reach_iters(const JitGenFrame& g) {
    const auto at = _jit_gen_point(g);
    if (at.cursors.empty()) return;
    // How many counts the frame itself has on an iterator.
    JitPtrMap<int64_t> held;
    for (int32_t e : at.owned) {
      const JitValue& r = g.regs[static_cast<size_t>(e >> 1)];
      if ((e & 1) || r.tag != TAG_OBJECT || !_jit_iter_of(r)) continue;
      auto* o = reinterpret_cast<const void*>(r.data);
      if (!held.insert(o, 1)) ++*held.find(o);
    }
    auto alone = [&](const JitValue& v, int64_t counts, auto&& self) -> bool {
      auto* o = reinterpret_cast<JitObject*>(v.data);
      if (auto* n = held.find(o)) counts += *n;
      auto* iter = _jit_iter_of(v);
      if (!iter || o->refcount != counts || !_iter_is_its_values(iter))
        return false;
      for (size_t k = 0; k < iter->n_ups; k++)
        if (!self(iter->up(k).iter, 1, self)) return false;
      return true;
    };
    for (int32_t base : at.cursors) {
      const JitValue v = g.regs[static_cast<size_t>(base + kJitForIter)];
      if (v.tag != TAG_OBJECT || !_jit_iter_of(v)) continue;
      auto* o = reinterpret_cast<const void*>(v.data);
      if (new_iter_.find(o) || !alone(v, 0, alone)) continue;
      JitOwnedVal fork(_iter_fork(v));
      each_iter_value(fork.borrow(),
                      [&](JitValue& w) { reach(closure_of(w)); });
      map_iter(v, fork.borrow());
    }
  }

  // `v` as the fork has it, +1.
  JitValue own(JitValue v) {
    if (v.tag == TAG_FUNC) {
      if (auto** c = new_closure_.find(reinterpret_cast<const void*>(v.data)))
        v.data = reinterpret_cast<int64_t>(*c);
    } else if (v.tag == TAG_OBJECT) {
      if (auto* it = new_iter_.find(reinterpret_cast<const void*>(v.data)))
        v = it->borrow();
    }
    return _jit_eff_share(v).consume();
  }
  JitCell* own(JitCell* c) {
    if (auto** n = new_cell_.find(c)) c = *n;
    if (c) c->refcount++;
    return c;
  }

  static bool is_filling(const JitGenPoint& at, int32_t slot) {
    return std::ranges::contains(at.filling, slot);
  }
  template <class F>
  static void each_filled(const JitValue& v, F&& f) {
    if (v.tag == TAG_OBJECT)
      _jit_each_own_entry(
          reinterpret_cast<JitObject*>(v.data),
          [&](std::string_view, const JitObjectEntry& e) { f(e.value); },
          [&](const JitHashedKey&, const JitObjectEntry& e) { f(e.value); });
    else
      for (auto* a = reinterpret_cast<const JitArray*>(v.data);
           const auto& e : std::span(a->items, a->size))
        f(e);
  }
  // A literal being built, as far as it is, +1. Its keys are hashed and no two
  // are equal, so none of the program's code runs.
  JitValue refill(const JitValue& v) {
    if (v.tag == TAG_OBJECT) {
      const auto* from = reinterpret_cast<const JitObject*>(v.data);
      auto* to = culebra_runtime_object_new();
      // The code after the suspension may fill a slot by its index.
      to->shape = from->shape;
      for (const auto& e : from->slots)
        to->slots.push_back({own(e.value), e.mut});
      if (from->key_order) {
        to->key_order = new std::vector(*from->key_order);
        for (const auto& k : *to->key_order)
          culebra_runtime_value_retain(k.value().tag, k.value().data);
      }
      if (from->non_string_props) {
        to->non_string_props =
            new JitObject::AnyKeyMap(*from->non_string_props);
        for (auto& [k, e] : *to->non_string_props) {
          culebra_runtime_value_retain(k.value().tag, k.value().data);
          e.value = own(e.value);
        }
      }
      if (from->is_dict) to->become_dict();
      if (from->has_drop) _jit_owned_bind_drop(to);
      return {TAG_OBJECT, reinterpret_cast<int64_t>(to)};
    }
    const auto* from = reinterpret_cast<const JitArray*>(v.data);
    const auto room = static_cast<int64_t>(from->capacity);
    auto* to = v.tag == TAG_TUPLE ? culebra_runtime_tuple_new(room)
                                  : culebra_runtime_array_new_reserved(room);
    for (const JitValue& e : std::span(from->items, from->size))
      to->items[to->size++] = own(e);
    return {v.tag, reinterpret_cast<int64_t>(to)};
  }

  void copy_variables() {
    for (size_t i = 0; i < closures_.size(); i++) reach_from(closures_[i]);
    std::ranges::sort(follows_);
    std::vector<const void*> todo;
    for (auto& [p, _] : moves_) todo.push_back(p);
    while (!todo.empty()) {
      const void* p = todo.back();
      todo.pop_back();
      auto by = &std::pair<const void*, const void*>::first;
      for (auto& [_, q] : std::ranges::equal_range(follows_, p, {}, by))
        if (moves_.insert(q)) todo.push_back(q);
    }
    std::unordered_map<JitClosure*, JitClosure*> bodies;
    for (auto* c : closures_)
      if (moves_.find(c) && !_jit_is_multifn_dispatcher(c)) {
        auto* n = culebra_runtime_closure_new(c->fn_ptr, c->n_captures,
                                              c->arity, c->flags, c->meta);
        new_closure_.insert(c, n);
        bodies.emplace(c, n);
      }
    for (auto* c : closures_)
      if (moves_.find(c) && _jit_is_multifn_dispatcher(c))
        new_closure_.insert(c, _jit_multifn_copy(c, bodies));
    for (auto* c : cells_)
      if (moves_.find(c)) {
        auto* n = culebra_runtime_cell_new(TAG_NIL, 0);
        n->computation = c->computation == from_ ? to_ : c->computation;
        new_cell_.insert(c, n);
      }
    for (auto& [c, n] : new_cell_)
      n->value = own(static_cast<const JitCell*>(c)->value);
    for (auto& [p, n] : bodies)
      for (size_t i = 0; i < p->n_captures; i++)
        n->captures[i] = own(p->captures[i]);
    for (auto& [_, it] : new_iter_)
      each_iter_value(it.borrow(), [&](JitValue& w) {
        if (auto* c = closure_of(w); c && new_closure_.find(c)) {
          JitValue n = own(w);
          _jit_replace_value(w, static_cast<int8_t>(n.tag), n.data);
        }
      });
  }

  JitValue copy_frame(const JitGenFrame& g) {
    JitOwnedVal cls(own({TAG_FUNC, reinterpret_cast<int64_t>(g.cls)}));
    auto* n = _jit_gen_frame_new(
        reinterpret_cast<JitClosure*>(cls.borrow().data), g.owned, g.resume);
    n->is_effect = true;
    n->body = g.body;
    n->counts_frame = g.counts_frame;
    n->regs = g.regs;
    const auto at = _jit_gen_point(g);
    for (int32_t e : at.owned) {
      JitValue& r = n->regs[static_cast<size_t>(e >> 1)];
      if (e & 1)
        r.data = reinterpret_cast<int64_t>(own(reinterpret_cast<JitCell*>(r.data)));
      else
        r = r.tag == TAG_FUNC && walks_by(g, e >> 1)
                ? _jit_eff_share(r).consume()
            : is_filling(at, e >> 1) ? refill(r)
                                     : own(r);
    }
    const auto captures = _jit_gen_captures(g);
    for (size_t i = 0; i < captures.size(); i++)
      n->regs[static_cast<size_t>(captures[i])].data =
          reinterpret_cast<int64_t>(n->cls->captures[i]);
    // An iterator every fork walks is none of theirs to close: it goes with
    // its last holder.
    for (int32_t base : at.cursors) {
      const JitValue& it = g.regs[static_cast<size_t>(base + kJitForIter)];
      if (it.tag == TAG_OBJECT &&
          !new_iter_.find(reinterpret_cast<const void*>(it.data)))
        n->regs[static_cast<size_t>(base + kJitForDisposed)] = {TAG_LONG, 1};
    }
    n->marks = g.marks;
    n->scratch = g.scratch;
    // A lowered walk's native fields: the iterator it steps is a word of them.
    for (size_t i = kJitForScratchSrc; i < n->scratch.size();
         i += kJitForScratch)
      if (auto* it = new_iter_.find(reinterpret_cast<const void*>(n->scratch[i])))
        n->scratch[i] = it->borrow().data;
    for (const auto& d : g.defers) n->defers.push_back(own(d));
    n->defer_base = g.defer_base;
    n->jit = g.jit;
    n->jit.regs = n->regs.data();
    n->jit.marks = n->marks.data();
    n->jit.scratch = n->scratch.data();
    n->jit.computation = to_;
    n->prog = g.prog;
    n->chunk = g.chunk;
    n->pc = g.pc;
    return _jit_gen_iterator(n);
  }

 public:
  JitArray* operator()(const JitArray* stack) {
    culebra::gc::Heap::CollectPause pause(_gc_heap());
    from_ = _jit_eff_of(stack->items[0])->jit.computation;
    to_ = ++_jit_effects().computations;
    for (size_t i = 0; i < stack->size; i++) {
      const JitGenFrame& g = *_jit_eff_of(stack->items[i]);
      _jit_gen_each_owned(
          g, [&](const JitValue& v) { reach(closure_of(v)); },
          [&](JitCell* c) { reach(c); });
      for (int32_t s : _jit_gen_point(g).filling)
        each_filled(g.regs[static_cast<size_t>(s)],
                    [&](const JitValue& v) { reach(closure_of(v)); });
      reach_iters(g);
    }
    copy_variables();
    auto* out = culebra_runtime_array_new();
    for (size_t i = 0; i < stack->size; i++) {
      JitValue f = copy_frame(*_jit_eff_of(stack->items[i]));
      culebra_runtime_array_push(out, f.tag, f.data);
    }
    for (auto& [_, n] : new_closure_)
      culebra_runtime_value_release(TAG_FUNC, reinterpret_cast<int64_t>(n));
    for (auto& [_, n] : new_cell_) _culebra_cell_release(n);
    return out;
  }
};

// --- Which clause answers, and with what ---

// A `perform` as the program suspended at it, or an ordinary fn's.
struct JitEffRequest {
  std::string_view op;
  JitArray* args;
  _JitPos at;
};

// The clause in reach, which takes what the request passes.
inline const JitEffClause& _jit_eff_clause(const JitEffRequest& q) {
  const auto op = q.op;
  auto& clauses = _jit_effects().clauses;
  auto it = clauses.find(op);
  if (it == clauses.end() || it->second.empty())
    throw JitEffRefusal{"EffectError",
                        culebra::format("no handler for effect '{}'", op), q.at};
  const JitEffClause& c = it->second.back();
  const size_t n = q.args->size, takes = c.fn->arity - 1;
  if (n != takes)
    throw JitEffRefusal{
        "ArityError",
        culebra::effect_clause_arity_words(op, takes, std::to_string(n)),
        _jit_unpack_pos(c.at)};
  return c;
}
[[noreturn]] inline void _jit_eff_no_continuation(const JitEffRequest& q) {
  throw JitEffRefusal{
      "EffectError",
      culebra::format(
          "effect '{}' reached a full-control handler (non-tail `resume`) from "
          "outside an `effect fn`; declare the performing fn as `effect fn` so "
          "the continuation can be captured",
          q.op),
      q.at};
}

// Run a clause on the request's arguments and `resume` (borrowed), as a call
// standing at the `perform`.
inline JitValue _jit_eff_answer(const JitEffClause& c, const JitEffRequest& q,
                                JitValue resume) {
  const size_t n = q.args->size;
  std::array<JitValue, 8> few;
  std::vector<JitValue> many;
  JitValue* slab = few.data();
  if (n >= few.size()) {
    many.resize(n + 1);
    slab = many.data();
  }
  std::copy_n(q.args->items, n, slab);
  if (q.args->refcount == 1)
    q.args->size = 0;  // moved
  else
    for (size_t i = 0; i < n; i++) slab[i] = _jit_eff_share(slab[i]).consume();
  slab[n] = _jit_eff_share(resume).consume();
  culebra_runtime_set_call_site(q.at.line, q.at.col);
  return _jit_invoke(c.fn, {TAG_NO_SELF, 0}, static_cast<int64_t>(n) + 1, slab);
}

// `resume(v = nil)`.
inline const JitParamMeta* _jit_eff_resume_meta() {
  static const JitParamMeta* const meta = _jit_make_handle_meta({"v"}, {true});
  return meta;
}
// What a clause that resumes last of all is handed: its value is the
// `perform`'s, which the code around it goes on with.
inline void _jit_eff_identity_fn(JitValue* ret, JitClosure*, int8_t, int64_t,
                                 int64_t n, JitValue* args) {
  *ret = n > 0 && args[0].tag != TAG_UNFILLED
             ? _jit_eff_share(args[0]).consume()
             : JitValue{TAG_NIL, 0};
}
inline JitValue _jit_eff_identity() {
  auto& held = _jit_effects().identity;
  if (held.borrow().tag != TAG_FUNC)
    held = JitOwnedVal(TAG_FUNC, reinterpret_cast<int64_t>(_jit_make_handle_method(
                                     _jit_native<_jit_eff_identity_fn>, 1,
                                     _jit_eff_resume_meta())));
  return held.borrow();
}

// What a clause that never resumes ends its `handle` with.
inline CulebraEffAbort _jit_eff_signal(const JitEffClause& c,
                                       const JitEffRequest& q) {
  return {c.handle, std::make_shared<JitCarried>(
                        _jit_eff_answer(c, q, _jit_eff_identity()))};
}

inline JitValue _jit_eff_drive(JitOwnedVal stack, JitGenSent& sent,
                               int64_t handle, JitValue ret);

// A continuation: each call goes on with a copy of the stack. Captures the
// stack, the `handle`'s return clause or nil, and its number.
inline void _jit_eff_resume_fn(JitValue* ret, JitClosure* cls, int8_t, int64_t,
                               int64_t n, JitValue* args) {
  const auto* stack =
      reinterpret_cast<const JitArray*>(cls->captures[0]->value.data);
  JitGenSent sent;
  _jit_eff_identity_fn(&sent.value, nullptr, 0, 0, n, args);
  JitOwnedVal fork(TAG_ARRAY,
                   reinterpret_cast<int64_t>(JitEffFork{}(stack)));
  *ret = _jit_eff_drive(std::move(fork), sent, cls->captures[2]->value.data,
                        cls->captures[1]->value);
}
inline bool _jit_is_continuation(const JitClosure* c) {
  return c->fn_ptr ==
         reinterpret_cast<void*>(_jit_native<_jit_eff_resume_fn>.entry());
}
inline JitOwnedVal _jit_eff_continuation(const JitOwnedVal& stack,
                                         int64_t handle, JitValue ret) {
  auto* c = _jit_native_closure(_jit_native<_jit_eff_resume_fn>, 3, 1, 0,
                                _jit_eff_resume_meta());
  JitOwnedVal out(TAG_FUNC, reinterpret_cast<int64_t>(c));
  const JitValue held[] = {stack.borrow(), ret, {TAG_LONG, handle}};
  for (size_t i = 0; i < std::size(held); i++) {
    auto* cell = culebra_runtime_cell_new(TAG_NIL, 0);
    cell->value = _jit_eff_share(held[i]).consume();
    c->captures[i] = cell;
  }
  return out;
}

// Run a computation to its end, each `perform` answered by the clause in
// reach. `handle` is the one it is the body of, whose return clause `ret`
// maps its value, or 0 for an effect fn that ordinary code called: what is
// around such a call is no frame of the stack, so no continuation can be had.
// The signal of this `handle` ends here, at the innermost run of its body.
inline JitValue _jit_eff_drive(JitOwnedVal held, JitGenSent& sent,
                               int64_t handle, JitValue ret) {
  auto* stack = reinterpret_cast<JitArray*>(held.borrow().data);
  auto value_of = [](const CulebraEffAbort& a) {
    return _jit_eff_share(a.value->v).consume();
  };
  try {
    JitValue got = _jit_eff_run(stack, sent);
    while (stack->size > 0) {
      JitOwnedVal request(got);
      const JitValue* r = reinterpret_cast<const JitArray*>(got.data)->items;
      const JitEffRequest q{_culebra_str_view(r[0].tag, r[0].data),
                            reinterpret_cast<JitArray*>(r[1].data),
                            _jit_unpack_pos(r[2].data)};
      // Copied out of the table: what the clause runs may enter a `handle`.
      std::optional<JitEffClause> full;
      std::optional<CulebraEffAbort> signal;
      try {
        const JitEffClause c = _jit_eff_clause(q);
        if (c.how == 'a')
          signal = _jit_eff_signal(c, q);
        else if (c.how == 't')
          sent.value = _jit_eff_answer(c, q, _jit_eff_identity());
        else if (handle)
          full = c;
        else
          _jit_eff_no_continuation(q);
      } catch (const CulebraEffAbort& a) {
        signal = a;
      } catch (const JitEffRefusal& r) {
        sent.refusal = r;
      } catch (...) {
        // thrown value: thrown again as it is, at the `perform`.
        sent.error = std::current_exception();
      }
      if (full) {
        try {
          return _jit_eff_answer(
              *full, q, _jit_eff_continuation(held, handle, ret).borrow());
        } catch (const CulebraEffAbort& a) {
          if (stack->refcount != 1) throw;  // the continuation was kept
          signal = a;
        }
      }
      if (!signal) {
        got = _jit_eff_run(stack, sent);
      } else if (auto on = _jit_eff_leave(stack, *signal)) {
        got = *on;
      } else {
        if (signal->handle != handle) throw *signal;
        return value_of(*signal);
      }
    }
    if (ret.tag != TAG_FUNC) return got;
    return _culebra_invoke1(reinterpret_cast<JitClosure*>(ret.data), got);
  } catch (const CulebraEffAbort& a) {
    if (a.handle != handle) throw;
    return value_of(a);
  }
}

// Run a computation (+1) that has not started to its end.
inline JitValue _jit_eff_start(JitValue body, int64_t handle, JitValue ret) {
  JitOwnedVal stack(
      TAG_ARRAY, reinterpret_cast<int64_t>(culebra_runtime_array_new()));
  _jit_eff_join(*_jit_eff_of(body), ++_jit_effects().computations);
  culebra_runtime_array_push(reinterpret_cast<JitArray*>(stack.borrow().data),
                             body.tag, body.data);
  JitGenSent sent;
  return _jit_eff_drive(std::move(stack), sent, handle, ret);
}

// An effect fn called from ordinary code: the computation (+1) runs to its
// end at the call.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue
culebra_runtime_eff_enter(int8_t tag, int64_t data) {
  return _jit_eff_start({tag, data}, 0, {TAG_NIL, 0});
}

// A `perform` in ordinary code, where the native stack is the continuation.
inline JitValue _jit_eff_perform(const JitEffRequest& q) {
  try {
    const JitEffClause c = _jit_eff_clause(q);
    if (c.how == 'f') _jit_eff_no_continuation(q);
    if (c.how == 'a') throw _jit_eff_signal(c, q);
    return _jit_eff_answer(c, q, _jit_eff_identity());
  } catch (const JitEffRefusal& r) {
    r.raise();
  }
}

// `handle`: `a` is the body, the return clause or nil, and four values a
// clause: its operation, its class (JitEffClause::how), where it is written,
// its function.
inline JitValue _jit_eff_handle(const JitValue* a, int64_t n) {
  struct InReach {
    JitEffects& effects;
    std::span<const JitValue> clauses;
    size_t entered = 0;
    std::vector<JitEffClause>& of(size_t i) {
      return effects.clauses[_str_of(clauses[i])];
    }
    static std::string _str_of(const JitValue& op) {
      return std::string(_culebra_str_view(op.tag, op.data));
    }
    ~InReach() {
      for (size_t i = 0; i < entered; i += 4) of(i).pop_back();
    }
  } reach{_jit_effects(), {a + 2, static_cast<size_t>(n - 2)}};
  const int64_t handle = ++reach.effects.handles;
  for (size_t i = 0; i < reach.clauses.size(); i += 4) {
    const JitValue* c = &reach.clauses[i];
    reach.of(i).push_back({_culebra_str_view(c[1].tag, c[1].data)[0],
                           reinterpret_cast<JitClosure*>(c[3].data), c[2].data,
                           handle});
    reach.entered = i + 4;
  }
  JitValue body = _jit_invoke(reinterpret_cast<JitClosure*>(a[0].data),
                              {TAG_NO_SELF, kJitEffStart}, 0, nullptr);
  return _jit_eff_start(body, handle, a[1]);
}
