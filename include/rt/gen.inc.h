#pragma once

// A generator's frame, kept off the stack between resumes, and the iterator
// it is to the program.
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.
//
// A generator fn compiled as written suspends at GenStart and at each Yield.
// What it holds while suspended lives here: its registers and owned marks,
// its pending defers (cut off the Runtime's one defer stack), the value
// has_next() pulled ahead. The engine that made the frame resumes it: the
// executor copies the registers to a window on the machine stack and runs
// its dispatch loop (vm.h), a lowered body works in them where they are
// (jit/lowering.h). Everything else about a frame is the same for both and
// is below: how the collector reads it, how it dies, the iterator protocol.

// What a lowered generator body reads and writes by offset. `state` is the
// one field the executor keeps too: which suspension point the frame is at.
struct JitGenRegs {
  JitValue* regs;       // the frame's registers, in place of allocas
  int64_t* marks;       // its owned marks
  int64_t* scratch;     // the for-in cursors' native fields
  int64_t state;        // which suspension point; 0 until GenStart
  int64_t yielded;      // the body left through a Yield
  int64_t closing;      // this resume closes the generator
  int64_t defer_delta;  // how far the defer stack moved since the yield
  int64_t depth;        // the recursion depth this resume entered at
  // What this resume answers an effect computation's suspension with; it sits
  // in the driver's frame.
  struct JitGenSent* sent;
  int64_t computation;  // JitCell::computation of the variables it makes
};
using JitGenBody = void (*)(JitValue*, JitClosure*, int8_t, int64_t, int64_t,
                            JitValue*, JitGenRegs*);

// An error the driver of a computation has for a `perform`, raised where that
// stands so that its trace is the calls open there.
struct JitEffRefusal {
  std::string kind, message;
  _JitPos at;
  [[noreturn]] void raise() const {
    throw culebra::CulebraError(kind, message, at.line, at.col);
  }
};

// What a resume hands the suspension point: a value, or a throw to raise
// there.
struct JitGenSent {
  JitValue value{TAG_NIL, 0};  // +1
  std::exception_ptr error;
  std::optional<JitEffRefusal> refusal;
};

struct JitGenFrame {
  JitGenRegs jit{};
  // Runs the body from where it is suspended to its next yield (true, the
  // value in `out`) or to its end (false, its result there). `closing`: the
  // body leaves from the suspension point as a `return` there would, and
  // never yields.
  bool (*resume)(JitGenFrame&, JitValue& out, bool closing) = nullptr;
  JitGenBody body = nullptr;  // a lowered body's entry
  bool counts_frame = false;
  // The stack map: what the compiler says of each suspension point
  // (_jit_gen_point), derived from the unwind tables (vm.h
  // chunk_gen_owned_table); a lowered body carries it as a constant. Laid out
  // as the number of points, where each point's record starts and where the
  // captures' (_jit_gen_captures), then those.
  const int32_t* owned = nullptr;
  // The object this hangs off (JitObject::gen_frame): the generator's
  // iterator, which is what the collector traces. Not owned.
  JitObject* self = nullptr;
  // The Runtime's heap and defer stack, resolved once where the frame is made
  // (a frame never leaves its Runtime: a generator is not Sendable), so a
  // resume reaches them without a thread-local lookup apiece.
  culebra::gc::Heap* heap = nullptr;
  std::vector<JitValue>* defer_stack = nullptr;
  JitClosure* cls = nullptr;     // +1
  std::vector<JitValue> regs;    // owned while suspended
  std::vector<int64_t> marks;
  std::vector<int64_t> scratch;
  std::vector<JitValue> defers;  // pending, off the defer stack
  int64_t defer_base = 0;        // the height they sat on
  // Running: the body is on the machine stack (a lowered one works in
  // `regs` directly), and the frame object is on the heap's active list.
  // Dying: the frame object's count reached zero with the frame never
  // closed, and its references are being released.
  enum State { Suspended, Running, Done, Dying } state = Suspended;
  bool has_la = false;           // a value pulled by has_next()
  JitValue la{TAG_NIL, 0};
  // The executor's own: which chunk of which program, and where in it.
  const void* prog = nullptr;
  int32_t chunk = -1;
  size_t pc = 0;
  // An effect computation (rt/eff.inc.h): an effect fn's or a handle's body,
  // which a driver steps.
  bool is_effect = false;
};

// The stack map's record for the point `g` is suspended at: its flags, how
// many of each list follow, then the lists.
struct JitGenPoint {
  // The suspension stands inside a `try` of its own frame.
  static constexpr int32_t kInTry = 1;
  // It waits for an effect fn it called, rather than for a `perform`.
  static constexpr int32_t kAtCall = 2;
  int32_t flags = 0;
  // The slots that own a reference, each as `slot * 2 + is_cell`.
  std::span<const int32_t> owned;
  // The base slot of each for-in cursor that is open.
  std::span<const int32_t> cursors;
  // The owned slots whose Array, Tuple or Object is still being filled.
  std::span<const int32_t> filling;
};
inline JitGenPoint _jit_gen_point(const JitGenFrame& g) {
  int64_t k = g.jit.state;
  if (!g.owned || k < 1 || k > g.owned[0]) return {};
  const int32_t* at = g.owned + g.owned[k];
  const int32_t* owned = at + 4;
  const int32_t* cursors = owned + at[1];
  const int32_t* filling = cursors + at[2];
  return {at[0], {owned, cursors}, {cursors, filling}, {filling, filling + at[3]}};
}
// The slots that borrow a cell of the frame's closure, by the capture's index.
inline std::span<const int32_t> _jit_gen_captures(const JitGenFrame& g) {
  const int32_t* at = g.owned + g.owned[g.owned[0] + 1];
  return {at + 1, static_cast<size_t>(at[0])};
}

// Every reference a suspended frame owns: its registers' (the stack map),
// its pending defers, the value has_next() pulled ahead, its closure.
template <class V, class C>
inline void _jit_gen_each_owned(const JitGenFrame& g, V&& value, C&& cell) {
  for (int32_t e : _jit_gen_point(g).owned) {
    const JitValue& r = g.regs[static_cast<size_t>(e >> 1)];
    if (e & 1) {
      if (r.data) cell(reinterpret_cast<JitCell*>(r.data));
    } else {
      value(r);
    }
  }
  for (const auto& v : g.defers) value(v);
  if (g.has_la) value(g.la);
  value(JitValue{TAG_FUNC, reinterpret_cast<int64_t>(g.cls)});
}

// What a computation was resumed with, its suspension's value: +1, or thrown.
// Nothing when it is being closed.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_gen_answer(
    JitValue* out, JitGenRegs* g) {
  if (g->closing) return;
  JitGenSent& s = *std::exchange(g->sent, nullptr);
  if (s.refusal) std::exchange(s.refusal, std::nullopt)->raise();
  if (s.error) std::rethrow_exception(std::exchange(s.error, nullptr));
  *out = std::exchange(s.value, JitValue{TAG_NIL, 0});
}

// The collector's view of a frame. Suspended, it is the exact set above, so
// the refcount arithmetic may subtract each. Running or dying, the heap
// leaves it out of that arithmetic and only marks through it: every payload
// is a candidate, by the machine-stack scan's rule (a cell slot's JitCell
// and a cursor's closures ride a tag that does not say so).
inline void _jit_gen_frame_children(const JitGenFrame* frame,
                                    std::vector<void*>& out) {
  const JitGenFrame& g = *frame;
  switch (g.state) {
    case JitGenFrame::Suspended:
      _jit_gen_each_owned(
          g, [&](const JitValue& v) { _gc_push_value(out, v); },
          [&](JitCell* c) { out.push_back(c); });
      break;
    case JitGenFrame::Done:
      if (g.has_la) _gc_push_value(out, g.la);
      out.push_back(g.cls);
      break;
    case JitGenFrame::Running:
    case JitGenFrame::Dying:
      for (const auto& v : g.regs)
        if (v.data) out.push_back(reinterpret_cast<void*>(v.data));
      for (const auto& v : g.defers) _gc_push_value(out, v);
      if (g.has_la) _gc_push_value(out, g.la);
      out.push_back(g.cls);
      break;
  }
}

// The same exact set with its types, for the owned-scope trial deletion: a
// frame that is not suspended explains nothing.
inline void _jit_gen_frame_edges(const JitGenFrame* frame,
                                 std::vector<JitValue>& values,
                                 std::vector<JitCell*>& cells) {
  const JitGenFrame& g = *frame;
  if (g.state != JitGenFrame::Suspended) return;
  _jit_gen_each_owned(
      g, [&](const JitValue& v) { values.push_back(v); },
      [&](JitCell* c) { cells.push_back(c); });
}

// The frame object's count reached zero. A frame its iterator closed owns
// only its closure by now; one that was never closed (the iterator's drop
// was suppressed, as at program exit) lets go of what it holds without
// running its defers.
inline void _jit_gen_frame_release(JitGenFrame* g) {
  if (g->state == JitGenFrame::Suspended) {
    std::vector<JitValue> values;
    std::vector<JitCell*> cells;
    _jit_gen_frame_edges(g, values, cells);
    g->state = JitGenFrame::Dying;
    for (const auto& v : values)
      _culebra_value_release_impl(static_cast<int8_t>(v.tag), v.data);
    for (auto* c : cells) culebra_runtime_cell_release(c);
  } else {
    if (g->has_la)
      _culebra_value_release_impl(static_cast<int8_t>(g->la.tag), g->la.data);
    _culebra_value_release_impl(TAG_FUNC, reinterpret_cast<int64_t>(g->cls));
  }
  delete g;
}

// Swept: its references are the collector's to reclaim, each by its own
// sweep entry.
inline void _jit_gen_frame_sweep(JitGenFrame* g) { delete g; }

// The body is about to run / has left: see Heap::begin_active. The count
// held across the run keeps the frame object for the body's own sake — a
// body can let go of the last reference to its iterator.
struct JitGenActive {
  JitGenFrame& g;
  culebra::gc::Heap& heap;
  explicit JitGenActive(JitGenFrame& g_) : g(g_), heap(*g_.heap) {
    g.self->refcount++;
    heap.begin_active(g.self);
    g.state = JitGenFrame::Running;
  }
  void leave(JitGenFrame::State st) { g.state = st; }
  ~JitGenActive() {
    if (g.state == JitGenFrame::Running) g.state = JitGenFrame::Done;
    heap.end_active(g.self);
    _culebra_value_release_impl(TAG_OBJECT, reinterpret_cast<int64_t>(g.self));
  }
};

// The frame's pending defers go back on the defer stack; how far they sit
// from where they were cut off.
inline int64_t _jit_gen_defers_back(JitGenFrame& g) {
  auto& ds = *g.defer_stack;
  int64_t base = static_cast<int64_t>(ds.size());
  ds.insert(ds.end(), g.defers.begin(), g.defers.end());
  g.defers.clear();
  int64_t delta = base - g.defer_base;
  g.defer_base = base;
  return delta;
}
// And off it again, at a yield.
inline void _jit_gen_defers_away(JitGenFrame& g) {
  auto& ds = *g.defer_stack;
  g.defers.assign(ds.begin() + g.defer_base, ds.end());
  ds.resize(static_cast<size_t>(g.defer_base));
}

// A lowered body's resume: the defers go back and the body is told how far
// they moved; the registers never left the heap.
inline bool _jit_gen_resume_lowered(JitGenFrame& g, JitValue& out,
                                    bool closing) {
  // The depth first: a RecursionError here leaves the frame suspended and
  // whole, nothing of it having moved.
  JitThreadState& t = _jit_thread;  // the one lookup, for enter and leave
  g.jit.depth = g.counts_frame ? _jit_recursion_enter(t) : -1;
  g.jit.defer_delta = _jit_gen_defers_back(g);
  JitGenActive active(g);  // a throw out of the body leaves the frame Done
  g.jit.yielded = 0;
  g.jit.closing = closing ? 1 : 0;
  JitValue rv{TAG_NIL, 0};
  g.body(&rv, g.cls, TAG_NO_SELF, 0, 0, nullptr, &g.jit);
  if (!g.jit.yielded) {
    out = rv;
    return false;
  }
  if (g.counts_frame) --t.depth;
  _jit_gen_defers_away(g);
  active.leave(JitGenFrame::Suspended);
  out = rv;
  return true;
}

// Leave a suspended frame for good: its scopes' pending defers run and its
// bindings release, as a `return` at the suspension would have it.
inline void _jit_gen_close(JitGenFrame& g) {
  if (g.has_la) {
    g.has_la = false;
    _culebra_value_release_impl(static_cast<int8_t>(g.la.tag), g.la.data);
  }
  if (g.state != JitGenFrame::Suspended) return;
  JitValue rv{TAG_NIL, 0};
  g.resume(g, rv, /*closing=*/true);
  _culebra_value_release_impl(static_cast<int8_t>(rv.tag), rv.data);
}

// Pull a value ahead, as has_next() must: true when one is in hand.
inline bool _jit_gen_fill(JitGenFrame* g) {
  if (g->has_la) return true;
  if (g->state == JitGenFrame::Done) return false;
  if (g->state == JitGenFrame::Running)
    throw culebra::CulebraError("ValueError", "generator already running");
  JitValue v{TAG_NIL, 0};
  if (!g->resume(*g, v, /*closing=*/false)) {
    _culebra_value_release_impl(static_cast<int8_t>(v.tag), v.data);
    return false;
  }
  g->la = v;
  g->has_la = true;
  return true;
}

// The iterator's methods are the same natives for every generator, on the
// one meta: each reads its frame from the receiver. A method read off the
// object is bound to it on the way out (culebra_runtime_bind_method_value),
// so the receiver is a generator however the call was spelled.
inline JitGenFrame* _jit_gen_of(int8_t st, int64_t sd) {
  if (st == TAG_OBJECT) {
    if (auto* g = reinterpret_cast<JitObject*>(sd)->generator_frame()) return g;
  }
  throw culebra::CulebraError("TypeError",
                              "a generator's method was called on a value "
                              "that is not a generator");
}
inline void _jit_gen_has_next_fn(JitValue* ret, JitClosure*, int8_t st,
                                 int64_t sd, int64_t, JitValue*) {
  *ret = {TAG_BOOL, _jit_gen_fill(_jit_gen_of(st, sd)) ? 1 : 0};
}
// A value in hand, handed over: the lookahead's +1 goes to the caller.
inline bool _jit_gen_pull(JitGenFrame* g, JitValue& out) {
  if (!_jit_gen_fill(g)) return false;
  g->has_la = false;
  out = g->la;
  return true;
}
inline void _jit_gen_next_fn(JitValue* ret, JitClosure*, int8_t st,
                             int64_t sd, int64_t, JitValue*) {
  if (!_jit_gen_pull(_jit_gen_of(st, sd), *ret)) *ret = {TAG_NIL, 0};
}
// The step a for-in (or a lazy combinator) takes over a generator, which
// `_iter_advance_raw` would otherwise make as has_next() then next() through
// two closure calls. Taken only when both closures are the natives above, so
// a generator whose `has_next` / `next` were replaced is still walked through
// what it carries.
inline bool _jit_gen_walks(const JitClosure* has_next, const JitClosure* next) {
  return has_next->fn_ptr ==
             reinterpret_cast<void*>(_jit_native<_jit_gen_has_next_fn>.entry()) &&
         next->fn_ptr ==
             reinterpret_cast<void*>(_jit_native<_jit_gen_next_fn>.entry());
}
inline bool _jit_gen_advance(JitGenFrame* g, int8_t* tag, int64_t* data) {
  culebra::gc::SafepointUnsafeScope unsafe;  // as _jit_invoke holds it
  JitValue v;
  if (!_jit_gen_pull(g, v)) return false;
  *tag = static_cast<int8_t>(v.tag);
  *data = v.data;
  return true;
}
// `dispose`, and the object's `drop` — the last reference went, or the
// collector found the object dead: the frame closes. It goes with its
// object.
inline void _jit_gen_dispose_fn(JitValue* ret, JitClosure*, int8_t st,
                                int64_t sd, int64_t, JitValue*) {
  *ret = {TAG_NIL, 0};
  _jit_gen_close(*_jit_gen_of(st, sd));
}

// The meta every generator's iterator points `proto` at: the methods, and
// the name the value answers to.
inline JitObject* _jit_gen_meta() {
  static const char* const kName = _intern_str("Generator");
  return _jit_native_meta(kName, nullptr, [](JitObject* meta) {
    _jit_handle_bind_method(meta, "iter", _jit_native<_jit_iter_self>, 0);
    _jit_handle_bind_method(meta, "has_next", _jit_native<_jit_gen_has_next_fn>,
                            0);
    _jit_handle_bind_method(meta, "next", _jit_native<_jit_gen_next_fn>, 0);
    _jit_handle_bind_method(meta, "dispose", _jit_native<_jit_gen_dispose_fn>,
                            0);
    _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_gen_dispose_fn>, 0);
    _jit_fill_specials(meta);
  });
}

// A frame and the heap object it hangs off (at +1, the caller's), which
// points at the meta. The object first, before the caller hands the frame
// anything: its allocation may collect. Each engine then fills in its own
// half.
inline JitGenFrame* _jit_gen_frame_new(
    JitClosure* cls, const int32_t* owned,
    bool (*resume)(JitGenFrame&, JitValue&, bool)) {
  auto* o = culebra_runtime_object_new();
  o->is_gen_frame = true;
  o->set_proto(_jit_gen_meta());  // transferred
  auto* g = new JitGenFrame{};
  g->heap = &_gc_heap();
  g->defer_stack = &_culebra_defer_stack();
  g->resume = resume;
  g->owned = owned;
  g->self = o;
  g->cls = cls;
  culebra_runtime_value_retain(TAG_FUNC, reinterpret_cast<int64_t>(cls));
  o->gen_frame = g;
  return g;
}

// The frame's object goes out to the program as the generator's iterator,
// the caller's count on it with it: from here its last reference going
// closes the frame.
inline JitValue _jit_gen_iterator(JitGenFrame* g) {
  // A computation is closed by its driver, never by its last reference
  // going: a continuation nobody resumes again leaves its defers unrun.
  if (!g->is_effect) _jit_owned_bind_drop(g->self);
  return JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(g->self)};
}

// A call of an effect fn hands its computation over unstarted where the
// receiver says so; anywhere else it runs to its end there.
inline constexpr int64_t kJitEffStart = 2;  // a TAG_NO_SELF receiver's data
inline bool _jit_eff_starts(const JitValue& self) {
  return self.tag == TAG_NO_SELF && self.data == kJitEffStart;
}
JitValue culebra_runtime_eff_enter(int8_t tag, int64_t data);

// What culebra_runtime_gen_ramp is told of a body, added up.
enum JitGenKind : int64_t {
  kJitGenCounts = 1,      // it counts against the recursion limit
  kJitGenEffect = 2,      // an effect computation
  kJitGenEffectFn = 4,    // one whose call may be ordinary code's
};

// A lowered generator fn's entry (the JitFn its closure names calls this).
// The body takes its arguments and runs its prologue as any function does, in
// registers on the machine stack; at GenStart they move to a frame, as the
// executor's do. Nothing is allocated while the arguments are still the
// caller's, which may hold them where no collection looks
// (culebra_runtime_call_with_kwargs).
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_gen_ramp(
    JitValue* ret, JitClosure* cls, int8_t st, int64_t sd, int64_t n,
    JitValue* args, void* body, int64_t n_slots, int64_t n_marks,
    int64_t n_scratch, int64_t kind, const int32_t* owned) {
  JitGenFrame* g;
  {
    JitValue regs[n_slots > 0 ? n_slots : 1];
    int64_t marks[n_marks > 0 ? n_marks : 1];
    std::fill_n(regs, n_slots, JitValue{TAG_NIL, 0});
    std::fill_n(marks, n_marks, 0);
    // A default may run a `for`.
    std::vector<int64_t> scratch(static_cast<size_t>(n_scratch));
    JitGenRegs jit{.regs = regs, .marks = marks, .scratch = scratch.data()};
    const auto run = reinterpret_cast<JitGenBody>(body);
    run(ret, cls, st, sd, n, args, &jit);
    g = _jit_gen_frame_new(cls, owned, &_jit_gen_resume_lowered);
    g->body = run;
    g->counts_frame = (kind & kJitGenCounts) != 0;
    g->is_effect = (kind & kJitGenEffect) != 0;
    g->regs.assign(regs, regs + n_slots);
    g->marks.assign(marks, marks + n_marks);
    g->scratch = std::move(scratch);
    g->defer_base = culebra_runtime_defer_mark();
    g->jit = jit;
    g->jit.regs = g->regs.data();
    g->jit.marks = g->marks.data();
    g->jit.scratch = g->scratch.data();
  }
  *ret = _jit_gen_iterator(g);
  if ((kind & kJitGenEffectFn) && !_jit_eff_starts({st, sd}))
    *ret = culebra_runtime_eff_enter(static_cast<int8_t>(ret->tag), ret->data);
}

// A library frame's entering call site is whoever resumes it now, as it is
// for the lowered class's has_next().
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_gen_resnap_site(JitValue* slot) {
  if (int64_t site = culebra_runtime_param_pos(-1, 0, 0))
    *slot = JitValue{TAG_LONG, site};
}
