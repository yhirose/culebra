#pragma once

// JIT value model: Shape / JitValue / JitArray / JitTensor / JitObject /
// JitCell / JitClosure / JitSet, hash & equality functors, the cycle
// collector callbacks and the backstop-GC heap glue.
//
// Runtime-layer fragment of rt.h, split out for readability. These
// fragments rely on rt.h's #include block and are included by rt.h in a
// fixed sequence (see rt.h); they are not standalone headers.

// string.inc.h; declared here for TypeAnnotation's interned name.
inline const char* _intern_str(std::string_view s);

// A set of JitValue tags, one bit per tag: every tag a type name can take
// (TAG_NIL through TAG_STRINGVIEW, below) is under 16. _culebra_type_tags
// says which set a built-in type's name takes.
using CulebraTagSet = uint16_t;

constexpr CulebraTagSet _culebra_tag_bit(int8_t tag) {
  return static_cast<CulebraTagSet>(1u << tag);
}

constexpr bool _culebra_tag_set_has(CulebraTagSet set, int8_t tag) {
  return tag >= 0 && tag < 16 && ((set >> tag) & 1u) != 0;
}

// An Object key's name with its length, since a String key may hold a NUL.
// Never made from a bare `const char*`, whose strlen stops at one; a name
// codegen spelled (no NUL reaches it) comes in through `source`, or through
// `source_unmeasured` where only an error may read it (a copy measures again).
class JitKeyName {
 public:
  constexpr JitKeyName(std::string_view s) : p_(s.data()), n_(s.size()) {}
  JitKeyName(const std::string& s) : p_(s.data()), n_(s.size()) {}
  template <size_t N>
  constexpr JitKeyName(const char (&literal)[N]) : p_(literal), n_(N - 1) {}
  template <class P>
    requires std::is_pointer_v<P>
  JitKeyName(P) = delete;
  static JitKeyName source(const char* name) {
    return JitKeyName(std::string_view(name));
  }
  static JitKeyName source_unmeasured(const char* name) {
    JitKeyName k(std::string_view{});
    k.p_ = name;
    k.n_ = kUnmeasured;
    return k;
  }
  std::string_view view() const {
    if (n_ == kUnmeasured) n_ = std::char_traits<char>::length(p_);
    return {p_, n_};
  }
  operator std::string_view() const { return view(); }
  // The bit of the name's first character in a 32-bit set of initials: a
  // letter's is its own (either case), and no measuring is needed for it.
  uint32_t initial_bit() const {
    return n_ == 0 ? 0 : uint32_t{1} << (static_cast<unsigned char>(*p_) & 31);
  }

 private:
  static constexpr size_t kUnmeasured = static_cast<size_t>(-1);
  const char* p_;
  mutable size_t n_;
};

namespace culebra {

// Object property layout description, V8/SpiderMonkey "hidden class"
// style. Each Shape is interned in the process-wide ShapeRegistry;
// JitObjects with the same property set share the same Shape* and a
// fixed-offset slots array, replacing the per-instance hash/vector
// of (name, value) pairs. This is what brings "Python __slots__"
// semantics to plain Culebra Objects (and class instances, since
// `class` desugars to Object).
//
// What a Shape describes is immutable. Adding a property to an Object
// transitions it to a new Shape via `transition_add`; the source Shape keeps
// the transition (`children`) so identical (source, name) pairs always
// resolve to the same target Shape. Property reads use a linear scan over
// `names` to translate name -> slot index — for the typical 5–15
// property count seen in this codebase a flat scan beats both
// std::map (tree pointer chasing) and unordered_map (hash + bucket)
// on cache traffic. The slow path is hit only on inline-cache miss.
//
// That argument holds for objects whose keys come from source. It does
// not hold for an Object used as a dictionary, whose keys come from data:
// there the shape tree is quadratic in both directions, and such an object
// flips to a per-object hash index instead (see `DictIndex` below).
// An annotation, interned (ShapeRegistry::intern_annotation), so the pointer
// is its identity: the text a Named slot's write, an annotated parameter's
// entry check and a lone overload's gate are checked against, and what
// settles the common value without parsing that text again. Each alternative
// that names one type (a `T?` its `T` and Nil, Generic args aside) adds a
// built-in type's tags, which its own values carry, or a class or enum name,
// interned as a class meta's names are (_intern_str), so an instance answers
// to it exactly when one of its meta's names is that pointer. The rest — a
// trait, an error kind, `Enum.Variant`, a callable instance under `Function`
// — the text decides (_culebra_annotation_decides).
struct TypeAnnotation {
  std::string text;
  CulebraTagSet tags = 0;          // the built-in types' tags it names
  std::vector<const char*> names;  // the class and enum names it names
  bool any = false;                // the whole text is `Any` (or empty)
  // Only `tags` can admit a value: every alternative is a built-in type
  // whose tags are its whole answer, so a value outside them is refused.
  bool exact = false;
  // Whether an annotation refuses anything: not `Any` (an unbounded
  // Generic's lowered `T` included), and not left unwritten.
  static constexpr bool checks_anything(std::string_view t) {
    return !t.empty() && t != "Any";
  }
};

// Whether a lone overload's shortcut needs a gate: some parameter's annotation
// refuses something. The dispatcher (_jit_multifn_refresh_mono) and the
// compiler's resolved sites (Compiler::mono_reach) ask this one question.
inline bool mono_needs_gate(const std::vector<std::string>& param_types) {
  return std::ranges::any_of(param_types, [](const std::string& t) {
    return TypeAnnotation::checks_anything(t);
  });
}

struct Shape {
  std::vector<std::string> names;          // insertion order
  // The declared type of each slot, parallel to `names`. A class's fields
  // carry their annotation here (culebra::FieldType); every other slot is
  // `Any`. Shapes are interned by the pair, so a slot's declared type is
  // settled by the Shape a site guards on — which is what lets a write check
  // it with one compare and a read of a known class trust it outright.
  std::vector<uint8_t> types;
  // For a slot declared FieldType::Named, its annotation; null for every
  // other slot. Parallel to `types`.
  std::vector<const TypeAnnotation*> annotations;
  // The Shapes one property past this one, found by that property's name
  // and declared type (the last of each a child has): adding the same name
  // with a different declared type is a different Shape. Every isolate reads
  // these, so a lookup takes no lock: it probes the slots as they stand, and
  // the one writer (ShapeRegistry, under its lock) stores a child once it is
  // whole. A table that fills gives way to one twice the size and is kept,
  // since a reader may still be in it.
  struct Children {
    explicit Children(size_t n)
        : mask(n - 1), slots(new std::atomic<Shape*>[n]()) {}
    void place(Shape* child) {
      size_t at = slot_of(child->names.back(), child->types.back(),
                          child->annotations.back()) &
                  mask;
      while (slots[at].load(std::memory_order_relaxed)) at = (at + 1) & mask;
      slots[at].store(child, std::memory_order_release);
      count++;
    }
    size_t mask;
    size_t count = 0;  // the writer's
    std::unique_ptr<std::atomic<Shape*>[]> slots;
  };
  std::atomic<Children*> children{nullptr};
  std::vector<std::unique_ptr<Children>> child_tables;  // the last is current

  static size_t slot_of(std::string_view name, uint8_t type,
                        const TypeAnnotation* annotation) {
    return std::hash<std::string_view>{}(name) + type +
           std::hash<const TypeAnnotation*>{}(annotation);
  }
  // The child that adds `name` declared `type` (with `annotation` when it is
  // Named), or null when there is none yet (or none this reader can see yet:
  // the writer looks again).
  Shape* child(std::string_view name, FieldType type,
               const TypeAnnotation* annotation) const {
    auto* table = children.load(std::memory_order_acquire);
    if (!table) return nullptr;
    auto t = static_cast<uint8_t>(type);
    for (size_t at = slot_of(name, t, annotation) & table->mask;;
         at = (at + 1) & table->mask) {
      Shape* s = table->slots[at].load(std::memory_order_acquire);
      if (!s) return nullptr;
      if (s->types.back() == t && s->annotations.back() == annotation &&
          s->names.back() == name)
        return s;
    }
  }
  // Writer only: `child` joins the children, at most half the slots taken.
  void adopt(Shape* child) {
    auto* table = children.load(std::memory_order_relaxed);
    if (table && (table->count + 1) * 2 <= table->mask + 1) {
      table->place(child);
      return;
    }
    auto wider = std::make_unique<Children>(table ? 2 * (table->mask + 1) : 2);
    if (table) {
      for (size_t at = 0; at <= table->mask; at++)
        if (auto* s = table->slots[at].load(std::memory_order_relaxed))
          wider->place(s);
    }
    wider->place(child);
    children.store(wider.get(), std::memory_order_release);
    child_tables.push_back(std::move(wider));
  }
  // Whether any name is one the runtime dispatches specially (a `__x__`
  // dunder, or the `hash`/`cmp`/`eq`/`iter` protocol names): the one question a
  // special-method lookup has to ask of an instance's own slots before it
  // may trust its class's table (see _lookup_special). Fixed once per Shape.
  bool any_special = false;
  // The root this shape's tree grows from (null on a root itself), so a
  // rebuild after a removal stays on the object's own tree.
  Shape* root = nullptr;
  Shape* tree_root() { return root ? root : this; }
  // The Shape this one adds its last property to (null on a root): what lets
  // a cache that records a transition's target check it against the shape it
  // starts from, with no second word to tear from the first.
  Shape* parent = nullptr;
  // Whether this Shape is `from` (null meaning the plain root) plus `n` more
  // properties.
  bool extends(const Shape* from, size_t n) const;

  static bool is_special_name(std::string_view name) {
    return (name.size() > 4 && name.substr(0, 2) == "__" &&
            name.substr(name.size() - 2) == "__") ||
           name == "hash" || name == "cmp" || name == "eq" || name == "iter";
  }

  bool has(std::string_view name) const {
    return offset(name) != static_cast<size_t>(-1);
  }
  // The declared type of slot `i` (Any when the shape predates types, which
  // every non-class shape does).
  FieldType type_at(size_t i) const {
    return i < types.size() ? static_cast<FieldType>(types[i])
                            : FieldType::Any;
  }
  // Slot `i`'s annotation when it is declared Named, else null.
  const TypeAnnotation* annotation_at(size_t i) const {
    return i < annotations.size() ? annotations[i] : nullptr;
  }
  // Position of `name` in `slots`, or static_cast<size_t>(-1) if absent.
  size_t offset(std::string_view name) const {
    for (size_t i = 0; i < names.size(); i++) {
      if (names[i] == name) return i;
    }
    return static_cast<size_t>(-1);
  }
};

// Process-wide intern table. Shapes live for the full program;
// the set is bounded by the number of distinct property-name sets
// the program ever uses (typically tiny — every class instance
// shares one shape, every {a, b, c} object literal shares one).
//
// Deliberately process-global, NOT a per-Runtime substate: a Shape is
// immutable structural metadata (names + transition tree), the same
// "shared immutable code" category as the JIT-compiled functions. The
// property inline caches embedded in that shared code cache `Shape*`
// values, so isolates running the same code on different threads MUST
// observe the same Shape pointers — a per-Runtime registry would let one
// isolate cache a Shape that dies with another isolate's heap (a real
// heap-use-after-free across worker threads). The mutable Object heap is
// what's isolated; the shape tree is shared. `transition_add` is the only
// mutator: a transition that exists is found without a lock, and making one
// is locked so concurrent isolates intern the same Shape.
struct ShapeRegistry {
  static ShapeRegistry& instance() {
    static ShapeRegistry inst;
    return inst;
  }
  Shape* root() { return root_.get(); }
  // The root of every view's tree (_jit_view_new), which no plain Object
  // reaches: no inline cache an Object primed matches a view.
  Shape* view_root() { return view_root_.get(); }

  // Return the Shape obtained by adding `name` to `current`'s
  // property set. Kept among `current`'s children so identical
  // transitions collide on the same Shape pointer. Every Object built a
  // key at a time comes through here (a message's, a parsed document's),
  // so the one that exists is returned without the lock; only the first
  // to ask for a transition takes it.
  // `annotation` is the slot's when `type` is Named (interned), else null.
  Shape* transition_add(Shape* current, std::string_view name,
                        FieldType type = FieldType::Any,
                        const TypeAnnotation* annotation = nullptr) {
    if (auto* known = current->child(name, type, annotation)) return known;
    std::lock_guard<std::mutex> lk(mu_);
    if (auto* known = current->child(name, type, annotation)) return known;
    return mint(current, name, type, annotation);
  }

  // How many Shapes a key from data may make, process-wide. A name the
  // program spells is bounded by its source; one a program computes (a
  // subscript's key, a parsed document's, a request's) is not, and a Shape
  // lives as long as the process. Past the budget such a key follows only a
  // transition some Object has made already, as Ruby's "too complex" shapes
  // and V8's keyed-store normalization bound the same growth.
  static constexpr size_t kDataShapeBudget = 8192;

  // transition_add for a key from data: the Shape that exists, or a new one
  // while the budget lasts, else null (the caller keeps the key elsewhere).
  // Once it is spent a miss takes no lock: a child another thread is adding
  // just then only means one more dictionary.
  Shape* transition_keyed(Shape* current, std::string_view name) {
    if (auto* known = current->child(name, FieldType::Any, nullptr))
      return known;
    if (data_shapes_.load(std::memory_order_relaxed) == kDataShapeBudget)
      return nullptr;
    std::lock_guard<std::mutex> lk(mu_);
    if (auto* known = current->child(name, FieldType::Any, nullptr))
      return known;
    if (data_shapes_.load(std::memory_order_relaxed) == kDataShapeBudget)
      return nullptr;
    data_shapes_.fetch_add(1, std::memory_order_relaxed);
    return mint(current, name, FieldType::Any, nullptr);
  }

  // How many Shapes have been interned (GC.stat().shapes): none is ever
  // freed, so this only grows.
  size_t size() {
    std::lock_guard<std::mutex> lk(mu_);
    return owned_.size();
  }

  // The one copy of a Named slot's annotation, for the life of the process
  // as the Shapes that point at it: the pointer is what tells two Shapes'
  // declared types apart.
  // Defined after _culebra_type_tags, which it reads.
  inline const TypeAnnotation* intern_annotation(std::string_view text);

  ShapeRegistry()
      : root_(std::make_unique<Shape>()),
        view_root_(std::make_unique<Shape>()) {}

 private:
  // The child of `current` that adds `name`, made under `mu_`.
  Shape* mint(Shape* current, std::string_view name, FieldType type,
              const TypeAnnotation* annotation) {
    auto next = std::make_unique<Shape>();
    next->names = current->names;
    next->names.push_back(std::string(name));
    size_t before = next->names.size() - 1;
    next->types = current->types;
    next->types.resize(before, static_cast<uint8_t>(FieldType::Any));
    next->types.push_back(static_cast<uint8_t>(type));
    next->annotations = current->annotations;
    next->annotations.resize(before, nullptr);
    next->annotations.push_back(annotation);
    next->any_special = current->any_special || Shape::is_special_name(name);
    next->root = current->tree_root();
    next->parent = current;
    auto* raw = next.get();
    owned_.push_back(std::move(next));
    current->adopt(raw);
    return raw;
  }

  std::mutex mu_;
  std::unique_ptr<Shape> root_;
  std::unique_ptr<Shape> view_root_;
  std::vector<std::unique_ptr<Shape>> owned_;  // keeps non-root shapes alive
  std::atomic<size_t> data_shapes_{0};  // made by transition_keyed
  std::map<std::string, TypeAnnotation, std::less<>> annotations_;  // nodes stay put
};

inline ShapeRegistry& shape_registry() { return ShapeRegistry::instance(); }

inline bool Shape::extends(const Shape* from, size_t n) const {
  const Shape* s = this;
  for (; n > 0 && s; n--) s = s->parent;
  return s && s == (from ? from : shape_registry().root());
}

}  // namespace culebra

// Per-Runtime slab allocator backing the hot JIT structs (see rt_slab.h).
// Lives in the kSlotJitSlab substate — placed BELOW kSlotJitGc in the slot
// enum so reverse-order Runtime teardown frees it LAST, after every
// higher-slot table dtor (module/namespace/test) has released its pinned
// JitObject/JitClosure back through operator delete. Mirrors _gc_heap();
// defined here, before the struct definitions, so each struct's operator
// new/delete body can see it.
inline culebra::SlabAllocator& _slab(culebra::Runtime& rt) {
  return culebra::runtime_substate<culebra::SlabAllocator>(
      rt, culebra::kSlotJitSlab);
}
inline culebra::SlabAllocator& _slab() {
  return _slab(culebra::current_runtime());
}

// The same slab behind a std::vector's buffer — an object's slot array is
// born and dies with the object, on the same Runtime, so it can take the
// object's own allocator instead of a malloc/free pair per instance. Empty
// (stateless), so the vector keeps its three-pointer layout and everything
// that GEPs `slots` from IR is undisturbed.
namespace culebra {
template <class T>
struct SlabVecAlloc {
  using value_type = T;
  SlabVecAlloc() = default;
  template <class U>
  SlabVecAlloc(const SlabVecAlloc<U>&) noexcept {}
  T* allocate(size_t n) {
    return static_cast<T*>(_slab().alloc(n * sizeof(T)));
  }
  void deallocate(T* p, size_t n) noexcept { _slab().free(p, n * sizeof(T)); }
  template <class U>
  bool operator==(const SlabVecAlloc<U>&) const noexcept { return true; }
  template <class U>
  bool operator!=(const SlabVecAlloc<U>&) const noexcept { return false; }
};
}  // namespace culebra

// ---------------------------------------------------------------------------
// Runtime types and functions callable from JIT'd code
//
// THREAD SAFETY: the Culebra runtime is single-threaded. The globals
// below (exception carriers `culebra_thrown_tag` / `_data` /
// `culebra_is_throw`, the defer stack `_culebra_defer_stack`, the
// shared `InterpGC` used by the tree interpreter) are plain globals,
// NOT `thread_local`. Concurrent use from multiple host threads would
// race on these. Script-level concurrency would require moving this
// state to `thread_local` or per-interpreter-context storage.
// ---------------------------------------------------------------------------

extern "C" {

struct JitValue {
  // `tag` is int64_t (not int8_t) so the struct is two full eightbytes. A
  // `{i8, i64}` return is ABI-coerced by the C compiler to `[2 x i64]` (the i8
  // padded to an eightbyte), which does NOT match how the JIT lowers a literal
  // `{i8, i64}` return — reading the tag straight off a native call's result
  // then yields the data's low bytes. `{i64, i64}` has one unambiguous
  // two-register return ABI that the JIT and the C runtime agree on. Layout is
  // unchanged (16 bytes, tag at 0, data at 8); only the former 7 padding bytes
  // become part of the tag (always 0 — tags are small). The JIT truncates the
  // tag back to i8 on extraction, so downstream tag logic is unaffected.
  int64_t tag;
  int64_t data;
};

struct JitArray {
  int64_t refcount;
  size_t size;
  size_t capacity;
  JitValue* items;

  // Route allocation through the per-Runtime slab (rt_slab.h). Member
  // operators keep every `new JitArray()` / `delete a` call site unchanged
  // and add no field (refcount stays at offset 0). Sized delete only, so the
  // sized form is always selected and the slab knows the size class.
  static void* operator new(size_t n) { return _slab().alloc(n); }
  static void operator delete(void* p, size_t n) { _slab().free(p, n); }
};
static_assert(sizeof(JitArray) <= 32 && !std::is_polymorphic_v<JitArray>);

// Refcounted Tensor handle for the JIT runtime. `impl` is a shared_ptr
// so a graph node's `inputs` (also shared_ptr<TensorImpl>) and the JIT
// handle can co-own a TensorImpl across both interp and JIT paths.
// JIT-emitted IR only GEPs refcount — `impl` is touched from C++ runtime
// fns only.
struct JitTensor {
  int64_t refcount;
  culebra::TensorPtr impl;

  static void* operator new(size_t n) { return _slab().alloc(n); }
  static void operator delete(void* p, size_t n) { _slab().free(p, n); }
};
static_assert(sizeof(JitTensor) <= 32 && !std::is_polymorphic_v<JitTensor>);

}  // extern "C"

struct JitClosure;

// A built-in iterator's step: writes the next value into out-params
// instead of allocating a `{done, value}` step Object. Its state is the
// iterator's own (rt/iter.inc.h).
struct JitIter;
using JitIterFastFn = void (*)(JitIter* /*it*/, bool* /*done*/,
                               int8_t* /*out_tag*/, int64_t* /*out_data*/);

struct JitObjectEntry {
  JitValue value;
  bool mut;
};

namespace culebra {
struct JitDeCtx;
}

// A key with its hash. The hash is computed once, as the key enters a lookup
// or a container, and a stored key carries it from then on: iterating,
// copying, comparing and the Set operations reuse it and never hash again
// (CPython's dict entry, Java's HashMap.Node.hash). The containers take
// nothing else, and only the two doors below make one, so a lookup that
// skips them does not compile.
class JitHashedKey {
 public:
  static JitHashedKey of(JitValue v);  // raises for an unhashable one
  // Without raising: nullopt, with what stops it in `*unhashable`.
  static std::optional<JitHashedKey> try_of(JitValue v, JitValue* unhashable);
  const JitValue& value() const { return value_; }
  size_t hash() const { return hash_; }

 private:
  friend struct JitObject;
  friend struct JitKeySnapshot;
  friend struct culebra::JitDeCtx;  // a message's rebuild (conc/sendable.h)
  JitHashedKey(JitValue v, size_t h) : value_(v), hash_(h) {}
  // A String key's key_order entry. A String is found by its name, never by
  // a hash, so none is computed.
  static JitHashedKey name(JitValue v) { return JitHashedKey(v, 0); }
  // A hash `of` / `try_of` computed earlier, carried apart from its key by an
  // iterator's key snapshot, or by a message to another Runtime of this
  // process, whose copy of the key is stored under it as the sender's was.
  static JitHashedKey restore(JitValue v, size_t h) { return JitHashedKey(v, h); }
  JitValue value_;
  size_t hash_;
};

// The special methods the runtime itself dispatches by name — an operator's
// dunder, the protocol names `hash`/`cmp`/`eq`, `iter` (what a `for` walks),
// and `__call__`/`__str__`. A class meta resolves each of them once, at
// declaration (JitSpecialTable), so an operator on an instance reads one
// pointer instead of walking two shapes' name lists on every evaluation:
// Python's type slots, keyed the same way. A trait default stands in for any
// of them (JitSpecialTable::defaults_gen); the names that say what a value is
// or when it ends (`next`, `has_next`, `dispose`, `drop`) are not here, and a
// default never stands in for those.
// `RAdd`..`RMatmul` are the right operand's methods for `Add`..`Matmul`, in
// the same order (reflected_special).
enum class Special : uint8_t {
  Add, Sub, Mul, Div, Mod, Pow, Matmul, Neg, Eq, EqTrait, Lt, Le, Cmp, Hash,
  Str, Call, Index, SetIndex, Iter, RAdd, RSub, RMul, RDiv, RMod, RPow,
  RMatmul, Count
};
inline constexpr const char* kSpecialNames[] = {
    "__add__", "__sub__", "__mul__", "__div__", "__mod__", "__pow__",
    "__matmul__", "__neg__", "__eq__", "eq", "__lt__", "__le__", "cmp",
    "hash", "__str__", "__call__", "__index__", "__setindex__", "iter",
    "__radd__", "__rsub__", "__rmul__", "__rdiv__", "__rmod__", "__rpow__",
    "__rmatmul__"};
static_assert(std::size(kSpecialNames) == static_cast<size_t>(Special::Count));
static_assert(static_cast<size_t>(Special::Count) <= 32,
              "JitSpecialTable::inherited has a bit per Special");
inline const char* special_name(Special s) {
  return kSpecialNames[static_cast<size_t>(s)];
}
// The same name as an Object asks for it.
inline JitKeyName special_key(Special s) {
  return JitKeyName::source(special_name(s));
}
// The right operand's method for the arithmetic operator `s` (`Add`..`Matmul`).
inline constexpr Special reflected_special(Special s) {
  return static_cast<Special>(static_cast<size_t>(s) -
                              static_cast<size_t>(Special::Add) +
                              static_cast<size_t>(Special::RAdd));
}
static_assert(reflected_special(Special::Sub) == Special::RSub &&
              reflected_special(Special::Matmul) == Special::RMatmul);
// Who answers the arithmetic `a OP b` (`s` one of `Add`..`Matmul`), in the
// order asked: `a.__op__(b)`, the reflected `b.__rop__(a)`, and for the
// commutative `+` and `*` `b.__op__(a)` (auto-reflection). The first that
// is there answers. The boxed dispatch asks in this order, and the compiler
// reads it to splice what a number's right operand answers.
struct ArithAsk {
  bool right;  // the right operand's method, the left operand its argument
  Special method;
};
struct ArithAsks {
  ArithAsk at[3];
  size_t size;
  constexpr const ArithAsk* begin() const { return at; }
  constexpr const ArithAsk* end() const { return at + size; }
};
inline constexpr ArithAsks arith_asks(Special s) {
  const bool commutes = s == Special::Add || s == Special::Mul;
  return {{{false, s}, {true, reflected_special(s)}, {true, s}},
          commutes ? size_t{3} : size_t{2}};
}
// The specials that answer one question with `s`, as a bit per Special:
// equality and the hash that must agree with it, and order. A class with a
// member of any of them answers that question itself, so none of them is
// taken from a trait default (_jit_states_group).
inline constexpr uint32_t special_group(Special s) {
  constexpr auto bit = [](Special x) {
    return uint32_t{1} << static_cast<size_t>(x);
  };
  switch (s) {
    case Special::Eq:
    case Special::EqTrait:
    case Special::Hash:
      return bit(Special::Eq) | bit(Special::EqTrait) | bit(Special::Hash);
    case Special::Lt:
    case Special::Le:
    case Special::Cmp:
      return bit(Special::Lt) | bit(Special::Le) | bit(Special::Cmp);
    default:
      return bit(s);
  }
}
// A declared enum's weak handle: the enum object holds one and every variant
// meta it declared shares it, the way a std::weak_ptr shares a control block.
// The enum owns its nullary singletons and its constructors, so a strong edge
// back from a variant would make every declaration a reference cycle; this
// one owns nothing, and the enum clears `obj` as it is freed, so a variant
// that outlives its enum reads null rather than freed memory. Not a heap
// value: counted by its holders alone, invisible to the collector.
struct JitObject;
struct JitEnumRef {
  JitObject* obj;
  int64_t refs = 1;
  void release() {
    if (--refs == 0) delete this;
  }
};

// What a `@packable` class's records are, fixed by its declaration and kept
// on its meta — so two classes that share a name each keep their own, and a
// record is laid out by the class it is an instance of.
struct JitRecordInfo {
  culebra::PackableLayout layout;
  // The shape `new` gives an instance: the declared fields, in order, typed.
  culebra::Shape* shape = nullptr;
  // Bytes one record takes in a byte stream (String.pack), or — `no_wire`
  // set — the first field that has no byte-stream form.
  size_t wire_size = 0;
  const culebra::PackableField* no_wire = nullptr;
};

struct JitSpecialTable {
  JitSpecialTable() = default;
  JitSpecialTable(const JitSpecialTable&) = delete;
  JitSpecialTable& operator=(const JitSpecialTable&) = delete;
  ~JitSpecialTable() {
    if (enum_ref) enum_ref->release();
  }
  JitClosure* fn[static_cast<size_t>(Special::Count)] = {};
  // `fn` holds the class's own methods from its seal (_jit_fill_specials),
  // and, once `defaults_gen` is trait_default_generation(), the trait
  // defaults it inherits for the specials it has no member for
  // (_jit_fill_inherited_specials, when an instance is next looked up: a
  // trait may be declared, or a default installed, after the class). 0: not
  // yet.
  uint64_t defaults_gen = 0;
  // Bit per Special: `fn` holds a trait default there, which its trait's
  // table owns (a lookup holds it for the call, not lends it).
  uint32_t inherited = 0;
  // Bit per Special: a default is there that the table does not hold — two
  // traits supply it (asking raises the ambiguity) or a worker has yet to
  // rebuild the one it was shipped — so that name is asked by name.
  uint32_t by_name = 0;
  // Bit per Special: some trait has a default of its name, whatever the
  // class conforms to — what an instance whose traits are its own may
  // inherit where its class inherits nothing.
  uint32_t defaulted = 0;
  // Set as the table is first filled (_jit_fill_specials): from here on the
  // meta's slots never change, which `fn`, a lent method
  // (JitHeldMethod::lend) and `methods_drop` all rely on. Asserted where a
  // method is lent, and in JitObject's own slot writers and object_set; the
  // compiled code's cached writes are not checked, as a program never holds
  // a meta to write through.
  bool sealed = false;
  // The class this meta belongs to, interned. Every instance reaches it
  // through `proto`, so the name lives here rather than on JitObject, which
  // must stay inside its 128-byte slab class.
  const char* name = nullptr;
  // The parent enum, on a variant's meta only (null on a class's). Interned.
  const char* enum_name = nullptr;
  // The enum object that declared this variant, weakly (see JitEnumRef).
  // Null on a class's meta and on a variant with no declaration behind it —
  // a native one, or one rebuilt from bytes or from a message that did not
  // carry its enum.
  JitEnumRef* enum_ref = nullptr;
  // Which traits this class conforms to (culebra::TraitConformance): resolved
  // on first ask and reached from a value through `proto`, so two classes that
  // share a name cannot share an answer.
  culebra::TraitConformance conformance;
  // The per-T state-fn id of a wrapped class (interop/foreign.h), or -1:
  // what lets a consumer outside wrap.h, holding only a JitValue, find the
  // C++ type behind it (each handle's JitWrapped carries it too).
  int64_t foreign_state_fn = -1;
  // The class declaration that built this meta (culebra_runtime_class_decl_id),
  // carried across a send; 0 on a meta no declaration built. Op::DeclMatch
  // reads it: what a compiled site that assumed the declaration checks.
  uint64_t class_decl = 0;
  // The class's `eq` is `@derive`d, which states no equality: its instances
  // match by their fields, as an enum variant's do — `==` by structure, keys
  // field by field. The derived `eq` fills no slot (_special_closure).
  bool eq_by_fields = false;
  // A `@packable` class's record form (RegPack); null on every other meta.
  std::unique_ptr<JitRecordInfo> record;
  // Which of the Dir module's classes this is (culebra::DirKind), or 0. Set
  // by `_Dir.mark` from the class's own constructor, so a native that takes
  // a Dir (`srv.static`) knows the class by identity and never by its name:
  // a program's own class called EmbedDir is not one.
  int8_t dir_kind = 0;
  // The meta every `desc(x)` shares (_jit_desc_meta): two of its values
  // order as their `value`s do, the other way round (_culebra_object_order).
  // A flag, not the name, so a program's own class called Desc is not one.
  bool order_reversed = false;
  // The initials of the class's getters' names (JitKeyName::initial_bit): an
  // instance gaining a property looks its name up among the methods only when
  // a getter may have it (_jit_names_getter).
  uint32_t getter_initials = 0;
  // The meta every Range value shares (_jit_range_meta), which is what makes
  // a value a Range (_jit_is_range_shaped). A flag for the reason
  // order_reversed is one: a program's own class called Range is not one.
  bool is_range = false;
};

// All refcounted heap types share the same first field: i64 refcount.
// This uniform layout lets the cycle collector read/write refcounts without
// per-type dispatch.

// Forward-declared; defined with the String representation below (c2
// inline length header). Referenced by value formatting / equality / inspect
// above.
inline uint64_t _str_len(const char* data);
inline std::string_view _str_sv(const char* s);
inline char* _str_alloc(uint64_t len);
inline const char* _culebra_heap_str(std::string_view s);
inline culebra::gc::Heap& _gc_heap();
inline const char* _intern_str(std::string_view s);

// Dictionary mode.
//
// An Object doubles as the language's dictionary type, and a dictionary's
// keys come from data: thousands of distinct runtime Strings. The shape
// tree is the wrong structure for that -- `transition_add` copies the whole
// name vector per key, so building an n-key dictionary cost O(n^2) in both
// time and memory (20,000 String keys: 1.15 s and 4.0 GB peak, against
// 0.0023 s for the same n Long keys, which have always used a hash
// sidecar). Past `kDictAt` properties, once it loses one (`erase`), or once
// a key from data finds the Shape budget spent (`append_keyed`), a plain
// Object stops transitioning shapes and keeps a hash index of its own.
// Values stay in `slots`, so every caller that resolves a name to a slot
// index is unaffected.
//
// The index owns no name. Each is a String the object's `key_order` holds
// (JitObject::name_key), which the collector keeps for as long as the object
// keeps the key; a name interned instead would outlive every object that ever
// held it, and a dictionary's keys are data that need not repeat.
struct DictIndex {
  using Map = std::unordered_map<std::string_view, size_t>;
  // `unordered_map` keeps its entries at stable addresses, so `entries` can
  // point into it.
  Map index;
  std::vector<Map::value_type*> entries;  // slot -> (name, slot)

  explicit DictIndex(size_t n) {
    index.reserve(n * 2);
    entries.reserve(n);
  }

  // The index over an insertion-order record's String entries: the i-th of
  // them names slot i, as an Object's String keys fill its slots in order.
  static DictIndex* over(const std::vector<JitHashedKey>& order, size_t n);

  std::string_view name(size_t slot) const { return entries[slot]->first; }
  void add(std::string_view name, size_t slot) {
    entries.push_back(&*index.emplace(name, slot).first);
  }
  // Every later slot shifts down one, as the object's `slots` do.
  void remove(size_t slot) {
    index.erase(index.find(name(slot)));
    entries.erase(entries.begin() + static_cast<ptrdiff_t>(slot));
    for (size_t i = slot; i < entries.size(); i++) entries[i]->second = i;
  }
};

// Every dictionary-mode object shares this shape. It is never interned and
// never primes an inline cache (_ic_entry refuses it), so a cached shape can
// never match a dictionary and read a stale slot -- which is what lets
// dictionary mode leave codegen alone.
inline culebra::Shape* dict_shape() {
  static culebra::Shape s;
  return &s;
}

struct JitGenFrame;  // rt/gen.inc.h

// What an error Object a catch pad built (JitObject::is_error) keeps of the
// calls it was raised under: the trace itself, and the Array `e.trace` reads,
// made the first time something reads it (_jit_error_trace_value). Not a
// slot, so the error shows, compares and enumerates as it did without one.
// The Array is an edge of the Object (_jit_handle_each_value).
struct JitErrorTrace {
  culebra::ErrorTracePtr trace;
  JitValue array{0, 0};  // nil until read; then +1, the Object's
};

// The C++ half of a handle Object (JitObject::has_handle): what the value
// stands for outside this Runtime's heap: a channel end, a fan_in's merged
// rx, an rx's cursor, a SharedBuffer, a view of one's bytes and a view's
// cursor, an Isolate, a Search index, an Http server, a native resource by id
// (a File, a Database, a socket...), a child process, XML.events' parser and
// an instance of a wrapped C++ class.
// A native object that keeps program values for as long as it lives keeps
// them here and reports them in each_value, never in a slot the program can
// reach nor under a pin, which the collector takes for a root.
// The Object owns it and deletes it with itself, so what it holds is given
// back however the Object goes; the Object's methods are on the meta its kind
// shares.
struct JitHandle {
  enum class Kind : uint8_t {
    ChannelEnd,
    MergedRx,
    ChannelIter,
    SharedBuffer,
    BufView,
    BufViewIter,
    Isolate,
    SearchIndex,
    HttpServer,
    Id,  // JitIdHandle (rt/runtime.inc.h): one id into a native registry
    Proc,  // a child process (stdlib/bindings.h JitProc)
    XmlEvents,  // XML.events' parser (stdlib/bindings.h JitXmlEvents)
    Iter,     // a built-in iterator (rt/iter.inc.h JitIter)
    Wrapped,  // an instance of a wrap<T> class (interop/wrap.h JitWrapped)
  };
  const Kind kind;
  explicit JitHandle(Kind k) : kind(k) {}
  JitHandle(const JitHandle&) = delete;
  JitHandle& operator=(const JitHandle&) = delete;
  virtual ~JitHandle() = default;
  // How the value shows (`println`, interpolation): its slots are none.
  virtual std::string show() const = 0;
  // What an error calls the value ("FixedArray view"): by default, what it
  // shows as, out of its brackets.
  virtual std::string noun() const {
    std::string s = show();
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']')
      s = s.substr(1, s.size() - 2);
    return s;
  }
  // The same with its article ("an Iterator", "a UdpSocket").
  std::string what() const {
    std::string s = noun();
    const bool an = !s.empty() &&
                    std::string_view("AEIOaeio").find(s[0]) != std::string_view::npos;
    return (an ? "an " : "a ") + s;
  }
  // What `==` asks of two handles, neither the same object.
  virtual bool same(const JitHandle& other) const = 0;
  // Each heap value the handle owns a count on: an edge of the Object, which
  // the release path gives back before deleting the handle and the collector
  // and the trial-deletion walk follow. Deleting the handle releases none of
  // them, since a sweep frees each on its own.
  using Visit = void (*)(void* ctx, JitValue& v);
  virtual void each_value(Visit, void*) {}
};

struct JitObject {
  int64_t refcount;
  bool has_drop = false;
  // Set once `drop` has run (explicit `obj.drop()` or the GC backstop), so
  // neither path re-runs it: drop is an at-most-once operation. Mirrors the
  // interp's OrderedSymbolMap::dropped. See _culebra_call_drop_if_present.
  bool dropped = false;
  // The Error Object a catch pad built for a runtime error
  // (culebra_runtime_try_translate): thrown again, it reports as that error,
  // not as a thrown value (format_uncaught_throw). In the padding before the
  // pointer below, so JitObject stays inside its slab class. Never GEP'd.
  bool is_error = false;
  // A generator's iterator, which is also the heap half of its frame
  // (rt/gen.inc.h's JitGenFrame, in `gen_frame` below). What the frame holds
  // is this object's to report to the collector, release and free; its
  // methods are on the one meta every generator shares. Never GEP'd.
  bool is_gen_frame = false;
  // A handle, its C++ half in `handle` below (see JitHandle). In the same
  // padding as the flags above. Never GEP'd.
  bool has_handle = false;
  // Optional prototype pointer. When set, property lookup falls through
  // to `proto->slots` after this object's own slots are exhausted (one
  // level only — proto chains aren't supported). Class-sugar instances
  // share their special methods through a per-class meta object held
  // here, so each instance's own slots carry only data fields.
  //
  // A dictionary-mode object stores its own name index here instead (see
  // `DictIndex` and `become_dict`). The two never coexist: an object with a
  // proto is a class instance and is never flipped.
  union {
    JitObject* proto_ = nullptr;
    DictIndex* dict_;
  };
  // Property layout: `shape` is a process-interned descriptor mapping
  // names to slot indices; `slots[i]` holds the entry for `shape->names[i]`.
  // Two instances with the same property set share the same Shape*.
  // This is the JIT analogue of Python's __slots__ — fixed-offset
  // attribute access in place of a per-instance hash/vector lookup.
  // Shapes are immutable; adding a property transitions to a new
  // Shape via `ShapeRegistry::transition_add` (cached, so identical
  // transitions always resolve to the same target Shape).
  culebra::Shape* shape = nullptr;
  std::vector<JitObjectEntry, culebra::SlabVecAlloc<JitObjectEntry>> slots;
  // Sidecar for non-String literal keys (Phase 7-C). Lazy-allocated;
  // small objects pay nothing. Values live here; insertion order is
  // tracked in the unified `key_order` below.
  struct AnyKeyMap;  // forward decl; full definition below
  AnyKeyMap* non_string_props = nullptr;
  // Unified key insertion order — every key (String and non-String)
  // in the order it was first set. String keys are stored as Strings of
  // the object's own (name_key: traced like any value it holds, so no
  // retain, and no hash). Non-String keys are stored as their literal
  // JitValue with the hash the sidecar holds; Tuple keys hold a +1 retain
  // so the cycle GC and destruction paths can release them via this
  // vector. The shape (for String) and `non_string_props` (for
  // non-String) remain for O(1) lookup.
  std::vector<JitHashedKey>* key_order = nullptr;
  // A String key's `key_order` entry: a String made for it, and never one
  // interned, which would stay for the life of the process. Making it never
  // collects (the next allocation does): a collection runs `drop` bodies,
  // which could reach this object while a caller has it half changed.
  static JitHashedKey name_key(std::string_view name) {
    culebra::gc::Heap::CollectPause pause(_gc_heap());
    return JitHashedKey::name(
        {/*TAG_STRING*/ 4, reinterpret_cast<int64_t>(_culebra_heap_str(name))});
  }
  // The name a String key's entry holds.
  static std::string_view name_of(const JitHashedKey& entry) {
    return _str_sv(reinterpret_cast<const char*>(entry.value().data));
  }
  // Bumps on add/delete (not value updates). object_iter snapshots
  // this and fails-fast on per-step mismatch — matches Python dict
  // semantics.
  int64_t mut_count = 0;
  // @packable handle discriminators — set once at construction. O(1)
  // type checks for the object get/set/index helpers, avoiding a
  // marker-name shape scan on every (non-packable) property/subscript.
  // Trailing fields; codegen only GEPs earlier members via offsetof.
  bool is_shared_buffer = false;
  bool is_shared_val = false;
  // A Regex match: `m[i]` / `m["name"]` subscripts hit its capture groups
  // (mirrors interp's ObjectValue::is_match). Trailing, like the flags above.
  bool is_match = false;
  // Dictionary mode: `dict_` is live instead of `proto_`, `shape` is the
  // shared `dict_shape()` sentinel, and `slots` is indexed through the
  // hash rather than through the shape. Sits in the padding these flags
  // already carry, so JitObject stays inside its 128-byte slab class.
  bool is_dict = false;
  // Set on a CLASS META, or a native handle's (JitIdHandleSpec), that binds a
  // `drop`: every instance built from it registers on the owned stack.
  // Answered once when the meta is built so a construction does not walk the
  // method names for it. Never GEP'd.
  bool methods_drop = false;
  // Set on a CLASS META, and only there: the object `build_class_meta`
  // returns, which every instance of the class reaches through `proto`. It
  // is what makes the trailing union's third role readable. Never GEP'd.
  bool is_class_meta = false;
  // Index into the owned-resource stack (deterministic drop), -1 when
  // unregistered. Set when `drop` is bound; the
  // release/sweep paths tombstone the entry through it. Trailing field —
  // codegen only GEPs earlier members.
  int64_t owned_idx = -1;
  // A builtin stdlib namespace (IO, Sys, FS, ...) — the JIT analogue of
  // interp's ObjectValue::is_namespace. Reading a member it lacks raises
  // AttributeError rather than yielding nil (see culebra_runtime_object_get_ic).
  // `ns_name` points at the namespace's interned static name for the message.
  // Trailing fields — codegen only GEPs earlier members.
  bool is_namespace = false;
  // A class object (the value bound by `class C { ... }`): `C(args)` dispatches
  // to its `new` constructor (see culebra_runtime_class_new_method), the JIT
  // twin of interp's ObjectValue::is_class. Tucked in beside is_namespace to
  // reuse its padding (JitObject stays <= 128 bytes); set via the
  // culebra_runtime_mark_class helper, never GEP'd by codegen.
  bool is_class = false;
  // Set on a CLASS META (never an instance) whose class a lowering
  // synthesized — see culebra::is_lowered_state_class. An instance reaches it
  // through `proto`, which is how bind_method_value knows its own slots are
  // compiler storage. Passed to build_class_meta, never GEP'd by codegen.
  bool is_lowered_state = false;
  // Set on a CLASS META whose methods name their class (FuncInfo::own_name
  // read through the receiver): the send path ships the class object with
  // such an instance, and leaves it behind otherwise. Never GEP'd.
  bool names_class = false;
  // Set on a CLASS META whose class is `@value`. build_class_instance reads
  // it through the meta it is handed and freezes the instance it built.
  // Passed to build_class_meta with the two above, never GEP'd by codegen.
  bool is_value = false;
  // A closed object: no property added, none removed, every slot immutable.
  // Set on a `@value` INSTANCE once its constructor returns — the half of
  // that contract no syntactic check could enforce, since a write through an
  // alias is how sharing becomes visible. The read-side analogue of
  // `is_namespace`'s closed member set. Set too on a module's export Object
  // (`is_module`), whose members an importer reads once (module_members.h).
  // Never GEP'd.
  bool frozen = false;
  // A module's export Object, frozen as it is registered
  // (culebra_runtime_module_register): what a refused write calls it.
  // Never GEP'd.
  bool is_module = false;
  // A module's export Object registered before the module finished (a
  // circular import): not frozen yet, it gains each member as the module
  // binds it, and a read of one it has not bound yet is an ImportError
  // (_jit_module_loading_miss). Never GEP'd.
  bool module_loading = false;
  // Set on a `@value` INSTANCE for its whole life, from the allocation on:
  // its own properties are exactly the fields its class declares. The stores
  // that put those fields there are the compiler's own (`is_init`, which no
  // user write is spelled as), so this refuses every other way a property
  // could be added — including the two the declaration cannot see, a
  // computed key and a write through an alias. Never GEP'd.
  bool fields_closed = false;
  // A declared enum's object: `enum_ref` is its weak handle, which it clears
  // as it is freed (_jit_enum_forget). Never GEP'd.
  bool is_enum = false;
  // One trailing pointer, eight exclusive roles: an error's trace
  // (`is_error`, see error_trace_of), a declared enum's weak handle
  // (`is_enum`, see JitEnumRef), a builtin namespace's name (`is_namespace`), a generator's frame (`is_gen_frame`,
  // see generator_frame), a handle's C++ half (`has_handle`, see handle_of),
  // the class object any other value with a `proto`
  // was built by (see built_by), a class object's instance meta (`is_class`,
  // see class_meta_of), or a class meta's special-method table
  // (`is_class_meta`, see Special) — owned by the meta and freed with it. The
  // instance holds a +1 on its class, released with it, so a method can name
  // the class through its receiver after the declaring scope is gone
  // (culebra_runtime_class_self); a class object holds one on its meta the
  // same way. Sharing the slot is what keeps JitObject inside its 128-byte
  // slab class. Never GEP'd.
  union {
    const char* ns_name = nullptr;
    JitObject* cls;
    JitObject* instance_meta;
    JitSpecialTable* specials;
    JitEnumRef* enum_ref;
    JitGenFrame* gen_frame;  // `is_gen_frame`
    JitHandle* handle;       // `has_handle`
    JitErrorTrace* error_trace;  // `is_error`, owned
  };

  // The meta a class object's instances share, or null: set by
  // culebra_runtime_mark_class for a declared class, and absent on the
  // wrapped native classes, which build no class-sugar instances. What lets a
  // runtime helper build an instance without running `new` (a @packable
  // record read back from its bytes).
  JitObject* class_meta_of() const {
    return is_class && !is_namespace && !proto() ? instance_meta : nullptr;
  }

  // The class object an instance was built by, or null: a value the runtime
  // makes itself (a Range, a generator, a handle) has a meta and no class,
  // and a generator or a handle keeps its own pointer where an instance
  // keeps this.
  JitObject* built_by() const {
    return proto() && !is_gen_frame && !has_handle ? cls : nullptr;
  }

  // Link an instance to its class's meta and to the class object that built
  // it (or none): a +1 on each, which the destructor gives back.
  void link_class(JitObject* meta, JitObject* by) {
    assert(meta || !by);
    set_proto(meta);
    if (meta) meta->refcount++;
    if (by) {
      cls = by;
      by->refcount++;
    }
  }

  // A handle's C++ half, or null: not a handle.
  JitHandle* handle_of() const { return has_handle ? handle : nullptr; }

  // The calls an error was raised under, or null: not an error a catch pad
  // built, or one raised where no culebra frame was open.
  JitErrorTrace* error_trace_of() const {
    return is_error ? error_trace : nullptr;
  }

  // A generator's frame, or null: not a generator, or one being torn down
  // whose frame has gone ahead of it.
  JitGenFrame* generator_frame() const {
    return is_gen_frame ? gen_frame : nullptr;
  }

  // --- Shape-based property access helpers ---

  // Slot index for `key`, or static_cast<size_t>(-1) if absent.
  size_t find_slot(JitKeyName key) const {
    if (is_dict) {
      auto it = dict_->index.find(key);
      return it == dict_->index.end() ? static_cast<size_t>(-1) : it->second;
    }
    if (!shape) return static_cast<size_t>(-1);
    return shape->offset(key);
  }
  bool has_own(JitKeyName key) const {
    return find_slot(key) != static_cast<size_t>(-1);
  }
  size_t prop_size() const { return slots.size(); }

  // The name of slot `i`. The shape stops recording names once an object
  // is in dictionary mode, so every enumeration goes through here.
  std::string_view prop_name(size_t i) const {
    return is_dict ? dict_->name(i) : std::string_view(shape->names[i]);
  }

  // The lazy insertion-order record made real: every String key, in slot
  // order, as name_key() writes each.
  void materialize_key_order() {
    if (key_order) return;
    key_order = new std::vector<JitHashedKey>();
    key_order->reserve(prop_size() + 1);
    for (size_t i = 0; i < prop_size(); i++) key_order->push_back(name_key(prop_name(i)));
  }

  // Class instances reach their methods through a proto; dictionaries use
  // the same storage for their index, and the two never coexist.
  JitObject* proto() const { return is_dict ? nullptr : proto_; }
  void set_proto(JitObject* p) { proto_ = p; }

  // Append a new property. Caller must ensure `key` is absent;
  // otherwise the shape transition produces a corrupted layout.
  //
  // Reserves 8 slots on the first append: most JitObjects in this
  // codebase end up with ≤ 8 own properties (microgpt's Value class
  // has 6, plain Object literals 2–5, iterator wrappers 2). The
  // reserve avoids the std::vector doubling chain (cap 1→2→4→8),
  // turning 4 small heap allocations into one.
  size_t append_slot(JitKeyName key, JitValue value, bool mut,
                     culebra::FieldType type = culebra::FieldType::Any,
                     const culebra::TypeAnnotation* annotation = nullptr) {
    if (is_dict) return append_dict(key, value, mut);
    if (!shape) shape = culebra::shape_registry().root();
    // A class instance keeps its proto in the shared storage, so it stays
    // shaped however many fields it grows; only plain Objects flip.
    if (slots.size() >= kDictAt && !proto_) {
      become_dict();
      return append_dict(key, value, mut);
    }
    return append_slot_shaped(culebra::shape_registry().transition_add(
                                  shape, key, type, annotation),
                              value, mut);
  }

  // append_slot for a key from data (a subscript's, a parsed document's): it
  // takes a Shape another Object already reached, and a new one only while
  // the process's budget for those lasts (ShapeRegistry::transition_keyed).
  // Past it a plain Object becomes a dictionary rather than mint one; a
  // class instance cannot, so it takes its Shape as a named key does.
  size_t append_keyed(JitKeyName key, JitValue value, bool mut) {
    if (!is_dict && !proto_ && slots.size() < kDictAt) {
      if (!shape) shape = culebra::shape_registry().root();
      if (auto* next = culebra::shape_registry().transition_keyed(shape, key))
        return append_slot_shaped(next, value, mut);
      become_dict();
    }
    return append_slot(key, value, mut);
  }

  // Past this many properties the shape tree costs more than it saves: each
  // further key would copy the whole name vector into a fresh interned
  // Shape that nothing else will ever share.
  static constexpr size_t kDictAt = 64;

  // Only a plain Object flips: a class instance's proto is where the index
  // would go. An empty one (no shape yet, a received dictionary) flips too.
  void become_dict() {
    assert(!is_dict && !proto_);
    assert_slots_writable();
    // `key_order` is the only insertion-order record once the shape stops
    // growing, so it is made real here if it is still lazy; its Strings are
    // the names the index views.
    materialize_key_order();
    dict_ = DictIndex::over(*key_order, slots.size());
    is_dict = true;
    shape = dict_shape();
  }

  size_t append_dict(std::string_view key, JitValue value, bool mut) {
    assert_slots_writable();
    auto entry = name_key(key);
    key_order->push_back(entry);
    dict_->add(name_of(entry), slots.size());
    if (slots.capacity() == 0) slots.reserve(8);
    slots.push_back({value, mut});
    ++mut_count;
    return slots.size() - 1;
  }

  // append_slot with the transition already resolved, for a caller that
  // stamps one fixed key on every object it builds and so can cache the
  // target Shape. `next` must be this object's shape plus that one name.
  size_t append_slot_shaped(culebra::Shape* next, JitValue value, bool mut) {
    assert_slots_writable();
    shape = next;
    if (slots.capacity() == 0) slots.reserve(8);
    slots.push_back({value, mut});
    ++mut_count;
    // `key_order` is lazy: String-only objects recover insertion
    // order from `shape->names` directly at str() time. Only after a
    // non-String key activates the vector do String inserts also push
    // here (so the interleaved order survives).
    if (key_order) key_order->push_back(name_key(shape->names.back()));
    return slots.size() - 1;
  }

  // Set or update. Returns slot index.
  size_t set_or_append(JitKeyName key, JitValue value, bool mut) {
    auto idx = find_slot(key);
    if (idx == static_cast<size_t>(-1)) {
      return append_slot(key, value, mut);
    }
    assert_slots_writable();
    slots[idx] = {value, mut};
    return idx;
  }

  // A class meta's slots are fixed once sealed (JitSpecialTable::sealed).
  void assert_slots_writable() const {
    assert(!(is_class_meta && specials && specials->sealed));
  }

  // Iterate (name, entry) pairs in insertion order.
  template <class F>
  void for_each(F&& f) const {
    if (!shape) return;
    for (size_t i = 0; i < slots.size(); i++) f(prop_name(i), slots[i]);
  }

  // Drop the first `key_order` entry `match` accepts; true if there was one.
  template <class Match>
  bool drop_order_entry_if(Match&& match) {
    if (!key_order) return false;
    auto it = std::find_if(key_order->begin(), key_order->end(), match);
    if (it == key_order->end()) return false;
    key_order->erase(it);
    return true;
  }

  // Drop the `key_order` entry holding this very value (no `eq` runs); true
  // if there was one.
  bool drop_order_entry(JitValue key) {
    return drop_order_entry_if([&](const JitHashedKey& e) {
      return e.value().tag == key.tag && e.value().data == key.data;
    });
  }

  // Remove a String-keyed property, its `key_order` entry with it. The
  // caller has released the value.
  //
  // The key set left behind is one no other object is likely to share, and
  // Shapes are interned for the life of the process, so a removal never
  // mints one: a plain Object becomes a dictionary first, as V8 normalizes an
  // object on `delete` (an object whose keys churn, a cache or a memo table,
  // otherwise interned a fresh chain of Shapes on every removal).
  void erase(JitKeyName key) {
    auto idx = find_slot(key);
    if (idx == static_cast<size_t>(-1)) return;
    assert_slots_writable();
    if (!is_dict && !proto_) become_dict();
    // A String key's entry holds a String of its own, found by its bytes.
    // The index below still views it: nothing collects in between.
    drop_order_entry_if([&](const JitHashedKey& e) {
      return e.value().tag == /*TAG_STRING*/ 4 && name_of(e) == key;
    });
    ++mut_count;
    if (is_dict) {
      dict_->remove(idx);
      slots.erase(slots.begin() + static_cast<ptrdiff_t>(idx));
      return;
    }
    // A class instance keeps its proto where a dictionary keeps its index,
    // so it rebuilds its shape from the root. Its fields come from source,
    // which bounds the Shapes this can make, unless it is used as a
    // dictionary itself.
    auto* new_shape = shape->tree_root();
    decltype(slots) new_slots;
    new_slots.reserve(slots.size() - 1);
    for (size_t i = 0; i < shape->names.size(); i++) {
      if (i == idx) continue;
      // Each survivor keeps its declared type: the rebuild walks a fresh
      // chain from the root, and a transition that forgot the type would
      // leave the object's remaining declared fields unchecked from here on.
      new_shape = culebra::shape_registry().transition_add(
          new_shape, shape->names[i], shape->type_at(i),
          shape->annotation_at(i));
      new_slots.push_back(std::move(slots[i]));
    }
    shape = new_shape;
    slots = std::move(new_slots);
  }

  static void* operator new(size_t n) { return _slab().alloc(n); }
  static void operator delete(void* p, size_t n) { _slab().free(p, n); }
  // The same slab, handed in by a caller that resolved the Runtime once
  // (culebra_runtime_object_new). The matching placement delete only runs
  // if the constructor throws, which a JitObject's cannot.
  static void* operator new(size_t n, culebra::SlabAllocator& slab) {
    return slab.alloc(n);
  }
  static void operator delete(void* p, culebra::SlabAllocator& slab) {
    slab.free(p, sizeof(JitObject));
  }
};
static_assert(sizeof(JitObject) <= 128 && !std::is_polymorphic_v<JitObject>);

inline DictIndex* DictIndex::over(const std::vector<JitHashedKey>& order,
                                  size_t n) {
  auto* d = new DictIndex(n);
  for (const auto& e : order)
    if (e.value().tag == /*TAG_STRING*/ 4)
      d->add(JitObject::name_of(e), d->entries.size());
  assert(d->entries.size() == n);
  return d;
}

// A generator's frame (rt/gen.inc.h), as the collector and the release path
// reach it through the object it hangs off (JitObject::gen_frame).
struct JitCell;
inline void _jit_gen_frame_children(const JitGenFrame* g,
                                    std::vector<void*>& out);
inline void _jit_gen_frame_edges(const JitGenFrame* g,
                                 std::vector<JitValue>& values,
                                 std::vector<JitCell*>& cells);
inline void _jit_gen_frame_release(JitGenFrame* g);
inline void _jit_gen_frame_sweep(JitGenFrame* g);
// A for-in / iterator step over a generator, when its `has_next` and `next`
// are the Generator meta's own: one resume instead of two closure calls.
inline bool _jit_gen_walks(const JitClosure* has_next, const JitClosure* next);
inline bool _jit_gen_advance(JitGenFrame* g, int8_t* tag, int64_t* data);

// The names a value answers to, read from the meta it reaches through
// `proto`: the class that built it, and — on an enum variant — the enum
// that declares it. Null for a plain Object, which has no meta and so no
// name to be given by writing to it.
// What a value's class states about itself, or null when it has no class:
// every question below reaches it through the one guard.
inline JitSpecialTable* _jit_meta_specials(JitObject* obj) {
  auto* m = obj->proto();
  return (m && m->is_class_meta) ? m->specials : nullptr;
}
inline const char* _jit_meta_class_name(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp ? sp->name : nullptr;
}
// Which Dir module class the value is an instance of (culebra::DirKind).
inline int8_t _jit_meta_dir_kind(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp ? sp->dir_kind : 0;
}
// The wrapped C++ type behind this value, as its state-fn id, or -1.
inline int64_t _jit_meta_foreign_state_fn(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp ? sp->foreign_state_fn : -1;
}
// The class's trait-conformance cache, or null when it has no class.
inline culebra::TraitConformance* _jit_meta_conformance(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp ? &sp->conformance : nullptr;
}
inline const char* _jit_meta_enum_name(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp ? sp->enum_name : nullptr;
}
// Whether instances match by their fields: a variant, or a class deriving Eq.
inline bool _jit_meta_eq_by_fields(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp && (sp->enum_name || sp->eq_by_fields);
}
// The enum object that declared a variant, or null: not a variant, no
// declaration behind it, or its enum already freed.
inline JitObject* _jit_variant_enum(JitObject* obj) {
  auto* sp = _jit_meta_specials(obj);
  return sp && sp->enum_ref ? sp->enum_ref->obj : nullptr;
}
// The weak handle of the enum object `obj`, made on its first variant.
inline JitEnumRef* _jit_enum_ref_of(JitObject* obj) {
  if (!obj->is_enum) {
    obj->is_enum = true;
    obj->enum_ref = new JitEnumRef{obj};
  }
  return obj->enum_ref;
}
// The enum object `obj` declares the variant whose meta is `meta`, which
// names it back. A declaration and an enum rebuilt from a message both end
// here, so a rebuilt variant names its enum as a declared one does.
inline void _jit_enum_declare(JitObject* obj, JitObject* meta) {
  assert(meta->specials && !meta->specials->enum_ref);
  meta->specials->enum_ref = _jit_enum_ref_of(obj);
  meta->specials->enum_ref->refs++;
}
// An enum tells the variants that outlive it that it is gone. Called as an
// object is condemned, before any `drop` runs, so a drop body cannot reach the
// dying enum through `class_of` (the order CPython's collector clears weakrefs
// in, ahead of finalizers). Idempotent: the sweep calls it again.
inline void _jit_enum_forget(JitObject* obj) {
  if (!obj->is_enum) return;
  obj->is_enum = false;
  obj->enum_ref->obj = nullptr;
  obj->enum_ref->release();
  obj->enum_ref = nullptr;
}
// Each value a handle owns (JitHandle::each_value), and the Array an error's
// trace was read as — an edge the release path, the collector and the
// trial-deletion walk follow beside the slots.
template <class F>
inline void _jit_handle_each_value(JitObject* obj, F&& f) {
  if (auto* h = obj->handle_of())
    h->each_value(
        [](void* ctx, JitValue& v) { (*static_cast<decltype(&f)>(ctx))(v); },
        &f);
  if (auto* et = obj->error_trace_of()) f(et->array);
}

// culebra_runtime_build_class_meta's flag bits (Chunk::name_table_flags).
inline constexpr int64_t kClassMetaLoweredState = 1;
inline constexpr int64_t kClassMetaNamesClass = 2;
inline constexpr int64_t kClassMetaValue = 4;
// Never compiled: what a message or a Shared tree carries for the `desc`
// meta's JitSpecialTable::order_reversed, so a rebuilt `desc` is one.
inline constexpr int64_t kClassMetaOrderReversed = 8;

// One inline-cache entry is one word: a Shape* in the low 48 bits, the slot
// recorded with it in the 15 above, and in the top bit whether a write site
// appends there (kIcTransition). The code that
// holds the caches is shared by every isolate, so two threads can prime one
// site at once; a word is stored and loaded whole, so a reader never pairs
// one shape with another shape's slot (as two fields did: a wrong value, or a
// read and a write past the end of `slots`). Nothing on the hit path
// dereferences the Shape, so relaxed is enough.
inline constexpr uint64_t kIcCold = 1;  // matches no shape, null included
inline constexpr unsigned kIcShapeBits = 48;
inline constexpr uint64_t kIcShapeMask = (uint64_t{1} << kIcShapeBits) - 1;
inline constexpr uint64_t kIcTransition = uint64_t{1} << 63;
inline constexpr size_t kIcMaxSlot = (size_t{1} << 15) - 1;

// The entry for `slot` of `shape`, or kIcCold when there can be none: a
// dictionary's shared sentinel (it would match any other dictionary, whose
// slot `slot` holds something else), a slot past 15 bits, or a pointer that
// does not fit 48 (a tagged one).
inline uint64_t _ic_entry(const culebra::Shape* shape, size_t slot,
                          bool transition = false) {
  auto bits = reinterpret_cast<uintptr_t>(shape);
  if (shape == dict_shape() || slot > kIcMaxSlot || (bits & ~kIcShapeMask))
    return kIcCold;
  return bits | (uint64_t{slot} << kIcShapeBits) |
         (transition ? kIcTransition : 0);
}
template <class T>
inline void _ic_store(T& word, T value) {
  std::atomic_ref<T>(word).store(value, std::memory_order_relaxed);
}
template <class T>
inline T _ic_load(T& word) {
  return std::atomic_ref<T>(word).load(std::memory_order_relaxed);
}
inline bool _ic_matches(uint64_t entry, const void* shape) {
  return ((entry ^ reinterpret_cast<uintptr_t>(shape)) & kIcShapeMask) == 0;
}
inline size_t _ic_slot(uint64_t entry) {
  return (entry & ~kIcTransition) >> kIcShapeBits;
}

// Per-callsite inline cache for `obj.prop` reads. One per property-get
// site, a JIT module global or the executor's Chunk::PropSite; the IR reads
// all three words (the own slot, then the proto hit), so
// emit_prop_ic_global's `icTy` mirrors this layout word for word. The proto
// half answers a class instance's method read: data in own slots and methods
// on the shared meta behind `proto`, so `inst.method` would otherwise miss
// the own-slot cache on every call and re-run two linear Shape::offset scans.
//
// A Shape fixes the own-name set exactly, which is what makes skipping the
// recorded miss sound — a shape that gained the name is a different shape,
// so shadowing still works. The lookup indexes `obj->proto`, never a cached
// object pointer, so two metas sharing a shape stay correct.
//
// Every word starts at kIcCold, not 0: a zero entry is the null shape's
// slot 0, which a fresh Object (shape == null) would spuriously hit.
//
// The owner and the proto entry are separate words, and a reader may see one
// thread's owner with another's proto entry. Any such pair still answers
// right: "this receiver shape has no own `key`" is a fact about that shape
// alone, and "this proto shape holds `key` at that slot" one about the other.
struct JitPropIC {
  uint64_t own = kIcCold;  // own-slot hit: the receiver shape and its slot
  void* owner_shape = reinterpret_cast<void*>(kIcCold);  // receiver shape
                                                         // whose own scan
                                                         // missed
  uint64_t proto = kIcCold;  // its proto's shape and the slot there

  // An entry that cannot be made (_ic_entry) leaves the cache as it was.
  void prime_own(const culebra::Shape* shape, size_t slot) {
    if (auto e = _ic_entry(shape, slot); e != kIcCold) _ic_store(own, e);
  }
  void prime_proto(const culebra::Shape* owner,
                   const culebra::Shape* proto_shape, size_t slot) {
    auto e = _ic_entry(proto_shape, slot);
    if (e == kIcCold) return;
    _ic_store(owner_shape,
              static_cast<void*>(const_cast<culebra::Shape*>(owner)));
    _ic_store(proto, e);
  }
};

// A read cache's two answers for `obj`, asked the way emit_property_get's IR
// asks them: the own slot `own` recorded for obj's shape; and the proto's
// slot, when obj's shape is the one whose own scan missed and its proto's
// shape is the one `proto` recorded (a dictionary has no proto). Null on a
// miss, which the full lookup answers and primes. Each word is loaded once.
inline JitValue* _ic_own_hit(JitObject* obj, JitPropIC& ic) {
  auto e = _ic_load(ic.own);
  return _ic_matches(e, obj->shape) ? &obj->slots[_ic_slot(e)].value
                                    : nullptr;
}
// The own slot `name` names on `obj`, the cache primed with it, or null: the
// full lookup a miss in `ic` takes.
inline JitValue* _ic_own_lookup(JitObject* obj, JitKeyName name,
                                JitPropIC& ic) {
  if (!obj->shape) return nullptr;
  auto idx = obj->find_slot(name);
  if (idx == static_cast<size_t>(-1)) return nullptr;
  ic.prime_own(obj->shape, idx);
  return &obj->slots[idx].value;
}
inline JitValue* _ic_proto_hit(JitObject* obj, JitPropIC& ic) {
  auto* proto = obj->proto();
  if (!proto || obj->shape != _ic_load(ic.owner_shape)) return nullptr;
  auto e = _ic_load(ic.proto);
  return _ic_matches(e, proto->shape) ? &proto->slots[_ic_slot(e)].value
                                      : nullptr;
}

// Per-callsite inline cache for `obj.prop = ...` writes. `entry` is the
// shape `obj` must have and a slot, flagged when the site appends:
//   update     — `obj.prop` already exists at the slot and is overwritten;
//                its declared type is the guarded shape's (obj's own).
//   transition — the site appends the prop at the slot and grows `obj` to
//                `result`, which is trusted only while its parent is the
//                shape the entry guarded on, so one thread's `result` met
//                with another's `entry` is caught and goes the slow way.
// Fast path IR inlines a single shape compare; on match, it dispatches the
// entry it compared to a small fast helper (`object_set_fast`) that handles
// both modes without the `find_slot` linear scan or `transition_add` lookup.
// On miss, the slow helper (`object_set_ic`) does the full work and fills
// the IC.
struct JitPropSetIC {
  uint64_t entry = kIcCold;
  culebra::Shape* result = nullptr;

  void prime(const culebra::Shape* before, size_t slot, culebra::Shape* after) {
    auto e = _ic_entry(before, slot, /*transition=*/after != before);
    if (e == kIcCold) return;
    if (after != before)
      std::atomic_ref<culebra::Shape*>(result).store(after,
                                                     std::memory_order_release);
    _ic_store(entry, e);
  }
  // The transition's target for an object of shape `from`, or null.
  culebra::Shape* result_from(const culebra::Shape* from) {
    auto* r = std::atomic_ref<culebra::Shape*>(result).load(
        std::memory_order_acquire);
    return r && r->extends(from, 1) ? r : nullptr;
  }
};


struct JitCell {
  int64_t refcount;
  JitValue value;

  static void* operator new(size_t n) { return _slab().alloc(n); }
  static void operator delete(void* p, size_t n) { _slab().free(p, n); }
};
static_assert(sizeof(JitCell) <= 32 && !std::is_polymorphic_v<JitCell>);

struct JitParamMeta;  // rt_dispatch.inc.h

struct JitClosure {
  int64_t refcount;
  void* fn_ptr;
  size_t n_captures;
  JitCell** captures;
  // Codegen reaches nothing past `captures` — the IR `Closure` type is GEP'd
  // at fields 0..3 and no further — so everything below is the runtime's own,
  // and may be packed. All of it is fixed at construction
  // (culebra_runtime_closure_new) and never after, so there is no window in
  // which a closure exists without its own answers.
  uint32_t arity = 0;   // user-visible params (excluding __cls__, this)
  uint32_t flags = 0;   // JIT_CLOSURE_*, below
  // The body's own metadata: the parameter names a keyword call binds
  // against, the `mut` bindings it closes over, and what introspection
  // reports. Null where the body has none of that — the C++-bodied closures
  // and the multifn dispatcher, whose overloads carry their own.
  const JitParamMeta* meta = nullptr;

  static void* operator new(size_t n) { return _slab().alloc(n); }
  static void operator delete(void* p, size_t n) { _slab().free(p, n); }
};
static_assert(sizeof(JitClosure) <= 48 && !std::is_polymorphic_v<JitClosure>);

// A closure's own answers to the two questions the runtime used to ask of its
// code address. An address names the code it was taken from only while that
// code stays mapped, and a JIT arena is freed with its Runtime — so the next
// Runtime's compiler is handed the same pages and an address comes back
// meaning something else. Carried by the closure, the answers cannot go stale,
// they survive an isolate boundary with the value they describe, and the
// executor needs no second entry point to keep a key honest.
//
// GETTER — a class getter (`get x() { … }`). A bare property read (`obj.x`,
// no call parens) resolving to one invokes it 0-arg instead of yielding a
// bound method.
//
// NATIVE — a C++-bodied closure. Not Sendable unless PORTABLE: its captures
// may hold raw same-heap pointers (the iterator wrappers cache upstream
// closure pointers, the ns-method closure an NsMethod*) that would silently
// cross the heap boundary, and a child that rebuilt one hung or crashed.
inline constexpr uint64_t JIT_CLOSURE_GETTER = 1ull << 0;
inline constexpr uint64_t JIT_CLOSURE_NATIVE = 1ull << 1;
// DERIVED — a method `@derive` supplied rather than one the class wrote.
inline constexpr uint64_t JIT_CLOSURE_DERIVED = 1ull << 2;
// PORTABLE — a NATIVE closure that may still cross an Isolate: its body and
// param meta are the process's, its body reads state only from `self`, its
// arguments and its captures, and each capture is a cell of its own holding
// an ordinary value, shared with no variable. So the receiver rebuilds it as
// any closure, from fn_ptr / arity / meta and copies of the captures (see
// jit_serialize). tools/checks/check_portable_closure_door.sh holds the mark
// to the few constructors that build such closures.
inline constexpr uint64_t JIT_CLOSURE_PORTABLE = 1ull << 3;
// SELFLESS — a plain function that never reads its receiver, so a bound-method
// wrapper over it may be sent without it (jit_serialize). Absent means unknown.
inline constexpr uint64_t JIT_CLOSURE_SELFLESS = 1ull << 4;

// Sentinel `arity` for a variadic closure (a builtin ns-method that accepts a
// range of arg counts, e.g. range/iota/Math.min). Higher-order callback
// checks (`_culebra_expect_callback`) accept it for any expected arity, since
// the trampoline validates the real count. Never collides with a real param
// count, and the well-known-prop arity==0 checks only ever see user methods.
inline constexpr uint32_t JIT_VARIADIC_ARITY = static_cast<uint32_t>(-1);

// Uniform calling convention for every JIT closure. Callers build a
// stack slab of user args and pass (cls, this, n_args, args_ptr); the
// callee extracts its declared params from `args` and bundles any
// overflow into the function-scope `__ARGS__` Array.
// The result is returned through an explicit out-pointer (`__ret`), NOT as a
// by-value 16-byte aggregate: for an INDIRECT call (through a closure fn_ptr)
// LLVM's raw-IR aggregate return disagrees with the Win64 C ABI (which returns
// a 16-byte struct via a hidden sret pointer), so a JIT→C++-thunk call would
// mis-place every argument. A plain pointer is unambiguous on every target, so
// the receiver `self` likewise crosses as two scalars (tag, data). See JitValue.
using JitFn =
    void (*)(JitValue* /*__ret*/, JitClosure*, int8_t /*self_tag*/,
             int64_t /*self_data*/, int64_t /*n_args*/, JitValue* /*args*/);

// Sentinel `self_tag` for a call with no receiver (a plain `f(x)`, not
// `obj.f(x)`). The interp binds `self` only on a receiver call, so reading
// it in a receiver-less frame must raise the same NameError — which needs
// "no receiver" to be distinguishable from "receiver that is nil". A
// receiver-guaranteed body folds it to nil on entry and a read guard stops
// it elsewhere, so it never escapes into a user value. Not a value tag;
// shares that space with TAG_UNFILLED.
static constexpr int8_t TAG_NO_SELF = 126;

// One place that hands a receiver to a closure's fn_ptr through the JitFn ABI
// and recovers the result from the out-pointer. Callers own retain/release
// around the call as before; this wraps the ABI hand-off (out-ptr return + the
// two receiver scalars), so a future ABI tweak is a one-line change here.
//
// The `_rooted` variant is for call sites audited to keep every value they
// hold in scanned memory (the VM frame's register window) for the call's
// whole duration — the dispatch's BMeth/Call/CallM arms. Everything else goes
// through `_jit_invoke`, whose guard tells the wasm safepoint (rt_gc.h
// kDeferToSafepoint) that a helper frame which may hold the only reference
// to a live object in unscannable wasm locals is on the stack, so no
// collection may run beneath this call. Native builds: the guard is a no-op
// (the machine-stack scan sees helper frames).
inline bool _jit_keys_distinct();
inline JitValue _jit_invoke_rooted(JitClosure* fn, JitValue recv,
                                   int64_t n_args, JitValue* args) {
  // A message's rebuild runs no program code (JitDeCtx::put_member).
  assert(!_jit_keys_distinct());
  JitValue __ret;
  reinterpret_cast<JitFn>(fn->fn_ptr)(
      &__ret, fn, static_cast<int8_t>(recv.tag), recv.data, n_args, args);
  return __ret;
}

inline JitValue _jit_invoke(JitClosure* fn, JitValue recv, int64_t n_args,
                            JitValue* args) {
  culebra::gc::SafepointUnsafeScope unsafe;
  return _jit_invoke_rooted(fn, recv, n_args, args);
}

// Invocation helpers for the common runtime-callback arities. Each
// packs its args into a stack array and hands them to the closure's
// fn_ptr — matching what the JIT-compiled caller emits inline. Caller
// is responsible for retaining each arg before handoff; the callee
// frame takes over ownership on entry.
inline JitValue _culebra_invoke0(JitClosure* fn) {
  return _jit_invoke(fn, {TAG_NO_SELF, 0}, 0, nullptr);
}
inline JitValue _culebra_invoke1(JitClosure* fn, JitValue a) {
  JitValue args[1] = {a};
  return _jit_invoke(fn, {TAG_NO_SELF, 0}, 1, args);
}
inline JitValue _culebra_invoke2(JitClosure* fn, JitValue a, JitValue b) {
  JitValue args[2] = {a, b};
  return _jit_invoke(fn, {TAG_NO_SELF, 0}, 2, args);
}

// --- Cycle collector ---
//
// Python-style mark-and-sweep: tracks all refcounted heap objects, runs
// periodically and on program exit.

inline void _culebra_value_release_impl(int8_t tag, int64_t data);

// Overwrite a container's slot, then release what it held — in that order,
// as Swift's ARC and CPython's Py_SETREF do. The release can run a `drop`,
// and a drop that reaches the container must find the new value in place:
// released first, it saw a dying value there, and a drop that grew the
// container left the store aimed at freed memory. The caller must not touch
// `slot` afterwards; the drop may have moved it.
inline void _jit_replace_value(JitValue& slot, int8_t tag, int64_t data) {
  JitValue old = slot;
  slot = JitValue{tag, data};
  _culebra_value_release_impl(old.tag, old.data);
}

inline void _culebra_cell_release(JitCell* c);
inline bool _culebra_call_drop_if_present(JitObject* o);
// Raised at program exit, and only there: around `__culebra_main`'s
// top-level scope release (set via culebra_runtime_set_drop_suppressed
// below), around the teardown collect, and by ~Runtime — unless the Runtime
// is a worker's — for everything its tables still hold. What is left then
// goes without `drop` (§17).
// Everywhere else drop fires — refcount-0 cascades are precise, scope exits
// resolve their owned regions, and the GC's finalize pass backstops orphans
// exactly once (the `dropped` flag dedupes all of them).
// _culebra_call_drop_if_present honors the flag. It is the Runtime's own, so
// two Runtimes on one thread do not share it.
inline bool& _jit_drop_suppressed() {
  return culebra::current_runtime().drop_suppressed;
}

// Toggle the suppression flag from emitted IR. `__culebra_main` wraps its
// top-level scope release at program exit in set(1)/set(0): top-level
// bindings are leaked without `drop`, matching the interpreter (whose global
// `Environment` is itself a refcount cycle and so is never torn down). The
// flag is restored to 0 afterward so a thread that goes on to run another
// isolate's `__culebra_main` keeps normal per-scope drop semantics.
extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_set_drop_suppressed(int8_t v) {
  _jit_drop_suppressed() = (v != 0);
}

// Forward decls for the refcount helpers — `culebra_runtime_module_*`
// is emitted before the helper definitions further down (line 1430-ish)
// because the runtime header is one big TU and the module table sits
// near the throw helpers.
extern "C" {
CULEBRA_RT_KEEP void culebra_runtime_value_retain(int8_t tag, int64_t data);
CULEBRA_RT_KEEP void culebra_runtime_value_release(int8_t tag, int64_t data);
// Defined near the string helpers further down; num_add (string concat)
// needs it before that point.
CULEBRA_RT_KEEP const char* culebra_runtime_strlike_to_cstr(int8_t tag,
                                                            int64_t data);
}

// JitValue::tag values. The refcounted subset (Func/Array/Object)
// doubles as GC tracker tags; cells get a distinct GC-only tag below.
static constexpr int8_t TAG_NIL = 0;
static constexpr int8_t TAG_BOOL = 1;
static constexpr int8_t TAG_LONG = 2;
static constexpr int8_t TAG_FUNC = 3;
static constexpr int8_t TAG_STRING = 4;
static constexpr int8_t TAG_ARRAY = 5;
static constexpr int8_t TAG_OBJECT = 6;
// IEEE 754 binary64. The i64 `data` slot carries the bit pattern of
// the double; consumers bitcast back (see `make_float` /
// `coerce_to_double`). Float is a value type: retain/release is a
// no-op and the cycle collector ignores it via `is_refcounted_value_tag`.
static constexpr int8_t TAG_FLOAT = 7;
static constexpr int8_t TAG_TENSOR = 8;
// Immutable, ordered, hashable sequence. Storage shares JitArray's
// layout — the only runtime difference is the tag (which forbids
// mutation and unlocks use as an Object/Set key). Treating Tuple as a
// frozen Array avoids a parallel struct and per-site GEP layout fork.
static constexpr int8_t TAG_TUPLE = 9;
// Insertion-ordered unique-membership collection. Backed by a custom
// JitSet struct (parallel to JitArray) with an O(1) sidecar index.
static constexpr int8_t TAG_SET = 10;
// Borrowed-bytes view over an owning TAG_STRING (or any other char
// buffer the runtime keeps alive for the duration of use). data points
// at a heap-allocated `JitStringView { const char* ptr; uint64_t len }`
// struct; the struct itself leaks for the program's lifetime (cycle-
// bounded leak, identical to TAG_STRING char arrays). Refcounting is
// a no-op because lifetime is governed by the owning String, not by
// the view.
static constexpr int8_t TAG_STRINGVIEW = 11;
// Sentinel tag used in the kwargs-resolved slab to mark a middle gap
// (a defaulted slot that the caller did not fill while a later slot
// is filled). The callee prologue treats it as "fall back to default";
// it is NOT a valid value tag and must never escape into user values.
static constexpr int8_t TAG_UNFILLED = 127;
// Sentinel tag marking the `**rest` Object the kwargs resolver built, so the
// callee prologue can tell a resolved slab from a plain positional call. The
// two are otherwise indistinguishable at that slot — a call with no keyword
// content skips the resolver and writes its positionals straight into the
// slab, and a positional must never land in a rest slot (it is an overflow
// argument, `__ARGS__`'s). Like TAG_UNFILLED it is not a valid value tag:
// the prologue rewrites it to TAG_OBJECT as it binds.
static constexpr int8_t TAG_KWREST = 125;

static constexpr int8_t GC_TAG_FUNC = TAG_FUNC;
static constexpr int8_t GC_TAG_ARRAY = TAG_ARRAY;
static constexpr int8_t GC_TAG_OBJECT = TAG_OBJECT;
static constexpr int8_t GC_TAG_TENSOR = TAG_TENSOR;
static constexpr int8_t GC_TAG_TUPLE = TAG_TUPLE;
static constexpr int8_t GC_TAG_SET = TAG_SET;
static constexpr int8_t GC_TAG_CELL = 100;
// Traced-only: a heap String is registered as a GC leaf node (no children,
// no refcount) so the tracing backstop can reclaim it. It stays OUT of
// _is_refcounted_value_tag on purpose — retain/release must remain no-ops
// (zero per-op cost); only the collector reclaims strings. See rt_string.inc.h.
static constexpr int8_t GC_TAG_STRING = TAG_STRING;
// Traced-only, like GC_TAG_STRING: the heap-allocated JitStringView descriptor
// is a GC node whose single child is the backing String it borrows (owner_base
// edge). Tracing it keeps a borrowed backing alive for exactly as long as any
// live view references it, and reclaims the descriptor itself. Also OUT of
// _is_refcounted_value_tag — retain/release stay no-ops. See rt_string.inc.h.
static constexpr int8_t GC_TAG_STRINGVIEW = TAG_STRINGVIEW;

// Is this tag a refcounted heap value (the container/handle tags, excluding
// Cell)? Pure predicate over GC_TAG_*. `constexpr` so the lowering can fold
// it into the bitmask its IR-level copy tests against (emit_tag_is_refcounted)
// rather than restating the set — one place to edit when a tag joins.
constexpr bool _is_refcounted_value_tag(int8_t tag) {
  return tag == GC_TAG_FUNC || tag == GC_TAG_ARRAY ||
         tag == GC_TAG_OBJECT || tag == GC_TAG_TENSOR ||
         tag == GC_TAG_TUPLE || tag == GC_TAG_SET;
}

// The same question about a whole value: a null payload owns no count either.
// This pair is what retain and release open with, what their callers test
// ahead of the call when the call is worth avoiding, and what the lowering
// emits as IR (emit_value_retain) — so it is spelled once.
constexpr bool _is_refcounted_value(int8_t tag, int64_t data) {
  return data != 0 && _is_refcounted_value_tag(tag);
}
constexpr bool _is_refcounted_value(const JitValue& v) {
  return _is_refcounted_value(static_cast<int8_t>(v.tag), v.data);
}

// The tags of the values a built-in type's name takes: its own, and those of
// the built-in types that are part of it (culebra::builtin_supertype_of: a
// StringView is a String). `exact` when the tags are the whole answer, so a
// tag test can stand in for the type check — every name's but `Function`'s,
// which a class instance with a `__call__` also satisfies
// (_culebra_type_matches_single). Empty for any other name: `Any`, traits,
// user classes. The generic-strip and the Any / union / non-primitive
// policies stay with the callers. base's is_builtin_type_name holds the same
// names for the dispatch scorer, which cannot see TAG_*.
struct CulebraTypeTags {
  CulebraTagSet set = 0;
  bool exact = false;
  constexpr explicit operator bool() const { return set != 0; }
  constexpr bool has(int8_t tag) const {
    return _culebra_tag_set_has(set, tag);
  }
};

inline constexpr std::pair<std::string_view, int8_t> kCulebraBuiltinTypeTags[] =
    {{"Nil", TAG_NIL},       {"Bool", TAG_BOOL},
     {"Long", TAG_LONG},     {"Float", TAG_FLOAT},
     {"String", TAG_STRING}, {"StringView", TAG_STRINGVIEW},
     {"Array", TAG_ARRAY},   {"Object", TAG_OBJECT},
     {"Function", TAG_FUNC}, {"Tuple", TAG_TUPLE},
     {"Set", TAG_SET},       {"Tensor", TAG_TENSOR}};
static_assert(std::ranges::all_of(kCulebraBuiltinTypeTags,
                                  [](auto e) { return e.second < 16; }),
              "a CulebraTagSet holds tags under 16");

// Each name's whole set, settled at compile time, so the lookup a type check
// makes at run time is the name compare alone.
constexpr auto _culebra_builtin_type_tag_sets() {
  std::array<std::pair<std::string_view, CulebraTagSet>,
             std::size(kCulebraBuiltinTypeTags)>
      out{};
  for (size_t i = 0; i < out.size(); ++i) {
    auto name = kCulebraBuiltinTypeTags[i].first;
    out[i].first = name;
    for (auto [part, tag] : kCulebraBuiltinTypeTags)
      if (part == name || culebra::builtin_supertype_of(part) == name)
        out[i].second |= _culebra_tag_bit(tag);
  }
  return out;
}
inline constexpr auto kCulebraBuiltinTypeTagSets =
    _culebra_builtin_type_tag_sets();

constexpr CulebraTypeTags _culebra_type_tags(std::string_view tn) {
  for (auto [name, set] : kCulebraBuiltinTypeTagSets)
    if (name == tn) return {set, tn != "Function"};
  return {};
}
static_assert(std::ranges::all_of(kCulebraBuiltinTypeTags, [](auto e) {
  auto whole = culebra::builtin_supertype_of(e.first);
  return whole.empty() || _culebra_type_tags(whole).has(e.second);
}), "a built-in type's supertype is a built-in type that takes its tag");

inline const culebra::TypeAnnotation*
culebra::ShapeRegistry::intern_annotation(std::string_view text) {
  std::lock_guard<std::mutex> lk(mu_);
  if (auto hit = annotations_.find(text); hit != annotations_.end())
    return &hit->second;
  auto it = annotations_.try_emplace(std::string(text)).first;
  auto& a = it->second;
  a.text = it->first;
  if (!TypeAnnotation::checks_anything(text)) {
    a.any = true;
    return &a;
  }
  a.exact = true;
  // One alternative, read in _culebra_type_matches_single's order, so what
  // it settles here is what that function would answer.
  auto add = [&](auto& self, std::string_view alt) -> void {
    if (culebra::is_fn_type(alt)) {  // a callable instance also passes
      a.tags |= _culebra_tag_bit(TAG_FUNC);
      a.exact = false;
      return;
    }
    if (culebra::has_toplevel_plus(alt)) {
      a.exact = false;
      return;
    }
    if (!alt.empty() && alt.back() == '?') {
      a.tags |= _culebra_tag_bit(TAG_NIL);
      self(self, alt.substr(0, alt.size() - 1));
      return;
    }
    alt = culebra::parse_generic_head(alt).outer;
    if (auto t = _culebra_type_tags(alt)) {
      a.tags |= t.set;
      if (!t.exact) a.exact = false;
      return;
    }
    a.exact = false;
    bool plain =
        !alt.empty() && std::isupper(static_cast<unsigned char>(alt[0]));
    for (char c : alt)
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
        plain = false;
    if (plain) a.names.push_back(_intern_str(alt));
  };
  if (culebra::has_toplevel_pipe(text)) {
    for (auto alt : culebra::split_union_types(text)) add(add, alt);
  } else {
    add(add, text);
  }
  return &a;
}

// Whether the annotation's tags or names admit the value. A refusal only
// means "not settled here" unless the annotation is `exact`. Never throws,
// takes no lock.
inline bool _culebra_annotation_takes(const culebra::TypeAnnotation& a,
                                      int8_t tag, int64_t data) {
  if (a.any || _culebra_tag_set_has(a.tags, tag)) return true;
  if (tag != TAG_OBJECT || a.names.empty()) return false;
  auto* sp = _jit_meta_specials(reinterpret_cast<JitObject*>(data));
  if (!sp) return false;
  for (const char* n : a.names)
    if (sp->name == n || sp->enum_name == n) return true;
  return false;
}

// The whole answer: what the tags and names settle, else `by_text()` — the
// reading of the text this answer must agree with (the entry check's matcher,
// or the picker's score), which the asserts hold it to both ways.
template <class ByText>
inline bool _culebra_annotation_decides(const culebra::TypeAnnotation& a,
                                        int8_t tag, int64_t data,
                                        ByText by_text) {
  if (_culebra_annotation_takes(a, tag, data)) {
    assert(by_text() && "an annotation's tags or names admit what its text "
                        "refuses");
    return true;
  }
  if (a.exact) {
    assert(!by_text() && "an exact annotation refuses what its text admits");
    return false;
  }
  return by_text();
}

// Forward decl: byte-view of a TAG_STRING or TAG_STRINGVIEW payload.
inline std::string_view _culebra_str_view(int8_t tag, int64_t data);

// Forward decls: Object-side `hash()` / `eq()` dispatch used by
// _jit_try_hash / JitValueEq. Defined further down once `_try_special_unary`
// and `_culebra_invoke_method1` are complete (inside the runtime's
// extern "C" block — match the linkage here). Returning nullopt means
// "no user method, fall back to reference identity" so existing Object
// keys without `hash()` keep their previous (identity-based) behavior.
extern "C" {
inline std::optional<size_t> _jit_try_object_hash(JitObject* obj, JitValue* unhashable);
inline std::optional<bool> _jit_object_user_eq(JitObject* a, JitObject* b);
inline std::optional<int64_t> _jit_enum_variant_hash(JitObject* obj);
inline std::optional<int64_t> _jit_try_derived_hash(JitObject* obj, JitValue* unhashable);
inline std::optional<bool> _jit_eq_by_fields(JitObject* a, JitObject* b);
inline bool _extract_bool_and_release(JitValue v);
}
extern "C" inline const char* _culebra_tag_name(int8_t tag);  // defined below

// A `desc(x)` value (_jit_desc_meta), whose meta says so by a flag, and the
// `x` it holds: its one slot, which culebra_runtime_make_desc wrote and
// froze, so no store can replace, remove or move it.
inline bool _jit_is_desc(int8_t tag, int64_t data) {
  if (tag != TAG_OBJECT) return false;
  auto* meta = reinterpret_cast<const JitObject*>(data)->proto();
  return meta && meta->specials && meta->specials->order_reversed;
}
inline JitValue _jit_desc_value(int64_t data) {
  auto* o = reinterpret_cast<const JitObject*>(data);
  assert(o->frozen && o->prop_size() == 1 && o->prop_name(0) == "value");
  return o->slots[0].value;
}

// Hash/eq for JitValue keys in JitObject's non-String key sidecar and Set.
// Key identity (JitValueEq, below) never crosses types: `1`, `1.0`, and
// `true` are three distinct keys even though `1 == 1.0` is true. Hash
// collisions across types are harmless (eq separates them), so the hash
// keeps its simple form.
// Object keys route through the `hash()` / `eq()` a class states when present
// (Hashable + Eq structural conformance); what matches by its fields — an
// enum variant, a class deriving Eq — through the field walk; a `desc(x)` as
// its `x` (Rust's `Reverse<T>`); otherwise reference identity.
//
// `_jit_try_hash` is the rule, and answers without raising: nullopt, with the
// value that stops it (the key, or a leaf inside it) in `*unhashable`, for a
// key that has no hash — Array / Set / Function / Tensor, an Object with
// neither a `hash()` nor the variant's field walk, a tuple or variant holding
// one. A `hash()` that returns no Long still raises: that is the method's
// error, not the key's kind.
inline std::optional<size_t> _jit_try_hash(JitValue v, JitValue* unhashable) {
  switch (v.tag) {
    case TAG_NIL:  return 0;
    case TAG_BOOL: return culebra::hash_long(v.data != 0 ? 1 : 0);
    case TAG_LONG: return culebra::hash_long(v.data);
    case TAG_FLOAT: {
      double d;
      std::memcpy(&d, &v.data, sizeof d);
      return culebra::hash_double(d);
    }
    case TAG_STRING:
    case TAG_STRINGVIEW:
      return std::hash<std::string_view>{}(_culebra_str_view(v.tag, v.data));
    case TAG_TUPLE: {
      culebra::ValueWalkFrame walk;
      auto* a = reinterpret_cast<JitArray*>(v.data);
      size_t h = a->size;
      for (size_t i = 0; i < a->size; i++) {
        auto e = _jit_try_hash(a->items[i], unhashable);
        if (!e) return std::nullopt;
        h = h * 31 + *e;
      }
      return h;
    }
    case TAG_OBJECT:
      return _jit_try_object_hash(reinterpret_cast<JitObject*>(v.data), unhashable);
  }
  *unhashable = v;
  return std::nullopt;
}

// The TypeError for a value `_jit_try_hash` could not hash (positionless: the
// op position the caller published anchors it) — raised rather than falling
// back to pointer identity.
[[noreturn]] inline void _jit_throw_unhashable(JitValue v, int64_t line = 0,
                                               int64_t col = 0) {
  throw culebra::CulebraError(
      "TypeError",
      v.tag == TAG_OBJECT
          ? std::string("unhashable type: 'Object' (no hash() method)")
          : culebra::format("unhashable type: '{}'", _culebra_tag_name(v.tag)),
      static_cast<int>(line), static_cast<int>(col));
}

inline std::optional<JitHashedKey> JitHashedKey::try_of(JitValue v,
                                                        JitValue* unhashable) {
  auto h = _jit_try_hash(v, unhashable);
  if (!h) return std::nullopt;
  return JitHashedKey(v, *h);
}

inline JitHashedKey JitHashedKey::of(JitValue v) {
  JitValue unhashable;
  if (auto k = try_of(v, &unhashable)) return *k;
  _jit_throw_unhashable(unhashable);
}

// Move-only owned JitValue for runtime *helper* bodies — the C++-side twin of
// the codegen `Owned` handle (include/jit/jit.h). Releases
// its `+1` on scope exit — every exit path, INCLUDING C++ exception unwind —
// unless `consume()`d (handed to an out-param / return / a sink that takes
// ownership). The iterator/HOF helpers held raw `JitValue` across a throwing
// `_culebra_invoke*` and leaked on the throw path (leak-fuzzer P0); wrapping
// a helper's owned locals in this makes the throw path release for free. Also
// the single chokepoint for callee-consumes contracts (a @packable store, a
// native method's `self`/args — see `_jit_native_entry`).
struct JitOwnedVal {
  JitValue v;
  bool owned;
  explicit JitOwnedVal(JitValue val) : v(val), owned(true) {}
  JitOwnedVal(int8_t t, int64_t d) : v{t, d}, owned(true) {}
  JitOwnedVal(JitOwnedVal&& o) noexcept : v(o.v), owned(o.owned) { o.owned = false; }
  JitOwnedVal& operator=(JitOwnedVal&& o) noexcept {  // releases the old value
    if (this != &o) {
      if (owned) _culebra_value_release_impl(v.tag, v.data);
      v = o.v;
      owned = o.owned;
      o.owned = false;
    }
    return *this;
  }
  JitOwnedVal(const JitOwnedVal&) = delete;
  JitOwnedVal& operator=(const JitOwnedVal&) = delete;
  JitValue borrow() const { return v; }            // read without consuming
  JitValue consume() { owned = false; return v; }  // hand the +1 onward
  ~JitOwnedVal() { if (owned) _culebra_value_release_impl(v.tag, v.data); }

  // Borrow -> +1, the runtime-helper twin of codegen's emit_borrow_to_owned. A
  // native adapter only borrows its arguments (the dispatcher releases them
  // on return), so one handed back as the *result* needs its own reference.
  static JitOwnedVal from_borrowed(JitValue val) {
    culebra_runtime_value_retain(val.tag, val.data);
    return JitOwnedVal(val);
  }
};

// Key equality: the one answer to "are these the same key?", and the second
// of the two comparisons that mean equal. `==`'s door
// (_culebra_value_equal) is the other, and this one is deliberately a
// relation of its own — it never crosses types (`1` and `1.0` are two keys),
// and the user step it takes is `eq`, not `__eq__`, because a key's equality
// has to agree with the key's hash. It holds of a key and itself where `==`
// does not: NaN is one key. Everything keyed asks it: an Object's non-String
// keys, a Set's members, an iterator's dedup, and a derived `eq`, whose
// fields are compared the way the class's own key would be.
//
// `kAsk` false gives the same relation without the program's code: an Object
// is then the same key only as itself. The keyed containers compare stored
// keys that way (JitKeySame), and ask `eq` outside them (JitKeyTable::find).
struct JitValueEq {
  bool operator()(const JitValue& a, const JitValue& b) const {
    return equal<true>(a, b);
  }
  template <bool kAsk>
  static bool equal(const JitValue& a, const JitValue& b) {
    bool a_str = a.tag == TAG_STRING || a.tag == TAG_STRINGVIEW;
    bool b_str = b.tag == TAG_STRING || b.tag == TAG_STRINGVIEW;
    if (a_str || b_str) {
      return a_str && b_str &&
             _culebra_str_view(a.tag, a.data) == _culebra_str_view(b.tag, b.data);
    }
    if (a.tag != b.tag) return false;  // type-strict: no 1 == 1.0 collapse
    switch (a.tag) {
      case TAG_NIL:  return true;
      case TAG_BOOL: return a.data == b.data;
      case TAG_LONG: return a.data == b.data;
      case TAG_FLOAT: {
        double da, db;
        std::memcpy(&da, &a.data, sizeof da);
        std::memcpy(&db, &b.data, sizeof db);
        return culebra::same_float_key(da, db);
      }
      case TAG_TUPLE: {
        auto* aa = reinterpret_cast<JitArray*>(a.data);
        auto* bb = reinterpret_cast<JitArray*>(b.data);
        if (aa == bb) return true;
        if (aa->size != bb->size) return false;
        culebra::ValueWalkFrame walk;
        for (size_t i = 0; i < aa->size; i++) {
          if (!equal<kAsk>(aa->items[i], bb->items[i])) return false;
        }
        return true;
      }
      case TAG_OBJECT: {
        if (a.data == b.data) return true;
        if constexpr (!kAsk) return false;
        // A message's rebuild puts keys its sender held apart, each a fresh
        // copy: two Objects there are one key only if they are one Object.
        if (_jit_keys_distinct()) return false;
        auto* oa = reinterpret_cast<JitObject*>(a.data);
        auto* ob = reinterpret_cast<JitObject*>(b.data);
        if (_jit_is_desc(a.tag, a.data) && _jit_is_desc(b.tag, b.data))
          return equal<kAsk>(_jit_desc_value(a.data), _jit_desc_value(b.data));
        if (auto e = _jit_object_user_eq(oa, ob)) return *e;
        if (auto e = _jit_eq_by_fields(oa, ob)) return *e;
        return false;
      }
    }
    return false;  // unhashable tags never reach here (JitHashedKey::of throws)
  }
  // Whether comparing `v` with another key can ask the program: it is, or a
  // Tuple holds, an Object.
  static bool asks(const JitValue& v) {
    if (v.tag == TAG_OBJECT) return !_jit_keys_distinct();
    if (v.tag != TAG_TUPLE) return false;
    auto* t = reinterpret_cast<JitArray*>(v.data);
    for (size_t i = 0; i < t->size; i++)
      if (asks(t->items[i])) return true;
    return false;
  }
};

// The containers' hash and equality over stored keys. The hash is the one the
// key carries, so a rehash runs no user code, and the equality is the one
// without the program's code, so neither does anything else a container does.
struct JitKeyHash {
  size_t operator()(const JitHashedKey& k) const noexcept { return k.hash(); }
};
struct JitKeySame {
  bool operator()(const JitHashedKey& a, const JitHashedKey& b) const {
    if (a.hash() != b.hash()) return false;
    const JitValue &x = a.value(), &y = b.value();
    return (x.tag == y.tag && x.data == y.data) || JitValueEq::equal<false>(x, y);
  }
};

// A hash table of keys: an Object's non-String keys (a map to the entry) or a
// Set's members. The table itself never runs the program's code; `find`,
// `contains` and `try_put` answer by key equality and ask a key's `eq`
// between their steps, never inside one. The program can change the table
// from that `eq`, so a lookup notes the table's version before asking and
// starts over if it moved (CPython's lookdict): the answer holds of the table
// as it was at some point of the call, and no step reads a node the `eq`
// freed. The raw lookups and inserts stay private, so none skips this.
template <class Base>
class JitKeyTable : private Base {
 public:
  using typename Base::iterator;
  using Base::begin;
  using Base::bucket;
  using Base::empty;
  using Base::end;
  using Base::size;

  // A stored entry: the pair under a key, or the member itself.
  using entry = std::remove_reference_t<decltype(*std::declval<iterator>())>;

  entry* find(const JitHashedKey& k) {
    return JitValueEq::asks(k.value()) ? find_asking(k) : at(Base::find(k));
  }
  bool contains(const JitHashedKey& k) { return find(k) != nullptr; }

  // The stored entry equal to `k`, or `k` stored with `args` when none is
  // (std::unordered_map::try_emplace, by key equality); whether it was.
  template <class... Args>
  std::pair<entry*, bool> try_put(const JitHashedKey& k, Args&&... args) {
    // A key that asks no `eq` is settled by the table's own equality.
    if (JitValueEq::asks(k.value()))
      if (auto* e = find_asking(k)) return {e, false};
    // An `eq` the lookup ran may have stored `k` itself: then that is found.
    auto [it, put] = Base::emplace(k, std::forward<Args>(args)...);
    if (put) version_++;
    return {&*it, put};
  }

  // Takes out an entry `find` or `try_put` gave.
  void erase(entry* e) {
    version_++;
    Base::erase(Base::find(key_of(*e)));
  }
  void reserve(size_t n) {
    version_++;
    Base::reserve(n);
  }

 private:
  entry* find_asking(const JitHashedKey& k) {
  again:
    if (Base::empty()) return nullptr;  // and maybe no buckets to ask about
    size_t b = Base::bucket(k);
    for (auto it = Base::begin(b); it != Base::end(b); ++it) {
      const JitHashedKey& s = key_of(*it);
      if (s.hash() != k.hash()) continue;
      if (JitValueEq::equal<false>(s.value(), k.value())) return &*it;
      // The stored key is held across its `eq`, which may take it out; an
      // unmoved version leaves `it` where it was.
      JitOwnedVal held = JitOwnedVal::from_borrowed(s.value());
      uint64_t seen = version_;
      bool same = JitValueEq{}(s.value(), k.value());
      if (version_ != seen) goto again;
      if (same) return &*it;
    }
    return nullptr;
  }
  static const JitHashedKey& key_of(const typename Base::value_type& e) {
    if constexpr (std::is_same_v<typename Base::value_type, JitHashedKey>)
      return e;
    else
      return e.first;
  }
  entry* at(iterator it) { return it == Base::end() ? nullptr : &*it; }
  uint64_t version_ = 0;
};

struct JitObject::AnyKeyMap
    : JitKeyTable<std::unordered_map<JitHashedKey, JitObjectEntry, JitKeyHash,
                                     JitKeySame>> {};

inline JitObject::AnyKeyMap::entry* _jit_sidecar_at(JitObject* obj,
                                                    const JitHashedKey& key) {
  auto* m = obj->non_string_props;
  return m ? m->find(key) : nullptr;
}

// The entry of a key the object itself holds (one out of its `key_order`),
// found as that very value under that very hash: a key whose hash changed
// while stored can be there twice. No `eq` is asked, so a walk over an
// object's own entries runs none of the program's code.
inline const JitObjectEntry* _jit_sidecar_own(const JitObject* obj,
                                              const JitHashedKey& key) {
  auto* m = obj->non_string_props;
  if (!m || m->empty()) return nullptr;
  auto b = m->bucket(key);
  for (auto it = m->begin(b); it != m->end(b); ++it) {
    const JitHashedKey& k = it->first;
    if (k.hash() == key.hash() && k.value().tag == key.value().tag &&
        k.value().data == key.value().data)
      return &it->second;
  }
  return nullptr;
}

// Every entry an Object stores, in insertion order, each to
// `named(name, entry)` or to `keyed(key, entry)` by whether its key is a
// String. It reads `obj` afresh at every step, so what a callback changes
// there is seen and not tripped over (a spread's insert can run a key's
// `eq`), and it finds a non-String key's entry as that key itself, so the
// walk runs none of the program's code. An entry is the callback's until it
// lets the program's code run, which may change `obj`.
template <class Named, class Keyed>
inline void _jit_each_entry(JitObject* obj, Named&& named, Keyed&& keyed) {
  // With String keys alone the slots are the insertion order.
  if (!obj->non_string_props || obj->non_string_props->empty()) {
    obj->for_each(named);
    return;
  }
  for (size_t i = 0; obj->key_order && i < obj->key_order->size(); i++) {
    JitHashedKey k = (*obj->key_order)[i];
    if (k.value().tag == TAG_STRING) {
      auto name = JitObject::name_of(k);
      auto idx = obj->find_slot(name);
      if (idx != static_cast<size_t>(-1)) named(name, obj->slots[idx]);
    } else if (auto* entry = _jit_sidecar_own(obj, k)) {
      keyed(k, *entry);
    }
  }
}

// An Object's own entries (a handle's are refused before this is reached).
// The one walk behind showing an Object, spreading it and listing it for a
// host.
template <class Named, class Keyed>
inline void _jit_each_own_entry(JitObject* obj, Named&& named, Keyed&& keyed) {
  _jit_each_entry(obj, named, keyed);
}

// A non-String key's entry in `obj`'s sidecar, or null; an unhashable key is
// the dict builtins' TypeError.
inline JitObject::AnyKeyMap::entry* _jit_sidecar_find(
    JitObject* obj, JitValue key) {
  return _jit_sidecar_at(obj, JitHashedKey::of(key));
}

// The same lookup for a key a class's `__index__` / `__setindex__` may still
// take: one that cannot be hashed is absent (none is stored), with what stops
// it in `*unhashable` for the caller to raise once the class declines it.
inline JitObject::AnyKeyMap::entry* _jit_sidecar_probe(JitObject* obj,
                                                       JitValue key,
                                                       JitValue* unhashable) {
  auto k = JitHashedKey::try_of(key, unhashable);
  if (!k) return nullptr;
  return _jit_sidecar_at(obj, *k);
}

// An Object iterator's key snapshot: the keys in insertion order (an Array)
// and, when some are not Strings, the hash each is stored under at the same
// index (a Long Array), so a step finds its entry again without hashing the
// key. The one place a hash travels apart from its key. Defined with the
// iterators (rt_iter.inc.h).
struct JitKeySnapshot {
  JitArray* keys;   // +1
  JitValue hashes;  // +1, or nil when every key is a String
  static JitKeySnapshot take(JitObject* obj);
  // The live value (+1) under entry `i`, or false once its key is removed.
  static bool value(JitObject* obj, JitArray* keys, JitValue hashes, size_t i,
                    int8_t* out_tag, int64_t* out_data);
};

// Set storage: insertion-ordered members + an O(1) sidecar index, each member
// carrying the hash it was stored with.
struct JitSetIndex
    : JitKeyTable<std::unordered_set<JitHashedKey, JitKeyHash, JitKeySame>> {};

struct JitSet {
  int64_t refcount;
  std::vector<JitHashedKey> members;
  JitSetIndex* index = nullptr;

  static void* operator new(size_t n) { return _slab().alloc(n); }
  static void operator delete(void* p, size_t n) { _slab().free(p, n); }
};
static_assert(sizeof(JitSet) <= 48 && !std::is_polymorphic_v<JitSet>);


// Conservative backstop collector. Lives in the kSlotJitGc per-Runtime slot;
// default-constructible for runtime_substate.
// Callbacks (defined below, after the runtime types they walk) are
// forward-declared so _gc_heap() can wire them on first use. extern "C++":
// this sits inside the surrounding extern "C" block, but the definitions
// below carry C++ linkage (they take std::vector&).
extern "C++" {
size_t _jit_gc_enumerate_children(void* obj, uint8_t type_tag,
                                  std::vector<void*>& out);
void _jit_gc_enumerate_roots(std::vector<void*>& out);
void _jit_gc_sweep_object(void* obj, uint8_t type_tag);
}

inline bool _jit_gc_finalize_dead(
    const std::vector<culebra::gc::Heap::Counted>& dead);
inline void _jit_gc_release_edge(void* obj, uint8_t type_tag);

// Traced-only tags carry no refcount at offset 0 (String bytes / a view's
// borrowed ptr live there). The Heap's RC-accounting paths consult this to
// leave them out of the reference-count arithmetic. See rt_gc.h NoRcFn.
inline bool _jit_gc_is_traced_only(uint8_t type_tag) {
  return type_tag == GC_TAG_STRING || type_tag == GC_TAG_STRINGVIEW;
}

inline culebra::gc::Heap& _gc_heap(culebra::Runtime& rt) {
  auto& h = culebra::runtime_substate<culebra::gc::Heap>(rt, culebra::kSlotJitGc);
  if (!h.callbacks_wired()) {
    h.set_children_fn(&_jit_gc_enumerate_children);
    h.set_extra_roots_fn(&_jit_gc_enumerate_roots);
    h.set_sweep_fn(&_jit_gc_sweep_object);
    h.set_finalize_fn(&_jit_gc_finalize_dead);
    h.set_release_fn(&_jit_gc_release_edge);
    h.set_no_rc_fn(&_jit_gc_is_traced_only);
    h.mark_callbacks_wired();  // arms threshold/stress collects (must be last)
  }
  return h;
}
inline culebra::gc::Heap& _gc_heap() {
  return _gc_heap(culebra::current_runtime());
}
