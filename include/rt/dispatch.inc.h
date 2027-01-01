#pragma once

// Multimethod dispatch, enum (sum type) support, @derive reflective
// methods, JitParamMeta and the call/kwargs machinery.
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.

// Continues the runtime extern "C" block opened in rt_runtime.inc.h
// (split across rt_fixed.inc.h / rt_dispatch.inc.h / rt_iter.inc.h).
extern "C" {

// --- Multimethod dispatch (interp-parity, see eval_multifn_decl) ---
//
// The two tables below are process-wide statics, mirroring the
// single-threaded scoping of `culebra_thrown_tag` etc. (see the
// runtime-globals comment near the top of this file). Multiple JIT
// instances in the same process — and successive runs that share a
// process — accumulate entries; if that becomes a real configuration
// (e.g. a long-lived host embedding repeated culebra invocations) we
// should switch to a per-JitContext registry. For the supported
// single-binary single-run case, both tables are bounded by the
// number of multimethods declared in the script and are torn down at
// process exit alongside the closures they reference.

// Forward declarations — closure_new, cell_new and value_release_impl are
// defined later in this file but used by the multimethod runtime.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitClosure* culebra_runtime_closure_new(
    void* fn_ptr, size_t n_captures, size_t arity, uint64_t flags,
    const JitParamMeta* meta);
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitCell* culebra_runtime_cell_new(
    int8_t tag, int64_t data);

// --- Enum (sum type) support ---------------------------------------
// Call-site source position for the JitFn-ABI dispatcher thunk. The thunk
// is invoked through the fixed (cls, this, n_args, args) closure ABI, which
// has no slot for line/col, so a plain `f(1)` that fails to dispatch can't
// otherwise locate the error. The general call codegen stores the call-site
// position here just before an indirect closure call; the thunk reads it on
// the (cold) DispatchError path. Only read after a store on the same call,
// so the single i64-pair store per call is the only cost on the hot path.
// (Every position this file publishes lives in `_jit_thread`, rt_runtime.inc.h.)

// Build a variant instance: `meta` is TRANSFERRED (the instance's proto takes
// the caller's +1) and is where the variant and enum names live, with the
// `arity` declared payload fields
// `_0.._{arity-1}` taking ownership of the caller's args (object_set
// transfers the +1, mirroring the default-ctor path). A variant is a value:
// its fields are immutable and it is frozen, so no write replaces, adds or
// removes one (_jit_closed_noun names it in the refusal). Every variant the
// runtime makes, declared, native or read from bytes, is built here.
// `n_args` is what the caller actually passed: too few raises "missing
// required argument '_k'" and too many drops (and releases) the extras —
// matching the interpreter's ctor binding, which binds `_0.._{arity-1}`
// positionally. `line`/`col` locate the arity error (the direct-call emit
// passes the call site; the ctor-as-value thunk passes the recorded call
// site).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_build_variant(
    JitObject* meta, const char* variant_name, const char* enum_name,
    int64_t n_args, JitValue* args, int64_t arity, int64_t line, int64_t col) {
  if (n_args < arity) {
    // Mirror interp: report the first unbound positional field, after
    // releasing the args we took ownership of but won't store.
    auto missing = culebra::positional_field_name(static_cast<size_t>(n_args));
    for (int64_t i = 0; i < n_args; i++) {
      _culebra_value_release_impl(args[i].tag, args[i].data);
    }
    _culebra_value_release_impl(TAG_OBJECT, reinterpret_cast<int64_t>(meta));
    throw culebra::CulebraError(
        "ArityError", culebra::missing_required_arg_message(missing),
        line, col);
  }
  auto* inst = culebra_runtime_object_new();
  inst->set_proto(meta);  // transferred: no retain — and it carries both names
  for (int64_t i = 0; i < arity; i++) {
    auto fname = culebra::positional_field_name(static_cast<size_t>(i));
    _jit_object_set_named(inst, fname, /*mut=*/false, args[i].tag,
                          args[i].data, 0, 0);
  }
  // Drop excess positional args (interp ignores them); release the +1 we
  // were handed so they don't leak.
  for (int64_t i = arity; i < n_args; i++) {
    _culebra_value_release_impl(args[i].tag, args[i].data);
  }
  inst->frozen = true;
  return {TAG_OBJECT, reinterpret_cast<int64_t>(inst)};
}

// A natively produced variant (ChannelResult, WsResult, ...): no declaration
// owns a meta for these, so they share one from the Runtime's table (see
// _jit_native_meta). `payload` null means the nullary arm.
inline JitValue _jit_build_native_variant(const char* name,
                                          const char* enum_name,
                                          JitValue* payload) {
  int64_t arity = payload ? 1 : 0;
  return culebra_runtime_build_variant(_jit_native_meta(name, enum_name),
                                       name, enum_name, arity, payload, arity,
                                       0, 0);
}

// JitFn-ABI shared thunk installed as `fn_ptr` on every payload-variant
// constructor closure. Recovers the variant's meta — and with it the two
// names — from the closure's own capture, and builds the instance from the
// call args. The capture is what keeps the meta alive and GC-reachable for
// as long as any instance can still be built.
inline void _jit_variant_ctor_thunk(JitValue* __ret, JitClosure* cls, int8_t self_tag,
                                         int64_t self_data, int64_t n_args,
                                         JitValue* args) {
  JitValue self_val{self_tag, self_data};
  // A direct `E.V(x)` call reaches here through the method-call ABI, which
  // hands `self` (the enum namespace) at +1 for the callee to consume. This
  // thunk builds a fresh variant instead of forwarding `self` to a body, so
  // it must drop that +1 or the namespace strands one reference per call.
  // (`let f = E.V; f(x)` is a bound method, so it hands over E the same way;
  // a constructor taken out raw, as `E['V']`, passes nil, a no-op release.)
  _culebra_value_release_impl(self_val.tag, self_val.data);
  assert(cls->n_captures == 1 && cls->captures);
  auto* meta = reinterpret_cast<JitObject*>(cls->captures[0]->value.data);
  meta->refcount++;  // the instance's own reference; the capture keeps its
  *__ret = culebra_runtime_build_variant(
      meta, meta->specials->name, meta->specials->enum_name, n_args, args,
      static_cast<int64_t>(cls->arity), _jit_thread.call_line,
      _jit_thread.call_col);
}

// One variant of `enum E { ... }`, bound on the enum object `enum_obj` under
// its own name, immutable: a nullary variant as the singleton instance it
// always is, a payload one as the constructor (`Result.Ok`) — a closure over
// the shared thunk capturing the variant's meta. Each piece is owned by the
// enum's slot, so it is reachable from the enum like everything else the
// declaration built. The meta names the enum back only weakly (JitEnumRef),
// which is what `class_of` reads. The constructor is portable: its capture
// is the meta, which a message copies as it copies an instance's.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_enum_define_variant(
    JitObject* enum_obj, const char* variant_name, const char* enum_name,
    int64_t arity, int64_t line, int64_t col) {
  auto* meta = culebra_runtime_make_variant_meta(variant_name, enum_name);
  _jit_enum_declare(enum_obj, meta);
  JitValue v;
  if (arity == 0) {
    v = culebra_runtime_build_variant(meta, variant_name, enum_name, 0,
                                      nullptr, 0, line, col);
  } else {
    auto* ctor = culebra_runtime_closure_new(
        reinterpret_cast<void*>(&_jit_variant_ctor_thunk), /*n_captures=*/1,
        static_cast<size_t>(arity), JIT_CLOSURE_NATIVE | JIT_CLOSURE_PORTABLE,
        /*meta=*/nullptr);
    ctor->captures[0] = culebra_runtime_cell_new(
        TAG_OBJECT, reinterpret_cast<int64_t>(meta));  // transferred
    v = JitValue{TAG_FUNC, reinterpret_cast<int64_t>(ctor)};
  }
  culebra_runtime_object_set(enum_obj, variant_name, /*mut=*/false, v.tag,
                             v.data, line, col, /*is_init=*/true);
}

// The meta of the variant the enum object `enum_obj` declared, when its slot
// `key` is the one the declaration bound (above): the singleton, or the
// constructor. Null for any other slot, since a program may add to an enum.
inline JitObject* _jit_declared_variant(JitObject* enum_obj,
                                        std::string_view key, JitValue v) {
  JitObject* meta = nullptr;
  if (v.tag == TAG_OBJECT) {
    meta = reinterpret_cast<JitObject*>(v.data)->proto();
  } else if (v.tag == TAG_FUNC) {
    auto* c = reinterpret_cast<JitClosure*>(v.data);
    if (c->fn_ptr == reinterpret_cast<void*>(&_jit_variant_ctor_thunk))
      meta = reinterpret_cast<JitObject*>(c->captures[0]->value.data);
  }
  if (!meta || !meta->is_class_meta) return nullptr;
  auto* ref = meta->specials->enum_ref;
  return ref && ref->obj == enum_obj && key == meta->specials->name ? meta
                                                                    : nullptr;
}

// --- @derive reflective methods ---------------------------------------
//
// `@derive(Eq, Hash, Show, Comparable)` injects methods that walk an
// instance's own data fields at call time. The JIT mirrors the variant
// ctor pattern: each derived method is a captureless closure over a
// shared thunk, so no per-class codegen is needed. The thunks recover
// `self` from the JitFn ABI and forward to the reflective helpers below
// — no side table, since the helpers read everything off the instance.
// AOT inherits this for free: the closures are built by runtime calls
// emitted in the class-decl IR, and the thunks/helpers live in the rt
// library.

// Three-way compare for `cmp`: `==` decides sameness, and anything else is
// ordered by `<` — the operator's own rule, so a field that is itself
// Comparable or a Tuple orders as it would standing alone, and a pair the
// language refuses to order (Array, mixed types) raises the same TypeError.
// The pair is linked as a walk's level is, so it is retained once a field's
// own `eq` or `cmp` is about to run: that method may reassign the slot the
// field was read from. Positionless: every caller runs under
// _jit_at_call_site.
inline int _jit_derived_cmp3(JitValue a, JitValue b) {
  JitEqWalk walk(a, b);
  if (_culebra_value_equal(a.tag, a.data, b.tag, b.data)) return 0;
  return _culebra_value_less(a, b, 0, 0) ? -1 : 1;
}

// eq(other): same class tag + every data field equal (JitValueEq, so
// nested user/derived eq composes). A non-Object or different class is
// unequal, and for a variant the parent enum counts too: it used to be a
// field the walk happened to reach, and is now read from the meta beside
// the variant's own name, so same-named variants of two enums stay unequal.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_derived_eq(
    JitObject* lhs, JitValue other) {
  if (other.tag != TAG_OBJECT) return {TAG_BOOL, 0};
  auto* rhs = reinterpret_cast<JitObject*>(other.data);
  if (_jit_derived_class_tag(lhs) != _jit_derived_class_tag(rhs))
    return {TAG_BOOL, 0};
  if (_jit_meta_enum_name(lhs) != _jit_meta_enum_name(rhs))
    return {TAG_BOOL, 0};
  // One shape (not a dictionary's, which says nothing of its keys) holds the
  // same names in the same slots, so the fields pair up by index.
  if (lhs->shape && lhs->shape == rhs->shape && !lhs->is_dict) {
    for (size_t i = 0; i < lhs->slots.size(); i++) {
      const auto& a = lhs->slots[i].value;
      const auto& b = rhs->slots[i].value;
      if ((a.tag == TAG_FUNC) != (b.tag == TAG_FUNC)) return {TAG_BOOL, 0};
      if (a.tag != TAG_FUNC && !JitValueEq{}(a, b)) return {TAG_BOOL, 0};
    }
    return {TAG_BOOL, 1};
  }
  // Otherwise every field of lhs found equal in rhs, and rhs holding no more
  // of its own: a field added to one instance makes the pair unequal
  // whichever side the call starts from.
  bool eq = true;
  size_t fields = 0;
  lhs->for_each([&](std::string_view name, const JitObjectEntry& e) {
    if (!eq || e.value.tag == TAG_FUNC) return;
    fields++;
    auto idx = rhs->find_slot(name);
    if (idx == static_cast<size_t>(-1)) {
      eq = false;
      return;
    }
    if (!JitValueEq{}(e.value, rhs->slots[idx].value)) eq = false;
  });
  if (eq) {
    size_t rhs_fields = 0;
    rhs->for_each([&](std::string_view, const JitObjectEntry& e) {
      if (e.value.tag != TAG_FUNC) rhs_fields++;
    });
    eq = rhs_fields == fields;
  }
  return {TAG_BOOL, eq ? 1 : 0};
}

// hash(): combine the class-name hash with each data field's hash
// (_jit_try_hash composes nested user/derived hashes). The name comes from
// the meta, so two enums that each declare an `Ok` still hash apart. Nullopt,
// with the field in `*unhashable`, when a field has no hash.
inline std::optional<int64_t> _jit_try_derived_hash(JitObject* obj,
                                                    JitValue* unhashable) {
  size_t h = std::hash<std::string_view>{}(_jit_derived_class_tag(obj));
  if (const char* en = _jit_meta_enum_name(obj))
    h = h * 31 + std::hash<std::string_view>{}(std::string_view(en));
  bool ok = true;
  obj->for_each([&](std::string_view, const JitObjectEntry& e) {
    if (!ok || e.value.tag == TAG_FUNC) return;
    if (auto f = _jit_try_hash(e.value, unhashable)) h = h * 31 + *f;
    else ok = false;
  });
  if (!ok) return std::nullopt;
  return static_cast<int64_t>(h);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_derived_hash(
    JitObject* obj) {
  JitValue unhashable;
  if (auto h = _jit_try_derived_hash(obj, &unhashable)) return *h;
  _jit_throw_unhashable(unhashable);
}

// An enum variant is the derived pair by construction (see
// enum_variant_conforms_to_trait); nullopt for any other object.
inline std::optional<int64_t> _jit_enum_variant_hash(JitObject* obj) {
  if (!_jit_enum_name(obj)) return std::nullopt;
  return culebra_runtime_derived_hash(obj);
}
// Key equality by fields (_jit_meta_eq_by_fields), else nullopt.
inline std::optional<bool> _jit_eq_by_fields(JitObject* a, JitObject* b) {
  if (!_jit_meta_eq_by_fields(a)) return std::nullopt;
  return culebra_runtime_derived_eq(a, {TAG_OBJECT, reinterpret_cast<int64_t>(b)})
             .data != 0;
}

// to_s(): "ClassName(f1, f2, ...)" with each field's value repr (strings
// quoted, matching the interpreter's `Value::str()`).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_derived_show(
    JitObject* obj) {
  std::string s(_jit_derived_class_tag(obj));
  s += "(";
  bool first = true;
  obj->for_each([&](std::string_view name, const JitObjectEntry& e) {
    if (e.value.tag == TAG_FUNC) return;
    if (!first) s += ", ";
    first = false;
    s += _culebra_value_to_str_impl(e.value.tag, e.value.data);
  });
  s += ")";
  return _culebra_heap_str(s);
}

// cmp(other): lexicographic over data fields in declaration order.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_derived_cmp(
    JitObject* lhs, JitValue other) {
  if (other.tag != TAG_OBJECT) return 0;
  auto* rhs = reinterpret_cast<JitObject*>(other.data);
  int64_t result = 0;
  bool done = false;
  lhs->for_each([&](std::string_view name, const JitObjectEntry& e) {
    if (done || e.value.tag == TAG_FUNC) return;
    auto idx = rhs->find_slot(name);
    if (idx == static_cast<size_t>(-1)) {
      done = true;
      return;
    }
    int c = _jit_derived_cmp3(e.value, rhs->slots[idx].value);
    if (c != 0) {
      result = c;
      done = true;
    }
  });
  return result;
}

// The native bodies of the derived-method closures (they borrow `self` and
// their argument, see _jit_native_entry).
// `eq(other)` / `cmp(other)` declare a required parameter
// (a native function with one param), so calling either with no argument
// is the ordinary missing-required ArityError — raised before the body, as any
// binder would. Shared by the two 1-parameter thunks below; `hash()` / `to_s()`
// take none and so have nothing to check.
inline void _jit_derived_require_other(int64_t n) {
  if (n >= 1) return;
  static const char* const kNames[] = {"other", nullptr};
  culebra_runtime_arity_missing(kNames, 0, 0, 0);
}

inline void _jit_derived_eq_thunk(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t n,
                                       JitValue* args) {
  JitValue self{self_tag, self_data};
  _jit_derived_require_other(n);
  JitValue r{TAG_BOOL, 0};
  // The thunk ABI carries no line/col; backfill the walker's positionless
  // nesting ValueError from the published call site (all four thunks).
  if (self.tag == TAG_OBJECT)
    r = _jit_at_call_site([&] {
      return culebra_runtime_derived_eq(reinterpret_cast<JitObject*>(self.data),
                                        args[0]);
    });
  { *__ret = r; return; }
}
inline void _jit_derived_hash_thunk(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t n,
                                         JitValue* args) {
  JitValue self{self_tag, self_data};
  JitValue r{TAG_LONG, 0};
  if (self.tag == TAG_OBJECT)
    r = {TAG_LONG, _jit_at_call_site([&] {
           return culebra_runtime_derived_hash(
               reinterpret_cast<JitObject*>(self.data));
         })};
  { *__ret = r; return; }
}
inline void _jit_derived_show_thunk(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t n,
                                         JitValue* args) {
  JitValue self{self_tag, self_data};
  const char* s = (self.tag == TAG_OBJECT)
                      ? _jit_at_call_site([&] {
                          return culebra_runtime_derived_show(
                              reinterpret_cast<JitObject*>(self.data));
                        })
                      : _culebra_heap_str("");
  { *__ret = {TAG_STRING, reinterpret_cast<int64_t>(s)}; return; }
}
inline void _jit_derived_cmp_thunk(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t n,
                                        JitValue* args) {
  JitValue self{self_tag, self_data};
  _jit_derived_require_other(n);
  JitValue r{TAG_LONG, 0};
  if (self.tag == TAG_OBJECT)
    r = {TAG_LONG, _jit_at_call_site([&] {
           return culebra_runtime_derived_cmp(
               reinterpret_cast<JitObject*>(self.data), args[0]);
         })};
  { *__ret = r; return; }
}

// Build a derived-method closure. `kind`: 0=eq, 1=hash, 2=show, 3=cmp.
// Returns +1 (the class meta slot takes ownership). Portable: the thunks
// capture nothing and read only `self` and their argument, so a meta holding
// them (every @value class's, every @derive one's) can cross an Isolate.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitClosure*
culebra_runtime_make_derived_method(int64_t kind) {
  auto make = [](JitNativeFn thunk, size_t arity) {
    return _jit_native_closure(thunk, /*n_captures=*/0, arity,
                               JIT_CLOSURE_DERIVED | JIT_CLOSURE_PORTABLE);
  };
  switch (kind) {
    case 0: return make(_jit_native<_jit_derived_eq_thunk>, 1);
    case 1: return make(_jit_native<_jit_derived_hash_thunk>, 0);
    case 2: return make(_jit_native<_jit_derived_show_thunk>, 0);
    case 3: return make(_jit_native<_jit_derived_cmp_thunk>, 1);
  }
  std::abort();  // a kind the compiler never emits
}

// What a function body declares, in the form the runtime reads it back: one
// of these per body, built where the body is compiled and pointed at by every
// closure over it (JitClosure::meta). It lets
// `culebra_runtime_call_with_kwargs` resolve names → slab positions at
// runtime — supporting indirect callees (captures, method values, UFCS) and
// dynamic `**variable` splats — and it is what introspection reports.
// Closures with C++ bodies carry none, and so reject kwargs.
struct JitParamMeta {
  const char* const* names;  // pointers into module-level globals
  // Bit i is set if param i has a default expression. The callee
  // prologue handles defaults inline; the resolver only uses this to
  // decide whether an unfilled middle slot is OK (default) or an
  // ArityError (required).
  const uint8_t* has_default_bits;
  size_t n_params;
  // Index of the `**rest` catch-all parameter, or -1 if none. The
  // runtime resolver builds an Object from unconsumed kwargs and
  // places it in slab[kwargs_rest_idx].
  int64_t kwargs_rest_idx;
  // Index of the first keyword-only parameter (after a `*` separator
  // with regular params before it), or -1. Used by dynamic-callee
  // dispatch to enforce kw-only at runtime when a closure is captured
  // and called positionally (`let g = f; g(1, 2)` where f is kw-only).
  int64_t first_kw_only_idx;
  // Introspection-only fields appended at the end so existing kwargs
  // dispatch consumers stay unaffected. `fn_name`/`return_type` are
  // always non-null cstrings (empty string if unset). `mut_bits` is a
  // bitmap (one bit per param). `type_names` is an array of n_params
  // cstrings (each non-null, "" if unannotated).
  const char* fn_name;
  const char* return_type;
  const uint8_t* mut_bits;
  const char* const* type_names;
  // Original declared annotation per param (before class type-param
  // neutralization). Used by introspection so `fn.params[i].type`
  // surfaces `T` / `Array<T>` for Generic class methods. Same layout
  // as `type_names`; empty string when unannotated.
  const char* const* declared_type_names;
  // Positional callback-arity bounds (single source of truth shared with
  // interp via `callback_arity_accepts`): `cb_min` is the required
  // positional count, `cb_max` the total regular positional count, or -1
  // when a `*args` catch-all removes the upper bound. Consulted by
  // `_culebra_expect_callback` so the JIT accepts/rejects higher-order
  // callbacks exactly like the interpreter.
  int64_t cb_min;
  int64_t cb_max;
  // Names of the `mut` bindings the body closes over, in capture order.
  // `Isolate.spawn` rejects a closure that captures one (the child's copy
  // would silently diverge from the parent's) and the message names it.
  // Null / 0 for a body that captures none, which is nearly all of them.
  const char* const* mut_capture_names;
  int64_t n_mut_captures;
};

// Layout matches the LLVM struct emitted in emit_param_meta_global.
// Adding a field requires updating both — the assert catches drift. Fourteen
// machine words is a size proxy for that field list, so it speaks only where a
// pointer is 8 bytes; wasm32 packs the same fields smaller, which is not drift.
static_assert(sizeof(void*) != 8 ||
                  sizeof(JitParamMeta) == 14 * sizeof(int64_t),
              "JitParamMeta C++ / LLVM layout drift");

// Build (once) a stable JitParamMeta from a handle method's param names
// and per-param has-default flags. Only the fields the kwargs resolver
// reads are meaningful (names / has_default_bits / n_params /
// kwargs_rest_idx / first_kw_only_idx / cb_min / cb_max); the rest get
// benign defaults — the handle method's own thunk does the type check
// and the body, not the resolver. No `*`/`**rest` (handle methods have
// fixed positional params + optional trailing defaults).
inline const JitParamMeta* _jit_make_handle_meta(
    std::vector<std::string> names, std::vector<bool> has_default) {
  struct Stable {
    std::vector<std::string> names;
    std::vector<const char*> name_ptrs;
    std::vector<const char*> empties;
    std::vector<uint8_t> def_bits, mut_bits;
    JitParamMeta meta;
  };
  static std::vector<std::unique_ptr<Stable>> storage;
  auto s = std::make_unique<Stable>();
  s->names = std::move(names);
  size_t n = s->names.size();
  s->name_ptrs.reserve(n);
  for (auto& nm : s->names) s->name_ptrs.push_back(nm.c_str());
  s->empties.assign(n, "");
  s->def_bits.assign((n + 7) / 8, 0);
  s->mut_bits.assign((n + 7) / 8, 0);
  int64_t cb_min = static_cast<int64_t>(n);
  for (size_t i = 0; i < n; i++) {
    if (i < has_default.size() && has_default[i]) {
      s->def_bits[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
      if (static_cast<int64_t>(i) < cb_min) cb_min = static_cast<int64_t>(i);
    }
  }
  s->meta = JitParamMeta{s->name_ptrs.data(),
                         s->def_bits.data(),
                         n,
                         /*kwargs_rest_idx=*/-1,
                         /*first_kw_only_idx=*/-1,
                         /*fn_name=*/"",
                         /*return_type=*/"",
                         s->mut_bits.data(),
                         /*type_names=*/s->empties.data(),
                         /*declared_type_names=*/s->empties.data(),
                         cb_min,
                         static_cast<int64_t>(n),
                         /*mut_capture_names=*/nullptr,
                         /*n_mut_captures=*/0};
  const JitParamMeta* ret = &s->meta;
  storage.push_back(std::move(s));
  return ret;
}


// The first `mut`-captured free-var name, or null if the body closes over
// none. The sendability check's whole question, asked of the closure that
// has to answer it.
inline const char* _jit_first_mut_capture_of(JitClosure* c) {
  const JitParamMeta* m = c ? c->meta : nullptr;
  return m && m->n_mut_captures > 0 ? m->mut_capture_names[0] : nullptr;
}

// Every native stdlib closure runs through one trampoline, so its signature
// cannot key a per-fn table. stdlib_rt.h installs this — it owns the
// derivation from the canonical parameter list, which is where a native's
// signature lives.
inline const JitParamMeta* (*_jit_native_meta_hook)(JitClosure*) = nullptr;

// The parameter metadata a closure presents: its own, or — for a native
// stdlib closure, which has none of its own — what the hook above derives.
inline const JitParamMeta* _jit_presented_meta(JitClosure* c) {
  if (!c) return nullptr;
  if (c->meta) return c->meta;
  return _jit_native_meta_hook ? _jit_native_meta_hook(c) : nullptr;
}

// Hook for stdlib namespace methods (FS/Proc/...). All such methods share
// one trampoline fn_ptr, so they can't key the per-fn JitParamMeta table;
// stdlib_rt.h installs this hook to resolve a kwarg call against the
// NsParamMeta carried in the closure's capture. Returns true if it handled
// the call (writing the result to *out); false if `cls` isn't an ns-method
// closure, so the regular meta-lookup path runs. Ownership of the +1 on
// each positional/kwarg/splat transfers to the hook when it returns true; the
// receiver stays the caller's either way.
inline bool (*_jit_ns_kwarg_hook)(
    JitClosure* cls, int64_t n_pos, JitValue* positional,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs, int64_t line, int64_t col,
    JitValue* out) = nullptr;

// stdlib_rt.h installs this hook so an ns-method closure passed as a HOF
// callback is arity-gated by its real declared bounds. ns-method closures
// share one trampoline fn_ptr (so they carry no per-fn JitParamMeta) and a
// kwarg-capable method is created with JIT_VARIADIC_ARITY, which would
// otherwise accept any callback arity. The hook writes the method's
// callback bounds (cb_max < 0 = variadic) derived from the SAME canonical
// params the callback arity check reads, and returns true; it
// returns false for non-ns closures so the regular path runs.
inline bool (*_jit_ns_callback_arity_hook)(
    JitClosure* cls, int64_t* cb_min, int64_t* cb_max) = nullptr;

// extern "C++" to match the definition's linkage: the predicate lives in the
// island further down, next to the thunk address it tests against.
extern "C++" {
inline bool _jit_is_multifn_dispatcher(JitClosure* c);
}

// The first keyword-only parameter's name, which a surplus positional's
// error names; empty when there is none (a `**rest` is not one to name).
inline std::string_view _jit_kw_only_name(const JitParamMeta* meta) {
  int64_t i = meta ? meta->first_kw_only_idx : -1;
  if (i < 0 || i == meta->kwargs_rest_idx ||
      static_cast<size_t>(i) >= meta->n_params)
    return {};
  return meta->names[i];
}

// Enforce kw-only at runtime for dynamic-callee positional calls.
// `let g = f; g(1, 2)` where f is kw-only would otherwise fill the
// kw-only slot positionally without the compile-time static check
// firing — this runtime guard catches that case to match the interp.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_check_pos_count_cls(
    JitClosure* cls, int64_t n_pos, int64_t line, int64_t col) {
  // A dispatcher carries no meta of its own, and the overload it picks
  // enforces its own keyword-only params.
  if (_jit_is_multifn_dispatcher(cls)) return;
  const JitParamMeta* meta = cls ? cls->meta : nullptr;
  if (!meta) return;
  culebra::throw_if_too_many_positionals(
      meta->first_kw_only_idx, n_pos, [&] { return _jit_kw_only_name(meta); },
      line, col);
}

// `obj(args)` at `line`:`col`: the instance's `__call__`
// (_culebra_call_operator) as a TAG_FUNC at +1, or Nil. The +1 is the
// caller's for the call's length: the instance's own slot or the trait's
// default table can let the method go while it runs (vm.md §5.3). With the
// keyword-only guard a call of `argc` positionals makes before it hands
// anything over: a guard that throws strands no +1 (the executor's
// dynamic_callee, in one call). A keyword call guards later (argc 0).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue
culebra_runtime_class_call_method_checked(int8_t tag, int64_t data,
                                          int64_t argc, int64_t line,
                                          int64_t col) {
  JitOwnedVal m(_jit_at_pos(line, col, [&] {
    return _culebra_call_operator(tag, data).take_value();
  }));
  if (m.borrow().tag == TAG_FUNC && argc > 0)
    culebra_runtime_check_pos_count_cls(
        reinterpret_cast<JitClosure*>(m.borrow().data), argc, line, col);
  return m.consume();
}

// A Function called at +1 through the JitFn ABI, in place of its own entry:
// the count lives exactly as long as the call, throw included. Compiled code
// calls a probed `__call__` (which nothing else holds for the call) through
// this, and a borrowed callee through its own `fn_ptr`.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_call_held(
    JitValue* __ret, JitClosure* cls, int8_t self_tag, int64_t self_data,
    int64_t n_args, JitValue* args) {
  auto held = JitHeldMethod::adopt(cls);
  // Not rooted: only `held` keeps `cls`, and no register sees it.
  *__ret = _jit_invoke(cls, {self_tag, self_data}, n_args, args);
}

struct JitMultiMethodEntry {
  std::vector<std::string> param_types;  // empty = "Any"
  // Regular param names, parallel to param_types — a required param omitted
  // positionally may be covered by a keyword of the same name.
  std::vector<std::string> param_names;
  JitClosure* body;                       // +1 owned by this entry
  bool variadic = false;                  // has a `*args` catch-all
  // Required regular params (no default); matches arity [min_params,
  // param_types.size()]. Mirrors interp's MultiMethod::min_params.
  size_t min_params = 0;
};

// Trait default-method bodies on the JIT side. Outer map keyed by
// trait name, inner by method name; each slot holds a +1 on its
// closure, released when the Runtime dies. Per-Runtime substate (same
// rationale as _jit_multifn_dispatchers below; see the kSlotJitTraitDefaults
// note for the teardown ordering). The shared trait *definitions* live
// in culebra::trait_registry (mutex-guarded); only the compiled
// default-method closures are per-Runtime, so this table is isolated
// rather than locked.
namespace culebra::sendable { struct TraitDefaultNode; }
struct _JitTraitDefaultTable {
  std::unordered_map<std::string,
                     std::unordered_map<std::string, JitClosure*>> entries;
  // A worker Runtime's defaults from the Runtime that spawned it, still
  // serialized (conc/sendable.h): one is rebuilt into `entries` the first time
  // a lookup here misses it, so a worker that calls none rebuilds none.
  // `shipped_open[i]` until entry i is installed; a trait declared again here
  // closes its shipped entries (`shipped_closed`), as a re-declaration
  // replaces its defaults.
  std::shared_ptr<const std::vector<culebra::sendable::TraitDefaultNode>>
      shipped;
  std::vector<bool> shipped_open;
  std::unordered_set<std::string> shipped_closed;
  // As culebra_runtime_trait_defaults_reset: no special table may still
  // hand out a default once it is released (a teardown `drop` can dispatch).
  // A worker's shipped defaults go first, so such a dispatch installs none,
  // and a release that registers again is drained by the next round.
  ~_JitTraitDefaultTable() {
    shipped.reset();
    while (!entries.empty()) {
      auto doomed = std::move(entries);
      entries.clear();
      culebra::trait_default_generation().fetch_add(1,
                                                    std::memory_order_relaxed);
      for (auto& [_, methods] : doomed)
        for (auto& [__, cls] : methods)
          if (cls)
            _culebra_value_release_impl(TAG_FUNC,
                                        reinterpret_cast<int64_t>(cls));
    }
  }
};
inline _JitTraitDefaultTable& _jit_trait_default_table() {
  return culebra::runtime_substate<_JitTraitDefaultTable>(
      culebra::kSlotJitTraitDefaults);
}
inline std::unordered_map<std::string,
                          std::unordered_map<std::string, JitClosure*>>&
_jit_trait_default_impls() {
  return _jit_trait_default_table().entries;
}

// A worker's shipped defaults are named only as each is rebuilt, so there
// every special may have one.
inline uint32_t _jit_defaulted_specials() {
  if (_jit_trait_default_table().shipped) return ~uint32_t{0};
  uint32_t m = 0;
  for (const auto& [_, methods] : _jit_trait_default_impls())
    for (size_t i = 0; i < static_cast<size_t>(Special::Count); i++)
      if (methods.contains(special_name(static_cast<Special>(i))))
        m |= uint32_t{1} << i;
  return m;
}

// Installs, and returns, the shipped default named `key` that one of this
// instance's traits supplies (jit_install_shipped_default, conc/sendable.h,
// which sets the hook when it ships the defaults); null when none does, or
// when `found` (the trait of an installed one) already does — a shipped one
// besides it is the same ambiguity it would be in the parent
// (_jit_trait_default_clash, through `ambiguous`).
inline JitTraitDefault (*_jit_shipped_default_hook)(JitObject*, const char*,
                                                    const std::string*,
                                                    JitDefaultAsk) = nullptr;
inline JitTraitDefault _jit_find_shipped_default(JitObject* obj,
                                                 const char* key,
                                                 const std::string* found,
                                                 JitDefaultAsk ask) {
  if (!_jit_trait_default_table().shipped) return {};
  return _jit_shipped_default_hook(obj, key, found, ask);
}

// Runtime registration hook called from compile_trait_decl's emitted
// IR. The compiled default-method JitValue is unpacked at the call
// site; we receive the closure pointer plus the trait/method names
// as process-lifetime cstrings (module-level globals).
//
// Caller's `closure` arrives at +1 and the table takes that ownership
// outright — same seam as multifn_register_and_install. Install before
// releasing the displaced entry: that release can cascade through the
// displaced closure's capture chain, which re-enters the registry (the
// GC root walk reads it), so it must not observe a slot still holding a
// pointer that is being freed.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_register_trait_default(const char* trait_name,
                                        const char* method_name,
                                        JitClosure* closure) {
  if (!closure) return;
  auto& slot = _jit_trait_default_impls()[trait_name][method_name];
  auto* displaced = slot;
  slot = closure;
  culebra::trait_default_generation().fetch_add(1, std::memory_order_relaxed);
  if (displaced) {
    _culebra_value_release_impl(TAG_FUNC,
                                reinterpret_cast<int64_t>(displaced));
  }
}

// Drop every registered default for `trait_name`, releasing each held +1.
// Emitted at the top of a trait declaration so a re-declared trait starts
// clean instead of stranding the old bodies' refs (the interp's
// `defaults.clear()`). Detach before release, same order as the register
// above.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_trait_defaults_reset(const char* trait_name) {
  auto& t = _jit_trait_default_table();
  if (t.shipped) t.shipped_closed.insert(trait_name);
  auto& tbl = t.entries;
  auto it = tbl.find(trait_name);
  if (it == tbl.end()) return;
  auto doomed = std::move(it->second);
  it->second.clear();
  culebra::trait_default_generation().fetch_add(1, std::memory_order_relaxed);
  for (auto& [_, cls] : doomed)
    if (cls)
      _culebra_value_release_impl(TAG_FUNC,
                                  reinterpret_cast<int64_t>(cls));
}

// Install the trait contract when its declaration *executes* — the interp's
// `register_trait` at the end of eval_trait_decl. A declaration replaces any
// earlier one of the same name outright, so a re-declaration that drops a
// required method or a supertrait really drops it.
//
// `spec` is `name:arity:has_default;...` and `supers` is `Name;...`, both
// compile-time constants (the shape culebra_runtime_register_packable uses).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_register_trait(const char* trait_name, const char* spec,
                                const char* supers) {
  culebra::TraitDef def;
  def.name = trait_name;
  std::string_view s(spec);
  for (size_t i = 0; i < s.size();) {
    size_t semi = s.find(';', i);
    if (semi == std::string_view::npos) semi = s.size();
    auto seg = s.substr(i, semi - i);
    i = semi + 1;
    auto c1 = seg.find(':');
    if (c1 == std::string_view::npos) continue;
    auto c2 = seg.find(':', c1 + 1);
    if (c2 == std::string_view::npos) continue;
    size_t arity = 0;
    for (char ch : seg.substr(c1 + 1, c2 - c1 - 1))
      arity = arity * 10 + static_cast<size_t>(ch - '0');
    def.methods.push_back({std::string(seg.substr(0, c1)), arity,
                           seg[c2 + 1] == '1'});
  }
  std::string_view sup(supers);
  for (size_t i = 0; i < sup.size();) {
    size_t semi = sup.find(';', i);
    if (semi == std::string_view::npos) semi = sup.size();
    if (semi > i) def.supertraits.emplace_back(sup.substr(i, semi - i));
    i = semi + 1;
  }
  culebra::register_trait(std::move(def));
}

// A dispatcher's registry record: its name, its overloads, and the
// monomorphic shortcut. Each dispatcher owns its overload table — a
// declaration's activation, an effects fork's copy and a message's rebuild
// alike — so no two dispatchers can share one. With exactly one overload, a
// positional call its arity accepts — and, for an annotated one, its gate
// admits — skips resolution and invokes it directly: the plain `fn name`, on
// every call. `mono` is
// non-owning and points into `methods` (the entry holds the body's +1);
// refreshed by `_jit_multifn_refresh_mono` after each table mutation.
struct JitMultifnDispatcher {
  std::string name;  // the source name, as diagnostics say it
  std::vector<JitMultiMethodEntry> methods;
  const JitMultiMethodEntry* mono = nullptr;
  // Per positional parameter, the annotation `mono`'s gate checks it against
  // (null: none, or `Any`); empty when no parameter needs one. See
  // _jit_multifn_refresh_mono and _jit_mono_admits.
  std::vector<const culebra::TypeAnnotation*> mono_annotations;
};

// Side table mapping a dispatcher closure pointer to its record, so the
// shared static thunk can recover what to dispatch over. A dispatcher is
// kept alive only by its env/module binding (a normal GC root) and owns its
// bodies (+1 each, in its record's table) via _jit_gc_enumerate_children, so
// it is reclaimed when its scope dies (entry dropped in _jit_multifn_forget).
// Per-Runtime substate (not thread_local): keyed by this Runtime's
// dispatcher closure pointers. A substate so it outlives the
// module/namespace tables under ~Runtime's slot-ordered teardown — those
// tables release dispatcher closures that consult this map. One Runtime per
// thread, so no cross-thread sharing. See the kSlotJitMultifnNames note.
//
// This map OWNS the records; nobody reaches one through it on a hot path.
// A dispatcher carries its own record pointer (_jit_dispatcher_record), so
// the map is consulted only where a record is created or destroyed. Its
// nodes are stable, which is what lets the closure hold a bare pointer.
inline std::map<JitClosure*, JitMultifnDispatcher>& _jit_multifn_dispatchers() {
  return culebra::runtime_substate<
      std::map<JitClosure*, JitMultifnDispatcher>>(
      culebra::kSlotJitMultifnNames);
}

// A dispatcher's two capture cells, both raw TAG_LONG the collector does not
// follow: its record, and — for the call sites the compiler resolved — the
// monomorphic body alone, so reaching it is three loads and no table. The
// lowering emits these indices too (vm_lowering.h), so they are named here.
inline constexpr size_t kMultifnRecordCapture = 0;
inline constexpr size_t kMultifnMonoCapture = 1;

// Defined below, next to the dispatcher-thunk address it tests against
// (extern "C++" to match that island's linkage).
extern "C++" {
inline JitMultifnDispatcher* _jit_dispatcher_record(JitClosure* c);
}

// Recompute the shortcut and publish it. Both halves are non-owning: the
// table entry holds the body's +1, and both are rewritten whenever it is.
//
// A lone overload with no annotations admits every call its arity accepts, so
// the shortcut is unconditional. An annotated one keeps the shortcut behind a
// gate that the call site checks against each interned annotation
// (`mono_annotations`) — its tags and names where they settle it, the
// picker's own score where they do not:
// matching arguments reach the body, and everything else
// falls through to the picker, which is what keeps a mismatch's DispatchError
// coming from where it always came from. A defaulted, variadic or
// keyword-taking overload is left out — then the arguments no longer line up
// one-to-one with the annotations.
inline void _jit_multifn_refresh_mono(JitClosure* c) {
  auto* d = _jit_dispatcher_record(c);
  if (!d) return;
  d->mono = nullptr;
  d->mono_annotations.clear();
  if (d->methods.size() == 1) {
    const auto& m = d->methods.front();
    d->mono = &m;
    if (culebra::mono_needs_gate(m.param_types)) {
      if (m.variadic || m.min_params != m.param_types.size()) {
        d->mono = nullptr;
      } else {
        for (const auto& t : m.param_types)
          d->mono_annotations.push_back(
              culebra::TypeAnnotation::checks_anything(t)
                  ? culebra::shape_registry().intern_annotation(t)
                  : nullptr);
      }
    }
  }
  c->captures[kMultifnMonoCapture]->value =
      d->mono ? JitValue{TAG_LONG, reinterpret_cast<int64_t>(d->mono->body)}
              : JitValue{TAG_NIL, 0};
}

// Non-owning body→dispatcher uplinks: the multifn self-recursion handle.
// A body's only +1 lives in its dispatcher's table entry, so the body can
// never outlive its dispatcher — the classic parent pointer. Entries are
// maintained wherever the table's are: registration inserts (and drops a
// displaced body's), _jit_multifn_forget clears the dead dispatcher's.
inline std::map<JitClosure*, JitClosure*>& _jit_multifn_body_uplinks() {
  return culebra::runtime_substate<std::map<JitClosure*, JitClosure*>>(
      culebra::kSlotJitMultifnUplinks);
}

// The uplink table's only writers (JitThreadState::mf_body says why).
inline void _jit_multifn_uplink_set(JitClosure* body, JitClosure* dispatcher) {
  _jit_multifn_body_uplinks()[body] = dispatcher;
  if (_jit_thread.mf_body == body) _jit_thread.mf_body = nullptr;
}
inline void _jit_multifn_uplink_erase(JitClosure* body) {
  _jit_multifn_body_uplinks().erase(body);
  if (_jit_thread.mf_body == body) _jit_thread.mf_body = nullptr;
}

// The self-handle read a multifn body's prologue emits: the dispatcher
// this body was registered into, +1 for the frame (alive for the whole
// call — the caller invoked us through it). A miss — a body handle that
// escaped via `fn` and outlived its dispatcher — returns the unbound
// sentinel, which the binding's read guard turns into the NameError an
// undeclared name gets.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue
culebra_runtime_multifn_self(JitClosure* body) {
  // thread_state installs the Runtime-switch hook that clears the cache.
  auto& ts = *culebra_runtime_thread_state();
  if (ts.mf_body != body) {
    auto& uplinks = _jit_multifn_body_uplinks();
    auto it = uplinks.find(body);
    if (it == uplinks.end()) return JitValue{TAG_NO_SELF, 0};
    ts.mf_body = body;
    ts.mf_dispatcher = it->second;
  }
  ts.mf_dispatcher->refcount++;
  return JitValue{TAG_FUNC, reinterpret_cast<int64_t>(ts.mf_dispatcher)};
}

// The class-name read a class member's prologue emits: the class object its
// receiver was built by (an instance's JitObject::cls), or the receiver
// itself when the frame is a static's, +1 for the frame — alive for the
// whole call, since the receiver holds it. A miss — a member run with no
// receiver of its class, which only a decorator that stashed the raw
// closure can arrange, or an instance another isolate rebuilt — returns
// the unbound sentinel, which the binding's read guard turns into the
// NameError an undeclared name gets (the multifn_self precedent).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue
culebra_runtime_class_self(int8_t self_tag, int64_t self_data) {
  if (self_tag == TAG_OBJECT) {
    auto* o = reinterpret_cast<JitObject*>(self_data);
    JitObject* cls = o->proto() ? o->built_by() : o->is_class ? o : nullptr;
    if (cls) {
      cls->refcount++;
      return JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(cls)};
    }
  }
  return JitValue{TAG_NO_SELF, 0};
}

// Function-value introspection. `cls` is a JitClosure*; `prop` is
// one of "name" / "return_type" / "params". Mirrors the interp side's
// Value::eval_property dispatch for Value::Function. Unknown
// properties return Nil. Used by emit_property_get when the
// receiver tag is TAG_FUNC.
// Bound-method trampoline address (defined below): a method read as a value
// captures its receiver in a wrapper closure whose fn_ptr is this thunk.
inline void _jit_bound_method_thunk(JitValue* __ret, JitClosure*, int8_t, int64_t,
                                                   int64_t, JitValue*);

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue
culebra_runtime_fn_introspect_get(JitClosure* cls, const char* prop) {
  // A bound method presents its underlying method's signature (the interp's
  // _wrap_method_with_this carries name/params/return_type through). Look
  // through to the captured method before resolving the metadata.
  if (cls && cls->fn_ptr == reinterpret_cast<void*>(&_jit_bound_method_thunk))
    cls = reinterpret_cast<JitClosure*>(cls->captures[1]->value.data);
  const JitParamMeta* meta = _jit_presented_meta(cls);
  // Multifn dispatcher fallback: a dispatcher declares no parameters of its
  // own. Go through its record to its table and take the body's meta —
  // surfaces the first registered method's signature (interp parity with the
  // dispatcher exposing the first method's params/name/return_type).
  if (!meta) {
    if (const auto* rec = _jit_dispatcher_record(cls);
        rec && !rec->methods.empty())
      meta = _jit_presented_meta(rec->methods.front().body);
  }
  if (std::strcmp(prop, "name") == 0) {
    const char* n = (meta && meta->fn_name) ? meta->fn_name : "";
    auto* heap = _culebra_heap_str(std::string(n));
    return {TAG_STRING, reinterpret_cast<int64_t>(heap)};
  }
  if (std::strcmp(prop, "return_type") == 0) {
    const char* r = (meta && meta->return_type) ? meta->return_type : "";
    auto* heap = _culebra_heap_str(culebra::canonicalize_type_annotation(r));
    return {TAG_STRING, reinterpret_cast<int64_t>(heap)};
  }
  if (std::strcmp(prop, "params") == 0) {
    auto* arr = culebra_runtime_array_new();
    if (meta) {
      for (size_t i = 0; i < meta->n_params; i++) {
        auto* o = culebra_runtime_object_new();
        auto* nname = _culebra_heap_str(std::string(meta->names[i]));
        culebra_runtime_object_set(o, "name", false, TAG_STRING,
                                    reinterpret_cast<int64_t>(nname), 0, 0);
        bool m = meta->mut_bits &&
                 (meta->mut_bits[i / 8] & (1u << (i % 8)));
        culebra_runtime_object_set(o, "mut", false, TAG_BOOL,
                                    m ? 1 : 0, 0, 0);
        // Prefer declared (preserves `T`); fall back to effective.
        const char* tn = nullptr;
        if (meta->declared_type_names && meta->declared_type_names[i] &&
            meta->declared_type_names[i][0] != '\0') {
          tn = meta->declared_type_names[i];
        } else if (meta->type_names && meta->type_names[i]) {
          tn = meta->type_names[i];
        }
        auto* tname = _culebra_heap_str(
            culebra::canonicalize_type_annotation(tn ? tn : ""));
        culebra_runtime_object_set(o, "type", false, TAG_STRING,
                                    reinterpret_cast<int64_t>(tname), 0, 0);
        bool hd = meta->has_default_bits[i / 8] & (1u << (i % 8));
        culebra_runtime_object_set(o, "has_default", false, TAG_BOOL,
                                    hd ? 1 : 0, 0, 0);
        bool kr = meta->kwargs_rest_idx >= 0 &&
                  static_cast<int64_t>(i) == meta->kwargs_rest_idx;
        // kwargs_rest is reported via its dedicated flag — exclude it
        // from kw_only to match interp, which constructs the **rest
        // Parameter with kw_only=false regardless of separator order.
        bool ko = !kr && meta->first_kw_only_idx >= 0 &&
                  static_cast<int64_t>(i) >= meta->first_kw_only_idx;
        culebra_runtime_object_set(o, "kw_only", false, TAG_BOOL,
                                    ko ? 1 : 0, 0, 0);
        culebra_runtime_object_set(o, "kwargs_rest", false, TAG_BOOL,
                                    kr ? 1 : 0, 0, 0);
        culebra_runtime_array_push(arr, TAG_OBJECT,
                                    reinterpret_cast<int64_t>(o));
      }
    }
    return {TAG_ARRAY, reinterpret_cast<int64_t>(arr)};
  }
  return {TAG_NIL, 0};
}

extern "C++" {  // C++ linkage (these take std::vector&); we sit in extern "C"
// --- Backstop collector callbacks (forward-declared near _gc_heap) ---------
// The heap object a JitValue is, or null for one that is none.
inline void* _gc_object_of(const JitValue& v) {
  // TAG_STRING / TAG_STRINGVIEW are traced but not refcounted, so admit them
  // explicitly: a string or view held only inside a container must be marked
  // from its parent. A literal's data is not in the registry, so the heap
  // drops it harmlessly; the view descriptor and its owner_base backing are,
  // and get marked (the descriptor here, the backing via enumerate_children).
  bool traced =
      _is_refcounted_value_tag(v.tag) || _jit_gc_is_traced_only(v.tag);
  return traced ? reinterpret_cast<void*>(v.data) : nullptr;
}
// Push a JitValue's heap pointer as a GC child/root if it has one.
inline void _gc_push_value(std::vector<void*>& out, const JitValue& v) {
  if (void* p = _gc_object_of(v)) out.push_back(p);
}

// extern "C" to match the definition's linkage (we sit in an extern "C++"
// island; the thunk itself lives in the surrounding extern "C" block).
extern "C" void _jit_multifn_dispatcher_thunk(JitValue*, JitClosure*, int8_t,
                                              int64_t, int64_t, JitValue*);

// A `fn name` dispatcher shares the one dispatch thunk; its overloads live in
// its record (JitMultifnDispatcher::methods). The table is
// invisible to normal GC tracing, so a dispatcher owns its method bodies via
// the three hooks below (children → keep alive while reachable; release/sweep
// → drop the table entry when the dispatcher dies). This replaces pinning
// every body as a permanent root, so a dead `fn name` is reclaimed like the
// interpreter's (its dispatcher shared_ptr releasing the table on scope exit).
inline bool _jit_is_multifn_dispatcher(JitClosure* c) {
  return c && c->fn_ptr == reinterpret_cast<void*>(&_jit_multifn_dispatcher_thunk);
}

// A dispatcher's record, reached from the closure rather than through
// _jit_multifn_dispatchers — the executor's own idiom for closure-borne
// metadata (Exec::desc_of reads a VmFnDesc off the closure the same way,
// and discriminates by fn_ptr the same way). The map owns the record,
// and _jit_multifn_forget nils this cell before the record dies, so a
// dispatcher mid-teardown answers null rather than a dangling pointer.
inline JitMultifnDispatcher* _jit_dispatcher_record(JitClosure* c) {
  if (!_jit_is_multifn_dispatcher(c)) return nullptr;
  assert(c->n_captures == 2 && c->captures);
  // The null cell is the half-built dispatcher a collect can see between
  // closure_new and the cells, the window every closure with captures has.
  auto* cell = c->captures[kMultifnRecordCapture];
  if (!cell) return nullptr;
  return reinterpret_cast<JitMultifnDispatcher*>(cell->value.data);
}

// The single untyped overload's body, or null — the whole question a call
// site the compiler resolved to a `fn name` asks at run time. The compiler
// settled which chunk that body runs and which arities reach it
// (Binding::Known with via_mono), and that a resolved head holds this
// very dispatcher; what is left is whether the shortcut is still there.
inline JitClosure* _jit_dispatcher_mono_body(JitClosure* c) {
  assert(_jit_is_multifn_dispatcher(c) && c->captures[kMultifnMonoCapture]);
  return reinterpret_cast<JitClosure*>(
      c->captures[kMultifnMonoCapture]->value.data);
}

// Mint a dispatcher named `name` with an empty table of its own: the
// closure, its record, and the cells that tie them. Every place a dispatcher
// comes into existence uses it — a `fn name` declaration executing, an
// effects fork's copy, and one rebuilt from a message — so a dispatcher
// without its cells is not a state that exists. Returns +1 (the caller's
// binding owns it).
inline JitClosure* _jit_multifn_new_dispatcher(std::string_view name,
                                               size_t arity) {
  auto* c = culebra_runtime_closure_new(
      reinterpret_cast<void*>(&_jit_multifn_dispatcher_thunk),
      /*n_captures=*/2, arity, /*flags=*/0, /*meta=*/nullptr);
  auto& rec = _jit_multifn_dispatchers()[c];
  rec.name = std::string(name);
  c->captures[kMultifnRecordCapture] = culebra_runtime_cell_new(
      TAG_LONG, reinterpret_cast<int64_t>(&rec));
  c->captures[kMultifnMonoCapture] = culebra_runtime_cell_new(TAG_NIL, 0);
  return c;
}

// Forward-declared above for the trait-conformance walk: a dispatcher's own
// arity is just one overload's, so report the widest overload's positional
// count.
inline size_t _jit_dispatcher_max_arity(JitClosure* cls) {
  size_t arity = cls ? cls->arity : 0;
  if (const auto* rec = _jit_dispatcher_record(cls))
    for (const auto& e : rec->methods)
      arity = std::max(arity, e.param_types.size());
  return arity;
}

// Push a dispatcher's overload bodies as mark-phase children.
inline void _jit_multifn_push_bodies(JitClosure* c, std::vector<void*>& out) {
  if (const auto* rec = _jit_dispatcher_record(c))
    for (const auto& e : rec->methods)
      if (e.body) out.push_back(e.body);
}

// Drop a dead dispatcher's record and table. `release_bodies` is true on
// the RC path (refcount hit 0 with no cycle → release each body's table-held
// +1; the cascade is precise, so pending `drop`s fire) and false on the
// sweep path (the bodies are reclaimed by their own sweep entries — releasing
// here would double-free).
inline void _jit_multifn_forget(JitClosure* c, bool release_bodies) {
  auto& dispatchers = _jit_multifn_dispatchers();
  auto dit = dispatchers.find(c);
  if (dit == dispatchers.end()) return;
  // Sever the closure's own uplink first, on the refcount path: the release
  // cascade below runs user `drop` bodies, and a collect fired from one
  // still enumerates this dispatcher (it is not freed until its caller
  // returns). Every consumer reads the record through that capture, so
  // nil'ing it is what makes "the record is gone" and "the map entry is
  // gone" the same instant. The sweep path must NOT touch the cell: it is
  // condemned in the same pass and may already have been freed — and
  // nothing can reach a swept dispatcher again anyway.
  if (release_bodies) {
    c->captures[kMultifnRecordCapture]->value = JitValue{TAG_NIL, 0};
    c->captures[kMultifnMonoCapture]->value = JitValue{TAG_NIL, 0};
  }
  // Detach the record FIRST, then release: the natural refcount-0 cascade
  // fires pending `drop`s (user code) that may re-declare this very name —
  // it must find a fresh dispatcher, not the dying one. (Cycle-held remains
  // park for the GC backstop's finalize pass.)
  auto& methods = dit->second.methods;
  // The bodies' self-recursion uplinks die with the table on both paths —
  // the sweep reclaims the bodies through their own entries, and a stale
  // uplink would dangle at the raw-pointer layer.
  for (auto& e : methods)
    if (e.body) _jit_multifn_uplink_erase(e.body);
  std::vector<JitMultiMethodEntry> doomed;
  if (release_bodies) doomed = std::move(methods);
  dispatchers.erase(dit);
  for (auto& e : doomed)
    if (e.body)
      _culebra_value_release_impl(TAG_FUNC,
                                  reinterpret_cast<int64_t>(e.body));
}

// Children of a live object, for the mark phase. Pushes raw pointers (the heap
// re-reads the tag from its registry). Captures (Cells) and `proto` are direct
// object pointers; all other children are refcounted JitValue payloads.
// Answers the size of the buffers it read them from (Heap::ChildrenFn).
inline size_t _jit_gc_enumerate_children(void* obj, uint8_t tag,
                                         std::vector<void*>& out) {
  size_t buffers = 0;
  switch (tag) {
    case GC_TAG_FUNC: {
      auto* c = static_cast<JitClosure*>(obj);
      for (size_t i = 0; i < c->n_captures; i++)
        if (c->captures[i]) out.push_back(c->captures[i]);
      buffers = c->n_captures * sizeof(*c->captures);
      if (_jit_is_multifn_dispatcher(c)) _jit_multifn_push_bodies(c, out);
      break;
    }
    case GC_TAG_ARRAY:
    case GC_TAG_TUPLE: {
      auto* a = static_cast<JitArray*>(obj);
      for (size_t i = 0; i < a->size; i++) _gc_push_value(out, a->items[i]);
      buffers = a->size * sizeof(*a->items);
      break;
    }
    case GC_TAG_SET: {
      auto* s = static_cast<JitSet*>(obj);
      for (auto& m : s->members) _gc_push_value(out, m.value());
      buffers = s->members.size() * sizeof(s->members[0]);
      break;
    }
    case GC_TAG_OBJECT: {
      auto* o = static_cast<JitObject*>(obj);
      for (auto& e : o->slots) _gc_push_value(out, e.value);
      buffers = o->slots.size() * sizeof(o->slots[0]);
      // Walk each sidecar it still has, independently — NOT the map
      // through key_order. The release cascade tears key_order down
      // before it releases the map's entries, so a collect fired from an
      // entry's drop body mid-cascade would otherwise see no non-string
      // children at all and condemn the not-yet-released ones (their
      // finalize/sweep frees them under the cascade's feet — a
      // nondeterministic early drop, then a slab-corrupting release).
      // Marking is set-based, so pushing a key from both sidecars is
      // harmless.
      if (o->key_order) {
        for (const auto& k : *o->key_order) _gc_push_value(out, k.value());
        buffers += o->key_order->size() * sizeof((*o->key_order)[0]);
      }
      if (o->non_string_props) {
        buffers += o->non_string_props->size() *
                   sizeof(*o->non_string_props->begin());
        for (const auto& [k, e] : *o->non_string_props) {
          _gc_push_value(out, k.value());
          _gc_push_value(out, e.value);
        }
      }
      if (o->proto()) {
        out.push_back(o->proto());
        if (auto* cls = o->built_by()) out.push_back(cls);
      }
      if (auto* meta = o->class_meta_of()) out.push_back(meta);
      _jit_handle_each_value(o, [&](JitValue& v) { _gc_push_value(out, v); });
      if (auto* frame = o->generator_frame())
        _jit_gen_frame_children(frame, out);
      break;
    }
    case GC_TAG_CELL:
      _gc_push_value(out, static_cast<JitCell*>(obj)->value);
      break;
    case GC_TAG_STRINGVIEW: {
      // A view's single child is the backing String it borrows. Rooting it
      // keeps the traced-only backing alive for as long as the view is
      // reachable. owner_base is a registered String base or nullptr (an
      // untracked literal / interned name), which the mark drops harmlessly.
      auto* base = static_cast<JitStringView*>(obj)->owner_base;
      if (base) out.push_back(const_cast<char*>(base));
      break;
    }
  }
  return buffers;
}

// Roots held in containers outside any scanned stack. Exhaustive over the
// jit.h-local global tables; the cached namespace objects (built in
// stdlib_rt.h) are instead pinned at creation, so they need no entry here.
// The bytecode executor's inline frames keep their registers in a heap
// stack the machine-stack scan does not walk (vm.h's Exec::VmStack); set when
// a VM program is prepared.
inline void (*_jit_vm_stack_roots_hook)(std::vector<void*>& out) = nullptr;

inline void _jit_gc_enumerate_roots(std::vector<void*>& out) {
  for (auto& [_, v] : _jit_module_table()) _gc_push_value(out, v);
  if (_jit_vm_stack_roots_hook) _jit_vm_stack_roots_hook(out);
  for (auto& [_, methods] : _jit_trait_default_impls())
    for (auto& [__, cls] : methods)
      if (cls) out.push_back(cls);
  // Multimethod dispatchers and their bodies are NOT pinned here: a dispatcher
  // is kept alive by its env / module binding (a normal GC root) and owns its
  // bodies via _jit_gc_enumerate_children, so a `fn name` whose scope dies is
  // reclaimed (table entry dropped in release/sweep) — symmetric with interp.
  for (auto& v : _culebra_defer_stack()) _gc_push_value(out, v);
  auto& rt = culebra::current_runtime();
  if (rt.thrown_data)
    _gc_push_value(out, JitValue{rt.thrown_tag, rt.thrown_data});
  // In-flight algebraic-effect abort payloads (rt_runtime.inc.h): each lives only
  // inside its unwinding CulebraEffAbort exception object, off the scanned
  // stack, so a collect mid-unwind would sweep it without this root.
  for (auto& v : _eff_abort_inflight()) _gc_push_value(out, v);
  // An error Object passed on waits in the Runtime, or in a snapshot while a
  // cleanup runs — off the scanned stack either way, its error pending or not.
  auto passed_root = [&](const _PassedError& p) {
    if (p.obj)
      _gc_push_value(out, JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(p.obj)});
  };
  passed_root(_passed_error(rt));
  for (auto& s : _pending_save_stack()) passed_root(s.passed_object);
}

// Backstop reclaim of one unmarked object: free its owned C++ buffers and
// `delete` the struct. NO `drop`, NO recursive child release — children are
// reclaimed by their own sweep entry, so each object is freed exactly once.
inline void _jit_gc_sweep_object(void* obj, uint8_t tag) {
  switch (tag) {
    case GC_TAG_FUNC: {
      auto* c = static_cast<JitClosure*>(obj);
      // A swept dispatcher is cycle garbage; drop its table entry (its bodies
      // have their own sweep entries, so don't release them here).
      if (_jit_is_multifn_dispatcher(c))
        _jit_multifn_forget(c, /*release_bodies=*/false);
      std::free(c->captures);
      delete c;
      break;
    }
    case GC_TAG_ARRAY:
    case GC_TAG_TUPLE:
      _jit_array_free(static_cast<JitArray*>(obj), static_cast<int8_t>(tag));
      break;
    case GC_TAG_OBJECT: {
      auto* o = static_cast<JitObject*>(obj);
      _jit_owned_unregister(o);  // owned-stack tombstone (sweep path)
      delete o->key_order;
      delete o->non_string_props;
      if (o->is_dict) delete o->dict_;
      if (o->is_class_meta) delete o->specials;
      if (auto* frame = o->generator_frame()) _jit_gen_frame_sweep(frame);
      delete o->handle_of();
      delete o->error_trace_of();  // the sweep frees its Array on its own
      _jit_enum_forget(o);
      delete o;
      break;
    }
    case GC_TAG_TENSOR:
      delete static_cast<JitTensor*>(obj);  // ~JitTensor drops the shared_ptr
      break;
    case GC_TAG_SET: {
      auto* s = static_cast<JitSet*>(obj);
      delete s->index;
      delete s;
      break;
    }
    case GC_TAG_CELL:
      delete static_cast<JitCell*>(obj);
      break;
    case GC_TAG_STRING: {
      // Registered at the bytes pointer; the slab base is the length header
      // just before it (see _str_alloc). No destructor, no children. Free
      // back to the slab with the exact byte count _str_alloc requested
      // (header + len + NUL), recomputed from the length header before it is
      // overwritten by the free-list link.
      auto* data = static_cast<char*>(obj);
      size_t total = sizeof(JitStrHeader) + _str_len(data) + 1;
      _slab().free(data - sizeof(JitStrHeader), total);
      break;
    }
    case GC_TAG_STRINGVIEW:
      // The descriptor is a trivial POD (borrowed ptr/len + owner_base edge);
      // the backing it borrows is a separate GC node, reclaimed on its own.
      std::free(obj);
      break;
  }
}
}  // extern "C++"

// What dispatch reads off an argument. The label is the `value_dyn_type`
// rule (one dynamic type name per tag), which for primitives is
// `_culebra_tag_name` but for a class instance or a variant is its own
// `class` tag — that's why this can't share the tag-only switch. A
// variant also carries the enum it belongs to, which its label alone
// can't tell an `x: Result` param.
inline culebra::ArgType _jit_value_arg_type(JitValue v) {
  switch (v.tag) {
    case TAG_NIL:        return {"Nil", {}};
    case TAG_BOOL:       return {"Bool", {}};
    case TAG_LONG:       return {"Long", {}};
    case TAG_FLOAT:      return {"Float", {}};
    case TAG_STRING:     return {"String", {}};
    case TAG_STRINGVIEW: return {"StringView", {}};
    case TAG_ARRAY:      return {"Array", {}};
    case TAG_TUPLE:      return {"Tuple", {}};
    case TAG_SET:        return {"Set", {}};
    case TAG_FUNC:       return {"Function", {}};
    case TAG_TENSOR:     return {"Tensor", {}};
    case TAG_OBJECT: {
      auto* obj = reinterpret_cast<JitObject*>(v.data);
      auto cls = _jit_derived_class_tag(obj);
      if (cls.empty())
        return {.name = "Object", .error_kind = _jit_error_kind(obj),
                .object = true};
      // Carry the class's conformance cache along: scoring a trait param
      // reads it, and only the value knows which class this name is.
      return {.name = cls,
              .enum_name = _jit_enum_name(obj).value_or(std::string_view{}),
              .conformance = _jit_meta_conformance(obj),
              .object = true,
              .answers_itself = _jit_answers_for_itself(obj)};
    }
  }
  return {.name = "Object", .object = true};
}

// Adapter: supplies the param-types accessor for the shared pick
// algorithm both engines fixed on.
inline int64_t _jit_multifn_pick(
    const std::vector<JitMultiMethodEntry>& methods,
    const std::vector<culebra::ArgType>& arg_types,
    const std::vector<std::string_view>& kwarg_keys = {}) {
  return culebra::multifn_pick(
      methods, arg_types, kwarg_keys,
      [](const JitMultiMethodEntry& m) -> const std::vector<std::string>& {
        return m.param_types;
      },
      [](const JitMultiMethodEntry& m) { return m.variadic; },
      [](const JitMultiMethodEntry& m) { return m.min_params; },
      [](const JitMultiMethodEntry& m) -> const std::vector<std::string>& {
        return m.param_names;
      });
}

// Does any overload in this table declare a trait-typed parameter? Asked per
// resolve rather than cached: the table is a handful of entries with a handful
// of parameters, and a cache would owe invalidation to trait registration,
// which can happen after the table is built.
inline bool _jit_multifn_wants_trait_warmup(
    const std::vector<JitMultiMethodEntry>& methods) {
  for (const auto& m : methods)
    for (const auto& t : m.param_types)
      if (culebra::param_type_mentions_trait(t)) return true;
  return false;
}

// Pick the body a multifn dispatcher closure runs for the positional arg
// types. Throws DispatchError on no-match / ambiguous; `release` runs before
// every throw, letting the kwargs-path caller drop the +1s it owns.
inline JitClosure* _jit_multifn_resolve(
    JitClosure* cls, JitValue* positional, int64_t n_pos,
    int64_t line, int64_t col,
    std::function<void()> release = nullptr,
    const std::vector<std::string_view>& kwarg_keys = {}) {
  const auto* rec = _jit_dispatcher_record(cls);
  if (!rec) {
    if (release) release();
    throw std::runtime_error("internal: multimethod dispatcher missing name");
  }
  const auto& methods = rec->methods;
  auto fail = [&](const char* what) -> std::string {
    if (release) release();
    return culebra::format("{} for `{}`", what, rec->name);
  };
  if (methods.empty()) {
    throw culebra::CulebraError("DispatchError",
        fail("no matching method"), line, col);
  }
  std::vector<culebra::ArgType> arg_types(static_cast<size_t>(n_pos));
  for (size_t i = 0; i < arg_types.size(); i++) {
    arg_types[i] = _jit_value_arg_type(positional[i]);
  }
  // Pre-populate trait conformance cache so multifn_specificity can score
  // `fn show(x: Stringer)` style trait params without holding the arg
  // instances — and only where it can: snapshot_trait_names assumes a
  // trait-free program has an empty registry, but the preamble registers the
  // built-in traits, so the registry is never empty and every table used to
  // pay the whole sweep. Only a class instance has a cache to fill; a
  // primitive or a bare Object is scored from the built-in table directly.
  auto has_cache = [](const culebra::ArgType& a) {
    return a.conformance != nullptr;
  };
  // An instance that answers for itself is scored from a table made for it
  // here, never its class's.
  std::vector<culebra::TraitConformance> own;
  if (std::ranges::any_of(arg_types, has_cache) &&
      _jit_multifn_wants_trait_warmup(methods)) {
    own.resize(arg_types.size());
    for (size_t i = 0; i < arg_types.size(); i++) {
      if (!arg_types[i].answers_itself) continue;
      std::shared_lock lock(culebra::trait_mutex());
      own[i].gen = culebra::trait_generation();
      arg_types[i].conformance = &own[i];
      arg_types[i].answers_itself = false;
    }
    for (const auto& trait_name : culebra::snapshot_trait_names()) {
      for (size_t i = 0; i < arg_types.size(); i++) {
        if (!has_cache(arg_types[i])) continue;
        bool c = _jit_conforms_to_trait(positional[i].tag, positional[i].data,
                                        trait_name);
        if (arg_types[i].conformance == &own[i])
          own[i].by_trait[trait_name] = c;
      }
    }
  }
  auto pick = _jit_multifn_pick(methods, arg_types, kwarg_keys);
  if (pick == -1) {
    // One definition, and it stops taking positionals where this call went
    // on: name the keyword-only parameter the next one was written for.
    std::string hint;
    if (methods.size() == 1) {
      const JitParamMeta* meta = methods[0].body->meta;
      if (meta && meta->first_kw_only_idx >= 0 &&
          n_pos > meta->first_kw_only_idx)
        hint = culebra::keyword_only_hint(_jit_kw_only_name(meta));
    }
    throw culebra::CulebraError("DispatchError",
        fail("no matching method") + hint, line, col);
  }
  if (pick == -2) {
    throw culebra::CulebraError("DispatchError",
        fail("ambiguous dispatch"), line, col);
  }
  return methods[static_cast<size_t>(pick)].body;
}

// Do THESE arguments take the shortcut? An unannotated overload has no gate
// and admits every call its arity accepts; an annotated one admits the
// arguments that match it as the picker would match them, and sends the rest
// to the picker, which is what keeps a mismatch's DispatchError coming from
// where it always came from (the body's own check reports a TypeError at the
// argument instead). Declining is always safe — the picker decides — so the
// gate needs no answer the picker would not give: a trait scores only from
// the conformance cache the picker warms, and declines while it is cold or
// for an argument that answers for itself (ArgType::answers_itself).
inline bool _jit_mono_admits(const JitMultifnDispatcher& d, int64_t n_args,
                             const JitValue* args) {
  if (d.mono_annotations.empty()) return true;
  if (static_cast<size_t>(n_args) != d.mono_annotations.size()) return false;
  for (size_t i = 0; i < d.mono_annotations.size(); ++i) {
    const auto* a = d.mono_annotations[i];
    if (a && !_culebra_annotation_decides(
                 *a, static_cast<int8_t>(args[i].tag), args[i].data, [&] {
                   return culebra::multifn_specificity(
                              a->text, _jit_value_arg_type(args[i]))
                              .tier >= 0;
                 }))
      return false;
  }
  return true;
}

// The same question from a call site the compiler resolved to an annotated
// lone overload (Chunk::Reach::MonoGated), which enters the body only on a
// yes and otherwise calls the dispatcher as an unresolved site would.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_mono_admits(
    JitClosure* dispatcher, int64_t n_args, const JitValue* args) {
  const auto* rec = _jit_dispatcher_record(dispatcher);
  return rec && _jit_mono_admits(*rec, n_args, args);
}

// The body a positional call of the dispatcher `cls` runs, borrowed from its
// table: for the thunk below, and for an executor that enters the body
// itself. A DispatchError consumes the receiver and the arguments first, as
// the body would have (callee-cleans-on-dispatch-error).
inline JitClosure* _jit_dispatcher_pick(JitClosure* cls, JitValue self,
                                        int64_t n_args, JitValue* args) {
  // Monomorphic shortcut (see JitMultifnDispatcher): no resolution and no
  // throw. The record comes off the closure's own capture, so the plain
  // `fn name` call reaches its body through three loads and no table.
  if (const auto* rec = _jit_dispatcher_record(cls)) {
    const auto* m = rec->mono;
    auto n = static_cast<size_t>(n_args);
    if (m && n >= m->min_params &&
        (m->variadic || n <= m->param_types.size()) &&
        _jit_mono_admits(*rec, n_args, args))
      return m->body;
  }
  return _jit_multifn_resolve(
      cls, args, n_args, _jit_thread.call_line, _jit_thread.call_col, [&]() {
        _culebra_value_release_impl(self.tag, self.data);
        for (int64_t i = 0; i < n_args; i++)
          _culebra_value_release_impl(args[i].tag, args[i].data);
      });
}

// JitFn-ABI shared thunk installed as `fn_ptr` on every multimethod
// dispatcher closure. The `cls` identity (load-bearing comparison in
// `culebra_runtime_call_with_kwargs` to intercept the kwargs path) leads
// through its record capture (_jit_dispatcher_record) to the multimethod
// name. The picked body takes the arguments and `self`: nil for a free
// function, the receiver for a class's overloaded method.
inline void _jit_multifn_dispatcher_thunk(JitValue* __ret, JitClosure* cls,
                                          int8_t self_val_tag,
                                          int64_t self_val_data,
                                          int64_t n_args, JitValue* args) {
  JitValue self_val{self_val_tag, self_val_data};
  *__ret = _jit_invoke(_jit_dispatcher_pick(cls, self_val, n_args, args),
                       self_val, n_args, args);
}

// Record the call-site position read by `_jit_multifn_dispatcher_thunk` on
// the DispatchError path. Published by the compiled call sites just before
// an indirect closure call. Kept trivial so it inlines to two stores.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_call_site_at(
    JitThreadState* ts, int64_t line, int64_t col) {
  ts->call_line = line;
  ts->call_col = col;
  // The boundary position defaults to the call site (they coincide for
  // every non-UFCS call shape); a pending override published just before
  // this call (set_call_boundary — the UFCS chain head) wins and is
  // consumed, so it can never leak into a later call.
  if (ts->pending_boundary_line || ts->pending_boundary_col) {
    ts->boundary_line = ts->pending_boundary_line;
    ts->boundary_col = ts->pending_boundary_col;
    ts->pending_boundary_line = 0;
    ts->pending_boundary_col = 0;
  } else {
    ts->boundary_line = line;
    ts->boundary_col = col;
  }
  // Default the arg0 position to the call site: it is read only on the
  // (callback) body-coercion arg0 type-error path, where the call site is the
  // right position. The as-value path instead threads per-arg positions below.
  ts->arg0_line = line;
  ts->arg0_col = col;
  // Reset the per-arg position count: only the indirect (as-value) call path
  // repopulates it (via set_arg_pos) right after this. A HOF callback reaches
  // its per-element call with the count still 0, marking it as the callback
  // path so the dispatch uses body-coercion wording.
  ts->argpos_n = 0;
}
// The same over this thread's state, for a caller that has not fetched it
// (the executor, and the runtime's own callbacks into user code). A compiled
// frame publishes through the `_at` form on the pointer its prologue holds.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_call_site(
    int64_t line, int64_t col) {
  culebra_runtime_set_call_site_at(&_jit_thread, line, col);
}

// Publish the boundary position of the NEXT call (see _jit_thread.boundary_*):
// a UFCS site's chain head, emitted after the arguments and immediately
// before the call, so the set_call_site inside the call consumes it before
// any other call can.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_call_boundary(
    int64_t line, int64_t col) {
  _jit_thread.pending_boundary_line = line;
  _jit_thread.pending_boundary_col = col;
}

// Record the position of the indirect call's i-th argument (see _jit_thread.argpos_*),
// emitted per argument just before the call. Bounds-checked; the count tracks
// the highest index seen so the trampoline knows how many are valid.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_arg_pos(
    int64_t i, int64_t line, int64_t col) {
  if (i < 0 || i >= _JIT_ARGPOS_MAX) return;
  _jit_thread.argpos_line[i] = line;
  _jit_thread.argpos_col[i] = col;
  if (static_cast<int>(i) + 1 > _jit_thread.argpos_n)
    _jit_thread.argpos_n = static_cast<int>(i) + 1;
}

// Per-element invoke for the EAGER higher-order helpers: publish the HOF
// call site first so the callee prologue's typed-param position snapshot
// (culebra_runtime_param_pos) never reads a stale position left by the
// previous element's body — its inner calls overwrite the thread-locals.
// A lazy method's step calls through it too (_iter_call), at the site that
// made its iterator.
inline JitValue _culebra_invoke1_at(JitClosure* fn, JitValue a,
                                    int64_t line, int64_t col) {
  culebra_runtime_set_call_site(line, col);
  return _culebra_invoke1(fn, a);
}
inline JitValue _culebra_invoke2_at(JitClosure* fn, JitValue a, JitValue b,
                                    int64_t line, int64_t col) {
  culebra_runtime_set_call_site(line, col);
  return _culebra_invoke2(fn, a, b);
}


// Resolve the position a typed-parameter error should report for param `idx`,
// interp-binder style: a positional argument reports at its own expression
// (set_arg_pos), a kwarg-/default-filled slot at the call site (set_call_site);
// the baked def position is the last resort for C++-driven entries that never
// ran set_call_site. Returned packed (line << 32 | col) so the prologue
// snapshot is one call per typed param. Snapshotted BEFORE defaults bind —
// a default expression's own calls clobber the thread-locals.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_param_pos(
    int64_t idx, int64_t def_line, int64_t def_col) {
  int64_t l = def_line, c = def_col;
  if (idx >= 0 && idx < _jit_thread.argpos_n) {
    l = _jit_thread.argpos_line[idx];
    c = _jit_thread.argpos_col[idx];
  } else if (_jit_thread.call_line) {
    l = _jit_thread.call_line;
    c = _jit_thread.call_col;
  }
  return _jit_pack_pos(l, c);
}

// Batched form of set_call_site + N× set_arg_pos: one runtime call per
// call site instead of N+1. `packed` is a compile-time constant array of
// (line << 32 | col) — every position the codegen publishes is static —
// so the emitter puts it in rodata. The resulting thread-local state is
// identical to the per-arg calls, including `_jit_thread.argpos_n`, whose
// "0 = HOF body-coercion path" meaning downstream readers rely on.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_call_positions_at(
    JitThreadState* ts, int64_t line, int64_t col, int64_t n,
    const int64_t* packed) {
  culebra_runtime_set_call_site_at(ts, line, col);
  int64_t k = n < _JIT_ARGPOS_MAX ? n : _JIT_ARGPOS_MAX;
  for (int64_t i = 0; i < k; i++) {
    auto pos = _jit_unpack_pos(packed[i]);
    ts->argpos_line[i] = pos.line;
    ts->argpos_col[i] = pos.col;
  }
  ts->argpos_n = static_cast<int>(k);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_call_positions(
    int64_t line, int64_t col, int64_t n, const int64_t* packed) {
  culebra_runtime_set_call_positions_at(&_jit_thread, line, col, n, packed);
}

// Record the position of a HOF's callback argument (see _jit_thread.callback_*),
// emitted by the JIT just before a HOF runtime call so a non-Function
// callback's type error points at the argument like the interp.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_set_callback_arg_site(
    int64_t line, int64_t col) {
  _jit_thread.callback_line = line;
  _jit_thread.callback_col = col;
}

// A dispatcher over a table of its own holding `dispatcher`'s overloads,
// each body replaced by its entry in `bodies` (+1 taken for the new table),
// which follows the copy back for its self-reference. Returns +1.
inline JitClosure* _jit_multifn_copy(
    JitClosure* dispatcher,
    const std::unordered_map<JitClosure*, JitClosure*>& bodies) {
  const auto* from = _jit_dispatcher_record(dispatcher);
  auto* copy = _jit_multifn_new_dispatcher(from->name, dispatcher->arity);
  auto& methods = _jit_dispatcher_record(copy)->methods;
  methods = from->methods;
  for (auto& m : methods) {
    m.body = bodies.at(m.body);
    m.body->refcount++;
    _jit_multifn_uplink_set(m.body, copy);
  }
  _jit_multifn_refresh_mono(copy);
  return copy;
}

// Append a method to a multimethod table (replacing an entry with an
// identical param-type sequence — same-declaration overload semantics).
// `into` is the dispatcher this declaration already installed earlier in
// the SAME activation (a preceding same-scope overload, or the previous
// arm of one class member's overload set); passing null mints a fresh
// dispatcher over a fresh table. That is the interp's rule (has_own on
// the declaring env frame): a decl re-run in a new activation — a `fn`
// inside a loop or a re-entered function, a class declaration executed
// twice — gets its own table, so its bodies keep that activation's
// captures instead of being displaced by the next run. Returns the
// dispatcher with a +1 for the caller (the env binding), which owns the
// matching release.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitClosure*
culebra_runtime_multifn_register_and_install(const char* name_cstr,
                                             JitClosure* into,
                                             JitClosure* body,
                                             const char* const* param_types,
                                             int64_t n_param_types,
                                             int64_t variadic,
                                             int64_t min_arity,
                                             const char* const* param_names) {
  JitMultiMethodEntry method;
  // Caller's `body` arrives at +1; the table takes that ownership
  // outright. On replace, the displaced body's +1 is released below.
  method.body = body;
  method.variadic = variadic != 0;
  method.min_params = static_cast<size_t>(min_arity);
  method.param_types.reserve(static_cast<size_t>(n_param_types));
  method.param_names.reserve(static_cast<size_t>(n_param_types));
  for (int64_t i = 0; i < n_param_types; i++) {
    // Canonicalize so `Long|Float` and `Long | Float` dedup to one entry.
    method.param_types.emplace_back(culebra::canonicalize_type_annotation(
        param_types[i] ? param_types[i] : ""));
    method.param_names.emplace_back(
        param_names && param_names[i] ? param_names[i] : "");
  }

  // Resolve the dispatcher FIRST (+1 handed to the caller), before the
  // displaced body's release below: that release can cascade into the
  // previous declaration's whole capture chain and kill this very
  // dispatcher mid-install — its forget would then erase the table entry
  // the new body was just installed into (a re-declared `fn` would
  // dispatch into a void). The caller's +1 pins the dispatcher across the
  // cascade, so forget can only run once no newer registration owns it.
  JitClosure* dispatcher = into;
  JitMultifnDispatcher* rec = _jit_dispatcher_record(into);
  if (rec) {
    into->refcount++;  // hand a +1 back to the caller
  } else {
    // A fresh activation of this declaration: its own dispatcher over its
    // own table. closure_new returns +1; the caller becomes the owner.
    dispatcher = _jit_multifn_new_dispatcher(
        name_cstr, static_cast<size_t>(n_param_types));
    rec = _jit_dispatcher_record(dispatcher);
  }

  auto& methods = rec->methods;
  JitClosure* displaced = nullptr;
  for (auto& existing : methods) {
    if (existing.param_types == method.param_types) {
      displaced = existing.body;
      existing = std::move(method);
      break;
    }
  }
  if (!displaced) methods.push_back(std::move(method));
  // The body's self-recursion uplink (culebra_runtime_multifn_self); leaves
  // with the table entry, so it can never outlive the dispatcher it names.
  _jit_multifn_uplink_set(body, dispatcher);
  // Table and shortcut are final BEFORE the displaced body's table +1 goes:
  // the cascade fires pending `drop`s (user code) that may dispatch this
  // very name, so neither may still hold the freed body. Cycle-held remains
  // park for the GC backstop.
  _jit_multifn_refresh_mono(dispatcher);
  if (displaced) {
    _jit_multifn_uplink_erase(displaced);
    _culebra_value_release_impl(TAG_FUNC,
                                reinterpret_cast<int64_t>(displaced));
  }
  return dispatcher;
}

// Auto-synthesized `class.parameters()` walker, mirroring the interp
// parameters() walker. Walks `val`
// recursively: Arrays are descended element-wise, plain Object dicts
// (no meta of their own) are descended into their property values, and
// class instances are collected as leaves. Scalars are skipped.
// Property keys starting with '_' are skipped (private/cache fields).
// Each collected leaf is appended to `out` with its refcount bumped
// (+1 retained); the caller owns `out`'s eventual release.
inline void _jit_walk_collect_params(JitValue v, JitArray* out);

inline void _jit_walk_collect_params_object(JitObject* obj, JitArray* out) {
  // Both backends iterate Object properties in insertion order. The
  // Shape's names vector already stores them in declaration order.
  if (!obj->shape) return;
  for (size_t i = 0; i < obj->prop_size(); i++) {
    std::string_view key(obj->prop_name(i));
    if (!key.empty() && key[0] == '_') continue;
    _jit_walk_collect_params(obj->slots[i].value, out);
  }
}

inline void _jit_walk_collect_params(JitValue v, JitArray* out) {
  if (v.tag == TAG_ARRAY) {
    auto* arr = reinterpret_cast<JitArray*>(v.data);
    for (size_t i = 0; i < arr->size; i++) {
      _jit_walk_collect_params(arr->items[i], out);
    }
  } else if (v.tag == TAG_OBJECT) {
    auto* obj = reinterpret_cast<JitObject*>(v.data);
    if (culebra_runtime_object_is_instance(obj)) {
      // Class instance — leaf parameter, collect.
      culebra_runtime_value_retain(v.tag, v.data);
      culebra_runtime_array_push(out, v.tag, v.data);
    } else {
      // Plain Object dict — recurse into values.
      _jit_walk_collect_params_object(obj, out);
    }
  }
}

// Entry point invoked from JIT IR for `model.parameters()` when the
// receiver is a class instance and has no user-defined `parameters`
// method. Returns a fresh +1 Array of class-instance Values.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_class_parameters_walk(
    JitObject* obj) {
  auto* result = culebra_runtime_array_new();
  _jit_walk_collect_params_object(obj, result);
  return {TAG_ARRAY, reinterpret_cast<int64_t>(result)};
}

// --- Cell runtime ---

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitCell* culebra_runtime_cell_new(int8_t tag,
                                                               int64_t data) {
  auto* c = new JitCell();
  c->refcount = 1;
  c->value.tag = tag;
  c->value.data = data;
  _gc_register(c, GC_TAG_CELL);
  return c;
}

// --- Closure runtime ---

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitClosure* culebra_runtime_closure_new(
    void* fn_ptr, size_t n_captures, size_t arity, uint64_t flags,
    const JitParamMeta* meta) {
  auto* c = new JitClosure();
  c->refcount = 1;
  c->fn_ptr = fn_ptr;
  c->n_captures = n_captures;
  c->flags = static_cast<uint32_t>(flags);
  c->meta = meta;
  // calloc (zero-init): the caller fills captures[i] after this returns, and a
  // collect in that window would otherwise read uninitialised slots as roots.
  c->captures =
      n_captures ? static_cast<JitCell**>(
                       std::calloc(n_captures, sizeof(JitCell*)))
                 : nullptr;
  c->arity = static_cast<uint32_t>(arity);
  _gc_register(c, GC_TAG_FUNC);
  return c;
}

// `frames` are a fork's: shallow copies, which share with the frames they were
// copied from the boxes their variables live in and the closures reaching
// those. A box is an instance of one of `box_classes`, a class each computation
// declares for itself (nil for one without boxes). Each box the frames reach is
// copied, whether a frame holds it or only a closure does (one of a scope the
// frame has left, or of a scope that ran within one state). A closure that
// reaches a copied box, through its cells or a closure in one, is copied onto
// cells reaching the fork's boxes, and the copies are stored in the originals'
// places. A cell that reaches no such box stays shared, as do arrays, objects
// and the closures they hold: a fork owns the computation's own variables, not
// the values they hold. An iterator this fork alone holds (bindings.h,
// _iter_fork) is walked as a frame is: a callback in one is the computation's.
// A named fn's dispatcher is copied with every body in its table.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_eff_recapture(
    JitArray* frames, JitArray* box_classes) {
  std::unordered_set<const JitObject*> classes;
  for (size_t i = 0; i < box_classes->size; i++)
    if (const auto& c = box_classes->items[i]; c.tag == TAG_OBJECT)
      classes.insert(reinterpret_cast<JitObject*>(c.data));
  if (classes.empty()) return;
  // No collect from here on, as the tables below are out of the collector's
  // sight.
  culebra::gc::Heap::CollectPause pause(_gc_heap());
  std::unordered_map<int64_t, JitOwnedVal> box_copy;
  auto closure_of = [](const JitValue& v) -> JitClosure* {
    if (v.tag != TAG_FUNC) return nullptr;
    auto* c = reinterpret_cast<JitClosure*>(v.data);
    return c->flags & JIT_CLOSURE_NATIVE ? nullptr : c;
  };
  auto each_slot_of = [](const JitValue& v, auto&& f) {
    if (v.tag == TAG_OBJECT)
      for (auto& e : reinterpret_cast<JitObject*>(v.data)->slots) f(e.value);
  };
  auto each_held = [](JitValue& v, auto&& f, auto&& self) -> void {
    f(v);
    if (v.tag != TAG_OBJECT) return;
    auto* obj = reinterpret_cast<JitObject*>(v.data);
    auto* h = obj->handle_of();
    if (h && h->kind == JitHandle::Kind::Iter && obj->refcount == 1)
      _jit_handle_each_value(obj, [&](JitValue& w) { self(w, f, self); });
  };
  auto each_frame_slot = [&](auto&& f) {
    for (size_t i = 0; i < frames->size; i++)
      each_slot_of(frames->items[i],
                   [&](JitValue& v) { each_held(v, f, each_held); });
  };

  // The closures the fork reaches, those reaching a copied box themselves,
  // and the edges a move spreads along: a closure moves with one it
  // captures, and a dispatcher with its bodies, both ways.
  std::unordered_map<JitClosure*, std::vector<JitClosure*>> moves_with;
  std::unordered_set<JitClosure*> seen, moving;
  std::vector<JitClosure*> todo, moved;
  auto reach = [&](JitClosure* c) {
    if (c && seen.insert(c).second) todo.push_back(c);
  };
  auto move = [&](JitClosure* c) {
    if (moving.insert(c).second) moved.push_back(c);
  };
  // Whether `v` is a box of these frames, copied by now.
  auto is_copied_box = [&](const JitValue& v) {
    if (v.tag != TAG_OBJECT) return false;
    if (box_copy.contains(v.data)) return true;
    auto* box = reinterpret_cast<JitObject*>(v.data);
    if (!box->proto() || !classes.contains(box->built_by())) return false;
    JitValue copy{TAG_OBJECT,
                  reinterpret_cast<int64_t>(culebra_runtime_eff_copy(box))};
    box_copy.emplace(v.data, copy);
    each_slot_of(copy, [&](JitValue& held) { reach(closure_of(held)); });
    return true;
  };
  each_frame_slot([&](JitValue& v) {
    if (!is_copied_box(v)) reach(closure_of(v));
  });
  while (!todo.empty()) {
    JitClosure* c = todo.back();
    todo.pop_back();
    if (_jit_is_multifn_dispatcher(c)) {
      std::vector<void*> bodies;
      _jit_multifn_push_bodies(c, bodies);
      for (void* p : bodies) {
        auto* b = static_cast<JitClosure*>(p);
        moves_with[b].push_back(c);
        moves_with[c].push_back(b);
        reach(b);
      }
      continue;
    }
    for (size_t i = 0; i < c->n_captures; i++) {
      if (!c->captures[i]) continue;
      const JitValue& v = c->captures[i]->value;
      if (is_copied_box(v)) {
        move(c);
      } else if (JitClosure* d = closure_of(v)) {
        moves_with[d].push_back(c);
        reach(d);
      }
    }
  }
  for (size_t i = 0; i < moved.size(); i++)
    if (auto it = moves_with.find(moved[i]); it != moves_with.end())
      for (JitClosure* u : it->second) move(u);
  if (box_copy.empty()) return;

  // The copies, each held here (+1) until the fork holds it: the plain ones
  // first, which a dispatcher's copy takes as its bodies, then their cells,
  // which may hold either.
  struct Copies {
    std::unordered_map<JitClosure*, JitClosure*> closures;
    std::unordered_map<JitCell*, JitCell*> cells;
    ~Copies() {
      for (auto [c, n] : closures)
        culebra_runtime_value_release(TAG_FUNC, reinterpret_cast<int64_t>(n));
      for (auto [c, n] : cells) _culebra_cell_release(n);
    }
  } copies;
  for (JitClosure* c : moved)
    if (!_jit_is_multifn_dispatcher(c))
      copies.closures.emplace(
          c, culebra_runtime_closure_new(c->fn_ptr, c->n_captures, c->arity,
                                         c->flags, c->meta));
  for (JitClosure* c : moved)
    if (_jit_is_multifn_dispatcher(c)) {
      JitClosure* d = _jit_multifn_copy(c, copies.closures);
      copies.closures.emplace(c, d);
    }
  // What `v` is in the fork, or nothing when the fork shares it.
  auto in_fork = [&](const JitValue& v) -> std::optional<JitValue> {
    if (v.tag == TAG_OBJECT) {
      if (auto it = box_copy.find(v.data); it != box_copy.end())
        return it->second.v;
    } else if (v.tag == TAG_FUNC) {
      if (auto it = copies.closures.find(reinterpret_cast<JitClosure*>(v.data));
          it != copies.closures.end())
        return JitValue{TAG_FUNC, reinterpret_cast<int64_t>(it->second)};
    }
    return std::nullopt;
  };
  for (auto [c, n] : copies.closures) {
    if (_jit_is_multifn_dispatcher(c)) continue;
    for (size_t i = 0; i < c->n_captures; i++) {
      JitCell* cell = c->captures[i];
      if (!cell) continue;
      if (auto v = in_fork(cell->value)) {
        auto [it, fresh] = copies.cells.try_emplace(cell, nullptr);
        if (fresh) {
          culebra_runtime_value_retain(v->tag, v->data);
          it->second = culebra_runtime_cell_new(v->tag, v->data);
        }
        cell = it->second;
      }
      cell->refcount++;
      n->captures[i] = cell;
    }
  }
  auto to_fork = [&](JitValue& slot) {
    if (auto v = in_fork(slot)) {
      culebra_runtime_value_retain(v->tag, v->data);
      _jit_replace_value(slot, v->tag, v->data);
    }
  };
  each_frame_slot(to_fork);
  for (const auto& [_, box] : box_copy) each_slot_of(box.v, to_fork);
}

// Trampoline for a bound method value (the JIT twin of interp's
// _wrap_method_with_this). A method read as a VALUE — `let g = obj.m` — is
// wrapped in a closure whose captures are [receiver, method]. A value call
// (`g()`, a HOF, `__call__`) reaches every closure through its fn_ptr with
// `self` = Nil; this thunk substitutes the captured receiver so the method
// body sees the right `self`. It forwards args/arity unchanged, so it composes
// with every existing invoke path and with the callee's own arg handling.
inline void _jit_bound_method_thunk(JitValue* __ret,
    JitClosure* self, int8_t in_self_tag, int64_t in_self_data,
    int64_t n_args, JitValue* args) {
  // The binding is permanent: an incoming receiver (the wrapper attached to
  // another object and method-called) is IGNORED, but its +1 was transferred
  // to this callee — consume it. Held to scope exit, NOT released eagerly:
  // the incoming +1 may be the last ref to the object whose slot holds THIS
  // wrapper, and freeing it up front frees the capture cells mid-call
  // (ASan-confirmed UAF). NO_SELF/nil value calls make the release a no-op.
  JitOwnedVal in_self_guard(JitValue{in_self_tag, in_self_data});
  JitValue receiver = self->captures[0]->value;
  auto* method = reinterpret_cast<JitClosure*>(self->captures[1]->value.data);
  // The callee frame takes ownership of `self` on entry (a direct call retains
  // the receiver before passing it). Retain the captured receiver per call so
  // repeated invocations don't drain the wrapper's single held reference.
  // The callee consumes that +1 on EVERY exit — a compiled frame's self slot
  // releases on a normal return AND via its fn-level cleanup pad on a throw,
  // and a native one's entry holds self in RAII (_jit_native_entry) — so no throw
  // guard belongs here. (Same contract as _culebra_callable_adapter, where
  // an extra guard release was an ASan-confirmed use-after-free.)
  culebra_runtime_value_retain(receiver.tag, receiver.data);
  { *__ret = _jit_invoke(method, receiver, n_args, args); return; }
}

// See through bound-method wrappers to the underlying method for
// introspection-style checks (callback arity bounds, param metadata):
// the thunk's own fn_ptr carries no meta, the wrapped method's does —
// the interp's wrapper copies the underlying params the same way.
// Invocation is NOT unwrapped; calls go through the thunk so `self`
// stays bound.
inline JitClosure* _jit_unwrap_bound_method(JitClosure* cls) {
  while (cls->fn_ptr ==
         reinterpret_cast<void*>(&_jit_bound_method_thunk)) {
    cls = reinterpret_cast<JitClosure*>(cls->captures[1]->value.data);
  }
  return cls;
}

// Does this method never read the receiver a bound-method wrapper supplies?
// A wrapper does not (it binds its own); a plain function marked SELFLESS
// does not, nor does an overloaded one whose every body is (the dispatcher
// carries no flags, its bodies do). Unknown is no: methods and natives may.
inline bool _jit_method_ignores_receiver(JitClosure* method) {
  if (method->fn_ptr == reinterpret_cast<void*>(&_jit_bound_method_thunk))
    return true;
  if (const auto* rec = _jit_dispatcher_record(method)) {
    if (rec->methods.empty()) return false;
    for (const auto& e : rec->methods)
      if (!e.body || !(e.body->flags & JIT_CLOSURE_SELFLESS)) return false;
    return true;
  }
  return method->flags & JIT_CLOSURE_SELFLESS;
}

// The candidate's half of the UFCS gate (§10 step 2): is `cand` a Function
// whose first parameter accepts `recv`? The test is the one the callee's own
// entry check applies to that argument, so the gate declines exactly the
// calls that could only have failed there. It is asked of the signature the
// callable presents — a bound method's underlying method, a native's derived
// one. A multimethod takes the receiver when any overload does; which one
// runs stays the picker's business. A function with no leading positional
// parameter, or with no metadata at all, declares nothing the receiver could
// fail. Nothrow.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_ufcs_takes(
    int8_t cand_tag, int64_t cand_data, int8_t recv_tag, int64_t recv_data) {
  if (cand_tag != TAG_FUNC) return false;
  auto takes = [&](std::string_view type) {
    return _culebra_value_matches_type(recv_tag, recv_data, type);
  };
  auto* cls =
      _jit_unwrap_bound_method(reinterpret_cast<JitClosure*>(cand_data));
  if (const auto* rec = _jit_dispatcher_record(cls)) {
    // The lone overload — the plain `fn name` — asks no table, and its gate's
    // interned annotation answers without reading the text when it can.
    if (const auto* m = rec->mono) {
      if (!rec->mono_annotations.empty())
        if (const auto* a = rec->mono_annotations[0])
          return _culebra_annotation_admits(*a, recv_tag, recv_data);
      return m->param_types.empty() || takes(m->param_types[0]);
    }
    for (const auto& m : rec->methods)
      if (m.param_types.empty() || takes(m.param_types[0])) return true;
    return false;
  }
  const JitParamMeta* meta = _jit_presented_meta(cls);
  if (!meta || meta->n_params == 0 || !meta->type_names ||
      meta->first_kw_only_idx == 0 || meta->kwargs_rest_idx == 0)
    return true;
  return takes(meta->type_names[0]);
}

// Resolve a property read AS A VALUE (`obj.name`, not `obj.name(...)`). A
// function there — own slot or proto method alike — is bound to the receiver
// in a wrapper, so a later call sees the right receiver; a promoted body
// local stays raw and a getter runs (culebra_runtime_bind_method_value).
// Returns a +1-owned value in every case (retaining the view, or the
// receiver+method into the wrapper's cells); the caller releases the
// receiver separately.
// Invoke a getter body 0-arg with `self`=receiver, returning its +1-owned
// result. The receiver is only borrowed (_culebra_invoke_method0 mints the
// callee's own +1), so a throwing getter leaves the caller's ref intact.
// Shared by the bare-read and introspection-name paths.
inline JitValue _jit_invoke_getter(JitClosure* method,
                                              int8_t recv_tag,
                                              int64_t recv_data) {
  return _culebra_invoke_method0(method, {recv_tag, recv_data});
}

// Build the [receiver, method] bound wrapper (shared by property value
// reads and the `fn` handle). Portable: a message copies the receiver and
// the method as it copies any closure's captures, and refuses the wrapper
// when either cannot cross. Not when the receiver is a namespace, which is
// the Runtime's own rather than a value: a standard library function read
// off one stays behind, the ones written in culebra as the native ones do.
// Returns a +1-owned TAG_FUNC value.
inline JitValue _jit_make_bound_method(int8_t recv_tag,
                                                  int64_t recv_data,
                                                  JitClosure* method) {
  const bool on_namespace =
      recv_tag == TAG_OBJECT &&
      reinterpret_cast<JitObject*>(recv_data)->is_namespace;
  auto* bound = culebra_runtime_closure_new(
      reinterpret_cast<void*>(&_jit_bound_method_thunk), 2, method->arity,
      on_namespace ? JIT_CLOSURE_NATIVE
                   : JIT_CLOSURE_NATIVE | JIT_CLOSURE_PORTABLE,
      /*meta=*/nullptr);
  culebra_runtime_value_retain(recv_tag, recv_data);
  bound->captures[0] = culebra_runtime_cell_new(recv_tag, recv_data);
  JitValue mval{TAG_FUNC, reinterpret_cast<int64_t>(method)};
  culebra_runtime_value_retain(mval.tag, mval.data);
  bound->captures[1] = culebra_runtime_cell_new(mval.tag, mval.data);
  return {TAG_FUNC, reinterpret_cast<int64_t>(bound)};
}

// The receiver a method call hands over — or none, when the callee is a
// promoted body local. A lowering's state object carries its body's locals as
// own slots, so `f()` in that body arrives here as `self.f()`; it is a bare
// call and must not acquire a receiver on the way in, exactly as the value
// read of the same slot does not acquire one (bind_method_value). Consumes the
// +1 the call site was going to pass on. Twin of the interp's eval_property
// branch, which reaches both spellings through one condition.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_call_receiver(
    int8_t recv_tag, int64_t recv_data, const char* key) {
  if (recv_tag == TAG_OBJECT) {
    auto* recv = reinterpret_cast<JitObject*>(recv_data);
    if (recv->proto() && recv->proto()->is_lowered_state &&
        recv->has_own(JitKeyName::source(key))) {
      _culebra_value_release_impl(recv_tag, recv_data);
      return {TAG_NO_SELF, 0};
    }
  }
  return {recv_tag, recv_data};
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_bind_method_value(
    int8_t recv_tag, int64_t recv_data, int8_t view_tag, int64_t view_data,
    const char* key) {
  if (view_tag == TAG_FUNC && recv_tag == TAG_OBJECT) {
    auto* method = reinterpret_cast<JitClosure*>(view_data);
    // A promoted local's or a box's slot is storage, not a method — hand the raw function
    // back unbound (culebra::is_lowered_state_class). Own slots only: the
    // state class's own methods live on the proto and bind as usual. Twin of
    // the interp's eval_property branch.
    auto* recv = reinterpret_cast<JitObject*>(recv_data);
    if (recv->proto() && recv->proto()->is_lowered_state &&
        recv->has_own(JitKeyName::source(key))) {
      culebra_runtime_value_retain(view_tag, view_data);
      return {view_tag, view_data};
    }
    // A getter read as a value auto-invokes 0-arg with `self`=receiver
    // (interp's eval_property getter branch). Reached only on the bare-read
    // path; `obj.name()` compiles as a method call and never lands here, so
    // both spellings yield the same value. `view` is borrowed here (the
    // caller releases the receiver separately), so nothing to release.
    // Only a class getter's own closure carries the flag; own-slot lambdas
    // and the dispatcher that replaces overloaded arms never do.
    if (method->flags & JIT_CLOSURE_GETTER) {
      return _jit_invoke_getter(method, recv_tag, recv_data);
    }
    // Bind `self`=receiver for EVERY function-valued property read — own
    // slot, proto method, static, ctor alike. The interp's
    // _wrap_method_with_this wraps them all, a fresh wrapper per read
    // (so `o.f == o.f` is false there, and now here).
    return _jit_make_bound_method(recv_tag, recv_data, method);
  }
  culebra_runtime_value_retain(view_tag, view_data);
  return {view_tag, view_data};
}

// `obj.name` read as a value where no inline cache answers: the lookup,
// which fills `ic`, then the binding a Function read off an Object gets.
// PropVal's slow arm, in the executor and in the JIT
// (JIT::emit_property_value). A fresh +1; the receiver stays borrowed.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_prop_value(
    int8_t recv_tag, int64_t recv_data, const char* key, JitPropIC* ic,
    int64_t line, int64_t col) {
  JitValue view = culebra_runtime_prop_get(recv_tag, recv_data, key, ic, line,
                                           col, /*own_receiver=*/false,
                                           /*as_callee=*/false);
  if (view.tag == TAG_FUNC && recv_tag == TAG_OBJECT)
    culebra_runtime_set_op_pos(line, col);  // a getter's entry site
  return culebra_runtime_bind_method_value(
      recv_tag, recv_data, static_cast<int8_t>(view.tag), view.data, key);
}

// Value-read of the `fn` recursion handle (see compile_identifier). With a
// receiver the call delivered (the ABI slot, never a lexical fallback a
// SelfMerge supplied), the handle is the bound wrapper
// — interp parity: a method call's `fn` IS the wrapper, so recursion and
// escapees keep the original receiver, and a later dynamic receiver does
// NOT override it (the thunk ignores the incoming self). Cached per frame
// in `*cache` (an owned slot: reads compare equal, the frame exit releases
// the single +1). Without a receiver the raw closure is returned — a plain
// call's `fn` stays the raw, still-Sendable function.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_fn_handle(
    int8_t self_tag, int64_t self_data, JitClosure* cls, JitValue* cache) {
  if (self_tag == TAG_NO_SELF) {
    JitValue raw{TAG_FUNC, reinterpret_cast<int64_t>(cls)};
    culebra_runtime_value_retain(raw.tag, raw.data);
    return raw;
  }
  if (cache->tag != TAG_FUNC) {
    *cache = _jit_make_bound_method(self_tag, self_data, cls);
  }
  culebra_runtime_value_retain(cache->tag, cache->data);
  return *cache;
}

// Frame-prologue lexical merge for `self` (see compile_fn_common): a function
// written inside a method keeps that method's receiver, the captured
// enclosing frame's self cell, wherever it is kept and however it is called
// (docs/language.md §10, JavaScript's arrow functions); only one with no
// enclosing receiver takes the one a call supplies. `receiver_first` is an
// object-literal property's function, that object's method: the receiver it
// is called on wins, and the enclosing `self` is its fallback. The result is
// a +1 of its own either way — the ABI slot keeps the receiver the call
// delivered (Chunk::self_slot). NO_SELF in both means the frame keeps the
// sentinel and a read raises the interp's NameError via the read guard.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_self_merge(
    int8_t self_tag, int64_t self_data, JitCell* lex_cell,
    int8_t receiver_first) {
  bool use_receiver = receiver_first ? self_tag != TAG_NO_SELF
                                     : lex_cell->value.tag == TAG_NO_SELF;
  JitValue v = use_receiver ? JitValue{self_tag, self_data} : lex_cell->value;
  culebra_runtime_value_retain(v.tag, v.data);
  return v;
}

// A `**` operand must be an Object keyed only by Strings, with entries of its
// own: the TypeError message for one that is not, or "". Every keyword binder
// checks this before reading an operand's entries (a handle has none of its
// own; a Shared view is splatted as `**{...view}`).
inline std::string _jit_splat_operand_error(JitValue sv) {
  if (sv.tag != TAG_OBJECT)
    return culebra::format("**: splat operand must be Object, got {}",
                           _culebra_tag_name(sv.tag));
  auto* obj = reinterpret_cast<JitObject*>(sv.data);
  if (_jit_is_handle(obj))
    return "**: cannot splat " + _jit_handle_what(obj);
  if (obj->non_string_props && !obj->non_string_props->empty())
    return "**: splat key must be String";
  return {};
}

// The positional count a call passes the resolver for `f(a, *xs)`: its one
// positional is an Array of them all, gathered at the call site, which the
// resolver spreads before anything else looks at the call.
inline constexpr int64_t kJitSpreadPositionals = -1;

// Runtime kwarg resolver: routes a call carrying keyword arguments
// and/or dynamic `**splat` operands against the parameter names the
// closure's own JitParamMeta carries. Mirrors the interp's
// `bind_call_args` algorithm — splats merge first (later wins),
// explicit kwargs layer on top. Missing defaulted slots get the
// `TAG_UNFILLED` sentinel; the callee prologue's existing default
// branch picks them up. The slab also carries any overflow positional
// args past the formal arity so `__ARGS__` continues to work.
//
// Refcount contract: caller transfers +1 on each positional, kwargs
// value, and splat Object. All transferred values either flow into
// the dispatched call (consumed by the callee frame) or are released
// here on the throw paths.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_call_with_kwargs(
    JitClosure* cls, int8_t self_val_tag, int64_t self_val_data,
    int64_t n_pos, JitValue* positional,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs,
    int64_t line, int64_t col) {
  JitValue self_val{self_val_tag, self_val_data};
  auto release_owned = [&](size_t skip_pos = 0) {
    // Drop every +1 the caller transferred to us that hasn't already
    // been consumed downstream. `skip_pos` lets us skip positionals
    // that have already been moved into a slab cell about to be
    // handed to the callee.
    for (int64_t i = static_cast<int64_t>(skip_pos); i < n_pos; i++) {
      _culebra_value_release_impl(positional[i].tag, positional[i].data);
    }
    for (int64_t i = 0; i < n_kw; i++) {
      _culebra_value_release_impl(kw_vals[i].tag, kw_vals[i].data);
    }
    for (int64_t i = 0; i < n_splat; i++) {
      _culebra_value_release_impl(splat_objs[i].tag, splat_objs[i].data);
    }
    // callee-cleans-on-direct-binding-error: `self` is passed +1 (the callee
    // frame consumes it on the normal hand-off at the tail). Every throw here
    // aborts before that hand-off, so the receiver would strand (a method
    // receiver on `obj.m(bad: 1)`). release_owned runs only on the throw /
    // dispatch-failure paths — never before a hand-off — so this is safe.
    _culebra_value_release_impl(self_val.tag, self_val.data);
  };

  // `f(a, *xs)`: spread the gathered Array into the slab every path below
  // reads. The slab is heap the conservative collector does not scan, so the
  // Array stays held until the call returns, keeping each element reachable
  // through it; nothing else holds that Array, so nothing can empty it.
  if (n_pos == kJitSpreadPositionals) {
    JitOwnedVal held(positional[0]);
    auto* arr = reinterpret_cast<JitArray*>(positional[0].data);
    std::vector<JitValue> spread(arr->items, arr->items + arr->size);
    for (const auto& v : spread) culebra_runtime_value_retain(v.tag, v.data);
    return culebra_runtime_call_with_kwargs(
        cls, self_val_tag, self_val_data, static_cast<int64_t>(spread.size()),
        spread.data(), n_kw, kw_keys, kw_vals, n_splat, splat_objs, line, col);
  }

  // A bound method value (`obj.m` read as a value) wraps [receiver, method];
  // its trampoline fn_ptr carries no JitParamMeta, so recurse into the
  // underlying method with `self` = the captured receiver (retained, since the
  // callee frame consumes `self` — same as the positional trampoline). Without
  // this a kwarg call `g(x: 1)` would wrongly hit the "no keyword arguments"
  // reject on the wrapper's null meta.
  if (cls->fn_ptr == reinterpret_cast<void*>(&_jit_bound_method_thunk)) {
    JitValue receiver = cls->captures[0]->value;
    auto* method = reinterpret_cast<JitClosure*>(cls->captures[1]->value.data);
    culebra_runtime_value_retain(receiver.tag, receiver.data);
    return culebra_runtime_call_with_kwargs(
        method, static_cast<int8_t>(receiver.tag), receiver.data, n_pos,
        positional, n_kw, kw_keys, kw_vals, n_splat, splat_objs, line, col);
  }

  // stdlib namespace methods route through the hook FIRST: the resolver owns
  // its whole error order (positional overflow, then the splat-first binding
  // user fns get below), so the splat validation below must not pre-empt it.
  // An ns method takes no `self`, so once the hook takes the call the receiver
  // it was read from is dropped here, on return and throw alike.
  if (_jit_ns_kwarg_hook) {
    JitOwnedVal receiver(self_val);
    JitValue out;
    if (_jit_ns_kwarg_hook(cls, n_pos, positional, n_kw, kw_keys, kw_vals,
                           n_splat, splat_objs, line, col, &out)) {
      return out;
    }
    receiver.consume();  // not an ns method: the paths below hand it on
  }

  // Validate `**` splat operands up front — before the multifn dispatcher
  // branch / meta lookup (but after the ns hook, see above). A non-Object or
  // non-String-keyed operand must raise the interp's TypeError ("**: splat
  // operand must be Object" / "**: splat key must be String"), not be silently
  // skipped while building the dispatcher's kwarg key set and then surface as a
  // DispatchError.
  for (int64_t i = 0; i < n_splat; i++) {
    if (auto err = _jit_splat_operand_error(splat_objs[i]); !err.empty()) {
      release_owned();
      throw culebra::CulebraError("TypeError", err, line, col);
    }
  }

  // Multifn dispatchers route through here too: their fn_ptr has no
  // JitParamMeta (kwargs flow on top of the existing positional pick,
  // Julia kwsorter style). Pick on positional types, then recurse
  // into the picked method — which is a regular user fn, never a
  // dispatcher, so the recursion bottoms out in the meta-lookup
  // branch below.
  if (cls->fn_ptr == reinterpret_cast<void*>(&_jit_multifn_dispatcher_thunk)) {
    // Keyword names (explicit + `**` splat) so dispatch can let a kwarg cover
    // a required param. Mirrors interp's __KWARGS__ key set.
    std::vector<std::string_view> kwarg_keys;
    for (int64_t i = 0; i < n_kw; i++) kwarg_keys.push_back(kw_keys[i]);
    for (int64_t i = 0; i < n_splat; i++) {
      // Operands were validated as Objects at function entry.
      auto* obj = reinterpret_cast<JitObject*>(splat_objs[i].data);
      // `prop_name` views stable storage -- the interned shape names, or
      // the object's own dictionary index -- so the view outlives this
      // vector. Building a `std::string` here would dangle instead.
      if (obj->shape)
        for (size_t j = 0; j < obj->prop_size(); j++)
          kwarg_keys.push_back(obj->prop_name(j));
    }
    auto picked = _jit_multifn_resolve(
        cls, positional, n_pos, line, col, release_owned, kwarg_keys);
    return culebra_runtime_call_with_kwargs(
        picked, static_cast<int8_t>(self_val.tag), self_val.data, n_pos,
        positional, n_kw, kw_keys, kw_vals,
        n_splat, splat_objs, line, col);
  }

  const JitParamMeta* meta = cls->meta;
  if (!meta) {
    // No parameter metadata means the closure's parameters live behind its
    // own prologue or trampoline (a native builtin wrapper). With keyword
    // content present that is a real error: nothing here can bind a name.
    // Without any (a 0-kwarg call routed through this entry, e.g.
    // get_or_put's lazy-init thunk), there is no binder work at all — hand
    // the positional slab straight to the closure like an ordinary call
    // site, publishing the call site first so the callee's own arity and
    // recursion guards report there (where the interp anchors these too).
    // The hand-off contract is the same as the meta path's tail below.
    if (n_kw == 0 && n_splat == 0) {
      culebra_runtime_set_call_site(line, col);
      return _jit_invoke(cls, self_val, n_pos, positional);
    }
    release_owned();
    throw culebra::CulebraError("TypeError",
        "function does not accept keyword arguments", line, col);
  }

  // Merge each splat Object's String-keyed entries into a single
  // name → JitValue map. Operands were already validated (Object +
  // String keys) at function entry, so no re-check here.
  culebra::MergedKwargs<JitValue> merged;
  // The upper bound is known before either loop, and `set` only ever appends,
  // so one allocation instead of the 1→2→4 doubling chain on the path this
  // function exists to make cheap.
  size_t n_merged = static_cast<size_t>(n_kw);
  for (int64_t i = 0; i < n_splat; i++) {
    auto* obj = reinterpret_cast<JitObject*>(splat_objs[i].data);
    if (obj->shape) n_merged += obj->prop_size();
  }
  merged.items.reserve(n_merged);
  for (int64_t i = 0; i < n_splat; i++) {
    auto* obj = reinterpret_cast<JitObject*>(splat_objs[i].data);
    if (!obj->shape) continue;
    for (size_t k = 0; k < obj->prop_size(); k++) {
      // Retain each value so the merged map owns +1; the matching
      // release lands either on the slab transfer or in the catch
      // paths below.
      auto& sv_entry = obj->slots[k].value;
      culebra_runtime_value_retain(sv_entry.tag, sv_entry.data);
      auto it = merged.find(obj->prop_name(k));
      if (it != merged.end())
        _culebra_value_release_impl(it->second.tag, it->second.data);
      merged.set(obj->prop_name(k), sv_entry);
    }
  }

  // Layer explicit kwargs on top (overwriting any splat-contributed
  // binding for the same key; duplicate among explicit names was
  // already rejected at the IR scan).
  for (int64_t i = 0; i < n_kw; i++) {
    auto it = merged.find(kw_keys[i]);
    if (it != merged.end())
      _culebra_value_release_impl(it->second.tag, it->second.data);
    merged.set(kw_keys[i], kw_vals[i]);
  }

  // Build resolved slab: one entry per formal param, plus extras.
  // Required slots must be filled by positional or merged kwargs.
  size_t arity = meta->n_params;
  // Positionals only reach the regular parameters: a keyword-only slot and
  // the `**rest` catch-all are named-only, so anything past the last regular
  // one is an overflow argument.
  size_t regular_end = arity;
  if (meta->first_kw_only_idx >= 0)
    regular_end = static_cast<size_t>(meta->first_kw_only_idx);
  else if (meta->kwargs_rest_idx >= 0)
    regular_end = static_cast<size_t>(meta->kwargs_rest_idx);
  size_t n_extras = (n_pos > static_cast<int64_t>(regular_end))
                        ? static_cast<size_t>(n_pos) - regular_end
                        : 0;
  // The resolved slab and its filled marks. Deliberately NOT on this frame's
  // stack, however tempting the two allocations are: the slab's entries are
  // transferred to the callee, and the bytes stay on this frame for the whole
  // of its run. The collector's stack scan is conservative, so a transferred
  // value the callee then frees leaves an address here that names a slot the
  // slab hands to the next object -- and the scan walks it half-built.
  // tools/bench/vm_cases/kwargs.cul crashes on Linux under GC_STRESS within
  // seconds of the stack form; macOS never showed it.
  size_t slab_n = arity + n_extras;
  std::vector<JitValue> slab(slab_n, JitValue{TAG_NIL, 0});
  std::vector<uint8_t> filled(arity, 0);

  for (size_t i = 0; i < regular_end && i < static_cast<size_t>(n_pos); i++) {
    auto it = merged.find(meta->names[i]);
    if (it != merged.end()) {
      _culebra_value_release_impl(it->second.tag, it->second.data);
      merged.erase(it);
      // Release everything we still own and the splat refs we already
      // dropped via release_owned were not in scope yet.
      for (size_t k = 0; k < i; k++) {
        _culebra_value_release_impl(slab[k].tag, slab[k].data);
      }
      for (size_t k = i; k < static_cast<size_t>(n_pos); k++) {
        _culebra_value_release_impl(positional[k].tag, positional[k].data);
      }
      for (auto& [_, v] : merged) {
        _culebra_value_release_impl(v.tag, v.data);
      }
      for (int64_t k = 0; k < n_splat; k++) {
        _culebra_value_release_impl(splat_objs[k].tag, splat_objs[k].data);
      }
      _culebra_value_release_impl(self_val.tag, self_val.data);
      throw culebra::CulebraError("TypeError",
          culebra::positional_kw_conflict_message(meta->names[i]), line, col);
    }
    slab[i] = positional[i];
    filled[i] = true;
  }

  for (size_t i = std::min(static_cast<size_t>(n_pos), regular_end);
       i < arity; i++) {
    if (static_cast<int64_t>(i) == meta->kwargs_rest_idx) continue;
    auto it = merged.find(meta->names[i]);
    if (it != merged.end()) {
      slab[i] = it->second;
      filled[i] = true;
      merged.erase(it);
    }
  }

  // Validate required slots are filled *before* rejecting leftover kwargs,
  // mirroring the interp binder's order: it walks formal params in
  // declaration order (raising "missing required argument" as it hits an
  // unfilled required slot) and only treats still-unconsumed kwargs as
  // "unknown" afterwards. So `f(bad: 1)` on `fn f(x)` is a missing-x
  // ArityError, not an unknown-bad TypeError. Defaulted slots get
  // TAG_UNFILLED so the callee prologue takes the default branch. The
  // `**rest` slot is always satisfied (filled below, even if empty), so
  // skip it here.
  for (size_t i = 0; i < arity; i++) {
    if (filled[i]) continue;
    if (static_cast<int64_t>(i) == meta->kwargs_rest_idx) continue;
    bool defaulted =
        meta->has_default_bits[i / 8] & (1u << (i % 8));
    if (!defaulted) {
      auto missing = meta->names[i];
      for (size_t k = 0; k < arity; k++) {
        if (filled[k]) _culebra_value_release_impl(slab[k].tag,
                                                    slab[k].data);
      }
      // Leftover kwargs are still owned here (the unknown-keyword check
      // below has not run yet); release them on this early-exit path.
      for (auto& [_, v] : merged) {
        _culebra_value_release_impl(v.tag, v.data);
      }
      for (int64_t k = 0; k < n_splat; k++) {
        _culebra_value_release_impl(splat_objs[k].tag, splat_objs[k].data);
      }
      _culebra_value_release_impl(self_val.tag, self_val.data);
      throw culebra::CulebraError("ArityError",
          culebra::missing_required_arg_message(missing), line, col);
    }
    slab[i] = {TAG_UNFILLED, 0};
  }

  // Leftover kwargs flow into a `**rest` slot if declared, otherwise
  // they are unknown to this function. The rest slot is always
  // populated (even with an empty Object) so the callee always sees
  // a bound variable.
  if (meta->kwargs_rest_idx >= 0) {
    auto* rest_obj = culebra_runtime_object_new();
    for (auto& [k, v] : merged) {
      _jit_object_set_keyed(rest_obj, k, /*mut=*/false, v.tag, v.data, line,
                            col);
    }
    merged.clear();
    // TAG_KWREST, not TAG_OBJECT: the callee prologue reads this slot to tell
    // a resolved slab from a plain positional call, where the same index
    // carries an overflow argument instead.
    slab[meta->kwargs_rest_idx] = {TAG_KWREST,
                                    reinterpret_cast<int64_t>(rest_obj)};
    filled[meta->kwargs_rest_idx] = true;
  } else if (!merged.empty()) {
    auto bad_name = std::string(culebra::canonical_unknown_kwarg(merged));
    for (auto& [_, v] : merged) {
      _culebra_value_release_impl(v.tag, v.data);
    }
    for (size_t i = 0; i < slab_n; i++) {
      if (i < arity && !filled[i]) continue;
      _culebra_value_release_impl(slab[i].tag, slab[i].data);
    }
    for (int64_t i = 0; i < n_splat; i++) {
      _culebra_value_release_impl(splat_objs[i].tag, splat_objs[i].data);
    }
    _culebra_value_release_impl(self_val.tag, self_val.data);
    throw culebra::CulebraError("TypeError",
        culebra::unknown_kwarg_message(bad_name), line, col);
  }

  // Extras past the last regular parameter flow into `__ARGS__`, which the
  // callee reads from the slab's tail — past the arity, so the named-only
  // slots in between keep their bindings.
  for (size_t i = 0; i < n_extras; i++) {
    slab[arity + i] = positional[regular_end + i];
  }

  // Splat Objects are no longer needed: their values were retained on
  // entry to merged and either consumed into the slab or released
  // above. Drop our +1 to each Object itself.
  for (int64_t i = 0; i < n_splat; i++) {
    _culebra_value_release_impl(splat_objs[i].tag, splat_objs[i].data);
  }

  return _jit_invoke(cls, self_val, static_cast<int64_t>(slab_n),
                     slab.data());
}

// The call above for a callee held at +1 (a probed `__call__`, which nothing
// else holds for the call): released when the call ends, throw included.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_call_with_kwargs_held(
    JitClosure* cls, int8_t self_val_tag, int64_t self_val_data,
    int64_t n_pos, JitValue* positional, int64_t n_kw,
    const char* const* kw_keys, JitValue* kw_vals, int64_t n_splat,
    JitValue* splat_objs, int64_t line, int64_t col) {
  auto held = JitHeldMethod::adopt(cls);
  return culebra_runtime_call_with_kwargs(cls, self_val_tag, self_val_data,
                                          n_pos, positional, n_kw, kw_keys,
                                          kw_vals, n_splat, splat_objs, line,
                                          col);
}

}  // extern "C" (block continues in rt_iter.inc.h)

