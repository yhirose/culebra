#pragma once
// Phase 0 of the JIT GC rewrite.
//
// Self-contained, ALLOCATE-ONLY conservative GC heap. Its job is to let
// the two genuinely dangerous parts of a conservative collector be built
// and validated *in isolation, without ever freeing*:
//   1. pointer validation  — is an arbitrary word a live object start?
//   2. conservative scanning — does the stack walk find every live root?
// Once these are trusted (unit-tested here), Phase 1 turns on mark-sweep
// based on them.
//
// Simplicity first: this is a REGISTRY heap (malloc + an address set).
// The page/bitmap allocator is a later perf phase that swaps only
// alloc/is_object/iteration — the GC algorithm (roots/mark/sweep) does
// not depend on it. No dependency on jit.h: the heap is generic over a
// raw size + a type-tag byte.

// Linux: pthread_getattr_np (used by stack_base) is a GNU extension that
// needs _GNU_SOURCE defined before <pthread.h>. g++ defines it by default
// for C++, but make it explicit so a standalone -std compile sees it too.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#ifdef _WIN32
#include <base/os_compat.h>  // guarded <windows.h> for GetCurrentThreadStackLimits
#else
#include <pthread.h>  // pthread_get_stackaddr_np / getattr_np (stack_base, POSIX)
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten/stack.h>  // emscripten_stack_get_{current,base,end}
#endif
// backtrace() for GAP5 birth-site capture. mingw and emscripten have no
// <execinfo.h>; capture degrades to "(no birth site)", which the report site
// already renders (n==0 / null symbols).
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
static inline int backtrace(void**, int) { return 0; }
static inline char** backtrace_symbols(void* const*, int) { return nullptr; }
#else
#include <execinfo.h>
#endif

#include <base/monotonic.h>  // CULEBRA_GC_TRACE timestamps

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace culebra::gc {

// The current thread's native stack: where it is now, where it starts, and
// how far it may grow. The conservative scanner walks [stack_pointer,
// stack_base); the recursion guard (rt_runtime.inc.h) asks how much of it is
// left. thread_stack_bounds is the one OS-specific point for the bounds.

// Current stack pointer (low end of the live region). The frame
// pointer is too high — it excludes this frame's locals/spills.
inline void* stack_pointer() {
#if defined(__aarch64__) || defined(__arm64__)
  void* sp;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  return sp;
#elif defined(__x86_64__)
  void* sp;
  __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
  return sp;
#elif defined(__EMSCRIPTEN__)
  // wasm keeps its stack pointer in a global, not a register: ask the
  // runtime for it. Taking a local's address instead returns a pointer
  // into this frame, which is dead by the time the caller reads it.
  return reinterpret_cast<void*>(emscripten_stack_get_current());
#else
#error "stack_pointer: unsupported platform"
#endif
}

// Both ends of the current thread's stack: `high` is where it starts, `low`
// the end it grows down toward, so the live region is [stack_pointer, high)
// and the room left is stack_pointer() minus `low`.
struct StackBounds {
  uintptr_t low, high;
};
inline StackBounds thread_stack_bounds() {
#if defined(__APPLE__)
  auto high =
      reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
  return {high - pthread_get_stacksize_np(pthread_self()), high};
#elif defined(__linux__)
  // glibc: pthread_attr_getstack returns the LOW address + size; the base
  // (highest address, where the stack starts) is addr + size.
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) std::abort();
  void* addr = nullptr;
  size_t size = 0;
  pthread_attr_getstack(&attr, &addr, &size);
  pthread_attr_destroy(&attr);
  auto low = reinterpret_cast<uintptr_t>(addr);
  return {low, low + size};
#elif defined(_WIN32)
  // The TIB records the current thread's stack bounds.
  // GetCurrentThreadStackLimits is available on Windows 8 / Server 2012+.
  ULONG_PTR low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  return {static_cast<uintptr_t>(low), static_cast<uintptr_t>(high)};
#elif defined(__EMSCRIPTEN__)
  // wasm's value stack lives outside linear memory, where nothing can scan
  // it; the user stack emscripten reserves inside it is where an
  // address-taken local goes — the only locals a conservative scan finds.
  return {static_cast<uintptr_t>(emscripten_stack_get_end()),
          static_cast<uintptr_t>(emscripten_stack_get_base())};
#else
#error "thread_stack_bounds: unsupported platform"
#endif
}

// Highest address of the current thread's stack.
inline void* stack_base() {
  return reinterpret_cast<void*>(thread_stack_bounds().high);
}

// Lowest address of the current thread's stack, asked once per thread, as
// Linux reads it from /proc for the main thread.
inline uintptr_t stack_limit() {
  static thread_local uintptr_t limit = 0;  // a thread's stack never moves
  if (!limit) limit = thread_stack_bounds().low;
  return limit;
}

// Calls fn(arg, sp) from a frame that holds every callee-saved register, sp
// being the low end of that frame (Boehm's GC_with_callee_saves_pushed). So a
// value the caller keeps only in a register is in memory at or above sp, as it
// is, where setjmp's copy would mangle the frame pointer (glibc, Darwin); and
// the frames fn pushes are all below sp. A wasm local has no saved copy to
// push: it stays outside linear memory (kDeferToSafepoint).
[[gnu::noinline]] inline void with_callee_saves_pushed(
    void (*fn)(void* arg, void* sp), void* arg) {
  __builtin_unwind_init();
  // fn is hidden from the optimizer: a copy of this function specialized for
  // one fn (GCC's -O3 made one) would otherwise inline it, and its locals,
  // never written when the scan reads them, would lie above sp.
  __asm__("" : "+r"(fn));
  fn(arg, stack_pointer());
  __asm__ volatile("" ::: "memory");  // no tail call: this frame stays
}

// 8-byte per-object collector metadata. Under plan A this lives OUTSIDE the
// object, in the heap's address→metadata registry — offset 0 of a GC struct
// stays its `int64_t refcount`, so the
// existing retain/release IR is undisturbed. `type_tag` drives sweep's
// per-type destructor / enumerate_children dispatch — sweep only holds the
// raw pointer, not the JitValue tag.
struct GcHeader {
  uint8_t mark;        // 0 = unmarked (white), 1 = marked
  uint8_t type_tag;    // GC_TAG_* (opaque to the heap)
  uint8_t generation;  // 0 = young, 1 = old (Phase 2)
  uint8_t flags;       // kFlagPinned | kFlagDying (Heap)
  uint32_t size;       // total object size in bytes (header + payload)
};
static_assert(sizeof(GcHeader) == 8, "GcHeader must stay 8 bytes");

// Open-addressing address→GcHeader map: the live-object registry. Stores
// {key, header} inline in a flat array (16 bytes/slot), so registering and
// de-registering an object is a probe + slot write with NO per-entry heap
// allocation — std::unordered_map's per-object node malloc/free was the
// measured alloc-churn cost. Linear probing with
// tombstones; inserts reuse tombstone slots, so steady-state churn (insert on
// birth, erase on death) keeps tombstones bounded and rarely rehashes.
//
// It is never more than 5/8 full. A probe walks to the end of the run of
// used slots its key lands in, and those runs lengthen fast as the table
// fills; an allocator hands the same address out again and again, so one
// that lands in a long run pays for it at every birth. Grown at 7/8, a
// short-lived object cost several times its usual at some live counts. The
// price is a sparser table for a collection's walks over it.
//
// A table that shrinks hashes anew. A sweep frees the dead in slot order, and
// an allocator hands out first what was freed last: the next births take the
// addresses that stood at the table's end. Under the same hash they stand
// together again in the smaller table, on top of what lives there, in one
// long run that each of them walks. (Iterating one table into another of the
// same hash is the same trap; Abseil and Rust salt theirs against it.) A
// table that grows spreads them out, and keeps its hash: the entries then
// move over in order, front to back.
class GcRegistry {
 public:
  GcRegistry() { rehash(kInitCap); }

  static constexpr size_t kNpos = ~size_t(0);

  // Slot index of key's live entry, or kNpos: a dense key for per-object side
  // tables sized by capacity(), stable until an insert rehashes or a
  // collection shrinks the table (shrink). `key`
  // may be any word from a conservative scan, so reject the empty/tombstone
  // sentinels (no real object lives at address 0 or 1) before they alias a
  // slot's key.
  size_t find_slot(void* key) const {
    if (key == kEmpty || key == kTomb()) return kNpos;
    size_t i = index(key);
    for (;;) {
      void* k = slots_[i].key;
      if (k == key) return i;
      if (k == kEmpty) return kNpos;
      i = (i + 1) & mask_;
    }
  }

  // Pointer to the live entry's header, or nullptr if absent.
  GcHeader* find(void* key) {
    size_t i = find_slot(key);
    return i == kNpos ? nullptr : &slots_[i].val;
  }

  // Insert (or overwrite) key→val. `key` must be a real object pointer
  // (never null or the tombstone sentinel).
  void insert(void* key, const GcHeader& val) {
    if ((used_ + 1) * kLoadDen > cap_ * kLoadNum) grow();
    size_t i = index(key), tomb = kNpos;
    for (;;) {
      void* k = slots_[i].key;
      if (k == key) { slots_[i].val = val; return; }
      if (k == kEmpty) break;
      if (k == kTomb() && tomb == kNpos) tomb = i;
      i = (i + 1) & mask_;
    }
    if (tomb != kNpos) i = tomb;  // reuse a tombstone (does not grow `used_`)
    else used_++;
    slots_[i].key = key;
    slots_[i].val = val;
    size_++;
  }

  // Erase the live entry find_slot gave: the caller has read its header, so
  // a death is one probe.
  void erase_slot(size_t slot) {
    slots_[slot].key = kTomb();
    size_--;
  }

  // The table sized for what is left in it, for a collection to call once it
  // has swept. A burst of short-lived objects (the Strings one collection
  // frees by the hundred thousand) doubles the table, 16 bytes a slot here
  // and more in each side table sized by capacity(), and only growth ever
  // resized it: it stayed that large for the life of the heap. Rehashes to
  // the smallest table the entries fill at most half of what it may hold,
  // and only when that is a quarter of this one or less: a count that swings
  // by less between collections leaves the table be. One that swings by more
  // (a burst each cycle over a small live set) rehashes at every collection,
  // and fills the smaller table again faster than it walked the larger: on
  // the table alone, 100,000 to a million born and swept a cycle over 5,000
  // to 130,000 held took 6 to 25% less time shrunk, over 100 held 22 ns a
  // birth more. A slot index does not outlive it, as it does not outlive an
  // insert.
  void shrink() {
    size_t fit = kInitCap;
    while (size_ * kLoadDen * 2 > fit * kLoadNum) fit *= 2;
    if (fit * 4 > cap_) return;
    salt_ *= kGolden;  // odd by odd: never 0
    rehash(fit);
  }

  size_t size() const { return size_; }
  size_t capacity() const { return cap_; }
  GcHeader& header_at(size_t slot) { return slots_[slot].val; }

  // Visit every live entry as f(size_t slot, void* key, GcHeader& val). The
  // callback may mutate the header (mark/flags) but must NOT insert/erase
  // during the walk.
  template <class F>
  void for_each_slot(F&& f) {
    for (size_t i = 0; i < slots_.size(); i++)
      if (slots_[i].key != kEmpty && slots_[i].key != kTomb())
        f(i, slots_[i].key, slots_[i].val);
  }
  template <class F>
  void for_each(F&& f) {
    for_each_slot([&](size_t, void* k, GcHeader& v) { f(k, v); });
  }

 private:
  struct Slot {
    void* key = kEmpty;
    GcHeader val{};
  };
  static constexpr size_t kInitCap = 16;
  static constexpr size_t kLoadNum = 5, kLoadDen = 8;  // the fullest it gets
  static constexpr void* kEmpty = nullptr;
  static void* kTomb() { return reinterpret_cast<void*>(uintptr_t(1)); }

  static constexpr uint64_t kGolden = 0x9E3779B97F4A7C15ull;  // 2^64 / phi, odd

  // The table's own odd multiplier, the high half folded in, and the product
  // by a second one, whose high bits every bit below reaches.
  size_t index(void* key) const {
    uint64_t x = reinterpret_cast<uintptr_t>(key) * salt_;
    x ^= x >> 32;
    return static_cast<size_t>((x * kGolden) >> shift_);
  }
  void grow() {
    // Mostly tombstones → rehash same size to reclaim them; otherwise double.
    // "Mostly" is under half of what the table may hold, so a rehash of
    // either kind leaves that much room before the next.
    rehash(size_ * kLoadDen * 2 >= cap_ * kLoadNum ? cap_ * 2 : cap_);
  }
  void rehash(size_t newcap) {
    std::vector<Slot> old = std::move(slots_);
    slots_.assign(newcap, Slot{});
    cap_ = newcap;
    mask_ = newcap - 1;
    shift_ = 64 - std::countr_zero(newcap);
    size_ = 0;
    for (auto& s : old)
      if (s.key != kEmpty && s.key != kTomb()) {
        size_t i = index(s.key);
        while (slots_[i].key != kEmpty) i = (i + 1) & mask_;
        slots_[i] = s;
        size_++;
      }
    used_ = size_;  // no tombstones in a freshly rehashed table
  }

  std::vector<Slot> slots_;
  size_t size_ = 0;  // live entries
  size_t used_ = 0;  // live + tombstones (drives probe length / rehash)
  size_t cap_ = 0;   // a power of two
  size_t mask_ = 0;
  uint64_t salt_ = kGolden;  // odd, another at every shrink
  int shift_ = 0;            // 64 - log2(cap_)
};

// --- wasm safepoint protocol ------------------------------------------------
//
// On wasm the conservative scan cannot reach wasm locals: they live outside
// linear memory, and no register flush spills them there. So an allocation
// site is never a safe place to collect — the object just allocated, and any
// value a runtime helper holds only in a local, are invisible to scan_roots.
// The wasm build therefore NEVER collects inline. A threshold trip only sets a
// pending flag, and the VM executor polls safepoint_collect() at its instruction
// boundaries (vm.h dispatch), where every live value of every frame sits in a
// register window — a linear-memory array the scan does see.
//
// One hazard remains at that poll: a runtime helper suspended BETWEEN two VM
// frames (an iterator op mid-collect invoking a user closure) may hold the
// only reference to a live object in its wasm locals. SafepointUnsafeScope
// brackets exactly those closure invocations (rt_value.inc.h `_jit_invoke`, the
// single choke point every helper-to-user call passes through); while any
// such frame is on the stack the poll — and every explicit collect — defers.
// The dispatch call sites audited to keep all their values in registers for
// the call's whole duration use `_jit_invoke_rooted` and stay collectable.
// Marking is fail-safe by default: an unmarked new call path only delays
// collection (memory grows until the next eligible poll), never frees a live
// object.
//
// On native builds all of this folds away to the current behavior: the
// registers pushed at the collector's entry plus the machine-stack walk make
// every frame scannable, and collect stays inline at the allocation site.
inline constexpr bool kDeferToSafepoint =
#ifdef __EMSCRIPTEN__
    true;
#else
    false;
#endif

// Helper frames between VM frames that may hold sole references (see above).
// Per-thread, like the Heap itself.
inline thread_local int safepoint_unsafe_depth = 0;

struct SafepointUnsafeScope {
  SafepointUnsafeScope() {
    if constexpr (kDeferToSafepoint) ++safepoint_unsafe_depth;
  }
  ~SafepointUnsafeScope() {
    if constexpr (kDeferToSafepoint) --safepoint_unsafe_depth;
  }
  SafepointUnsafeScope(const SafepointUnsafeScope&) = delete;
  SafepointUnsafeScope& operator=(const SafepointUnsafeScope&) = delete;
};

class Heap {
 public:
  // Standalone (unit-test) allocation: malloc `size` bytes and register the
  // object. The heap owns this memory and reclaims it via free_object. The
  // JIT runtime does NOT use this — it `new`s its structs (so vectors /
  // shared_ptr members are constructed) and only `adopt`s the raw pointer
  // into the registry; RC's `delete` + `forget` own that memory.
  void* alloc(uint32_t size, uint8_t type_tag) {
    void* p = raw_alloc(size);
    adopt(p, size, type_tag);
    return p;
  }

  void* raw_alloc(uint32_t size) {
    void* p = std::malloc(size);
    if (!p) std::abort();
    return p;
  }

  // Register `p` as a live object: record its collector metadata in the
  // address→metadata map (NOT in the object — offset 0 stays `refcount`).
  // The caller owns the storage (runtime: `new`; tests: raw_alloc).
  void adopt(void* p, uint32_t size, uint8_t type_tag) {
    if (marking_) fail("an object was made while marking");
    objects_.insert(p, GcHeader{/*mark=*/0, type_tag, /*generation=*/0,
                                /*flags=*/0, size});
    live_bytes_ += size;
    if (birth_tracking()) {
      BirthSite& b = birth_sites_[p];
      b.n = backtrace(b.frames.data(), kBirthFrames);
    }
    maybe_collect();
  }

  // Once the runtime has wired the children/roots/sweep callbacks, threshold-
  // triggered collects (and GC_STRESS's collect-on-every-alloc) become live.
  bool callbacks_wired() const { return callbacks_wired_; }
  void mark_callbacks_wired() { callbacks_wired_ = true; }

  // Pin an object as a root (and trace its children) while C++ holds it out
  // of the collector's sight: the cached namespace objects, a worker's copy
  // of a server's handlers, a streaming response's closure. Pins are
  // counted, as JNI's global references are: each holder pins once and
  // unpins once, and the object stays a root while any holder is left — one
  // object can have two holders (a handler that streams itself), and the
  // first to let go must not unpin it for the other. kFlagPinned mirrors
  // "the count is not zero" in the header, which is what the collector
  // reads.
  static constexpr uint8_t kFlagPinned = 1;
  void pin(void* p) {
    if (GcHeader* h = objects_.find(p)) {
      h->flags |= kFlagPinned;
      ++pins_[p];
    }
  }

  // Let go of one pin(). A holder that is ephemeral (a streaming response
  // closure held only by httplib's content provider) unpins when it drops
  // the object, so it can be reclaimed once nothing else holds it.
  void unpin(void* p) {
    GcHeader* h = objects_.find(p);
    auto it = pins_.find(p);
    if (!h || it == pins_.end()) return;
    if (--it->second == 0) {
      pins_.erase(it);
      h->flags &= ~kFlagPinned;
    }
  }

  // Whether `p` lies in the part of this thread's stack scan_roots walks. What
  // sits there is a root as it is; a holder anywhere else (the C++ heap, a
  // static, a stack the thread is not running on) pins what it holds.
  static bool on_scanned_stack(const void* p) {
    static thread_local uintptr_t base = 0;  // a thread's base never moves
    if (!base) base = reinterpret_cast<uintptr_t>(stack_base());
    auto a = reinterpret_cast<uintptr_t>(p);
    return a >= reinterpret_cast<uintptr_t>(stack_pointer()) && a < base;
  }

  // Mark an object whose refcount just reached zero as mid-teardown. Its
  // release path frees children and fires `drop` — user code that can
  // collect — before forget() de-registers the struct. Until then the corpse
  // is a root (never swept under its own running release; what it has not
  // yet released stays traced) and contributes no internal edges to gc_refs
  // (its zero count no longer backs the references it still lists, some
  // already released) — the role CPython's GC_UnTrack plays at the top of
  // tp_dealloc, kept a root here because the conservative scan, unlike a
  // refcount seed, would not otherwise see the children it still owns.
  // Teardowns nest (a release inside a release), so the pending set is a
  // stack forget() pops; a collect copies it into the headers (flag_dying).
  // The release hot path pays a push/pop, not a registry probe.
  static constexpr uint8_t kFlagDying = 2;
  static constexpr uint8_t kFlagActive = 4;  // see begin_active
  static constexpr uint8_t kFlagCondemned = 8;  // in the sweep under way
  static constexpr uint8_t kRootFlags =
      kFlagPinned | kFlagDying | kFlagActive;
  void begin_teardown(void* p) { dying_.push_back(p); }

  // The teardown did not happen: the object's `drop` left a reference to it
  // behind, and it lives on for whoever holds that. Undoes begin_teardown,
  // and the flag a collect inside the body copied into the header.
  void abort_teardown(void* p) {
    assert(!dying_.empty() && dying_.back() == p);
    dying_.pop_back();
    if (GcHeader* h = objects_.find(p)) h->flags &= ~kFlagDying;
  }

  // An object whose own edges are in flux — a generator's frame while
  // its body runs, the registers of a lowered body living in it. For as long
  // as it is active it is a root and, like a corpse, contributes no internal
  // edges to gc_refs: what its registers hold is not a set of counted
  // references until the body suspends again. Its children are still traced.
  // Resumes nest, so this is a stack; a collect copies it into the headers
  // and takes the flags of the previous collect's set back first.
  void begin_active(void* p) { active_.push_back(p); }
  void end_active(void* p) {
    if (!active_.empty() && active_.back() == p) active_.pop_back();
    else std::erase(active_, p);
  }

  // Pause collection across a multi-object construction whose intermediates
  // are not yet reachable from any root (e.g. building a namespace object: its
  // method closures exist registered-but-unrooted until they are slotted). A
  // collect in that window — common under GC_STRESS — would sweep them.
  void pause_collect() { ++collect_paused_; }
  void resume_collect() { --collect_paused_; }
  struct CollectPause {
    Heap& h;
    explicit CollectPause(Heap& heap) : h(heap) { h.pause_collect(); }
    ~CollectPause() { h.resume_collect(); }
  };

  // The wasm safepoint poll (vm.h dispatch, kDeferToSafepoint above). Cheap
  // pending check first; the actual collect re-arms the thresholds the same
  // way the native inline path does. Pending survives an ineligible poll
  // (paused, or a helper frame on the stack) — the next eligible one runs it.
  bool safepoint_pending() const { return collect_pending_; }
  void safepoint_collect() {
    if (collect_paused_ || safepoint_unsafe_depth > 0) return;
    collect_and_rearm(pending_roots_);
  }

  // De-register an object whose memory the CALLER frees (RC release-to-zero
  // `delete`s the struct, then calls forget). No free/poison here — the
  // memory is not the heap's to reclaim.
  // Answers the type tag `p` was adopted under (255: it was not registered).
  uint8_t forget(void* p) {
    if (!dying_.empty() && dying_.back() == p) dying_.pop_back();
    auto h = unregister(p);
    return h ? h->type_tag : 255;
  }

  // Free one heap-owned object (standalone alloc / Phase 1 sweep of
  // heap-owned storage). Poisons the slot so a stale pointer use is caught.
  void free_object(void* p) {
    std::optional<GcHeader> h = unregister(p);
    if (!h) return;
    std::memset(p, 0xDE, h->size);
    std::free(p);
  }

  // Conservative pointer validation: is `p` the start of a live object?
  // `data` always points to an object base (no interior pointers), so a
  // plain registry-membership test is exact for our representation.
  bool is_object(void* p) { return objects_.find(p) != nullptr; }

  GcHeader* header(void* obj) { return objects_.find(obj); }

  size_t live_count() const { return objects_.size(); }
  // How many slots the registry holds, and how many the scratch a
  // refcount-seeded collection fills by slot, for a test of what a collection
  // leaves them at.
  size_t registry_capacity() const { return objects_.capacity(); }
  size_t scratch_capacity() const { return refs_residue_.capacity(); }
  size_t live_bytes() const { return live_bytes_; }

  // Live count restricted to refcounted objects — traced-only values
  // (Strings/StringViews) excluded. The RC-leak fuzzer runs with the collector
  // disabled (CULEBRA_GC_NEVER) so an RC leak cannot be masked; but that also
  // stops traced-only values (whose sole reclaimer is the collector) from ever
  // being freed, so live_count() grows with benign string churn. This gives
  // that oracle an allocation measure that moves only on an actual RC leak.
  size_t rc_live_count() {
    if (!no_rc_fn_) return objects_.size();
    size_t n = 0;
    objects_.for_each([&](void*, GcHeader& h) {
      if (!no_rc_fn_(h.type_tag)) n++;
    });
    return n;
  }

  // Iterate every live object (for sweep / heap-verify).
  template <class F>
  void for_each(F&& f) {
    objects_.for_each([&](void* k, GcHeader&) { f(k); });
  }

  // Register the address of a global root slot (e.g. a namespace-table
  // pointer that lives outside any scanned stack). The scanner derefs it.
  void register_global_root(void** slot) { global_roots_.push_back(slot); }

  // Per-type child enumeration used by marking. In the real wiring this is
  // jit.h's `enumerate_children`; the heap stays decoupled by taking it as
  // a callback. `out` receives each child object pointer.
  // Answers the bytes it read in buffers the object owns, which the size it
  // was adopted with leaves out.
  using ChildrenFn = size_t (*)(void* obj, uint8_t type_tag,
                              std::vector<void*>& out);
  void set_children_fn(ChildrenFn f) { children_fn_ = f; }

  // Extra roots held in containers OUTSIDE any scanned stack — global
  // tables (module/namespace), REPL globals, the defer stack, the
  // exception carrier, multimethod bodies. The runtime registers one
  // enumerator that pushes every such live object pointer; the marker
  // calls it each collection. Missing a source here would let the
  // backstop free a still-live object, so this must be exhaustive.
  using RootFn = void (*)(std::vector<void*>& out);
  void set_extra_roots_fn(RootFn f) { extra_roots_fn_ = f; }

  // Backstop reclaimer for an unmarked object: frees the object's C++
  // buffers (items/slots/sidecars/captures) and `delete`s the struct —
  // WITHOUT firing `drop` and WITHOUT recursively releasing children
  // (they are reclaimed by their own sweep). Set by the JIT runtime; the
  // standalone heap has no struct layout so falls back to free_object.
  using SweepFn = void (*)(void* obj, uint8_t type_tag);
  void set_sweep_fn(SweepFn f) { sweep_fn_ = f; }

  // An object that has a refcount (see NoRcFn), with its tag.
  struct Counted {
    void* obj;
    uint8_t type_tag;
  };

  // Pre-sweep finalize hook (PEP 442 style): called once per collection
  // with every unmarked object still intact, BEFORE any sweep, and handed
  // the ones among them that have a count to pin and may have a `drop`. The
  // JIT runtime fires pending `drop`s here — the exactly-once GC backstop
  // for resources whose owner was orphaned in a cycle. The hook runs
  // user code; collection is paused around it (re-entrant collects are
  // deferred) and the runtime pins the dead set's refcounts for the pass, so
  // a drop body releasing references inside it cannot free a sibling ahead
  // of its sweep. Returns whether any user code ran: a body may have stored
  // a reference to a dead object outside the dead set, so the collection
  // then looks again and sweeps only what nothing outside the set references
  // (CPython's handle_resurrected_objects).
  using FinalizeFn = bool (*)(const std::vector<Counted>& dead);
  void set_finalize_fn(FinalizeFn f) { finalize_fn_ = f; }

  // Gives back one reference a swept object held on a survivor. The sweep
  // frees the dead without releasing their edges — each is reclaimed by its
  // own sweep entry — which is right between two of the dead and wrong for an
  // edge that leaves the set: the survivor would keep a count nobody holds,
  // never reach zero, and be a refcount-seeded root for good. Those edges are
  // read off the dead before the sweep and released after it, as tp_clear
  // does for CPython's garbage; a release that reaches zero is an ordinary
  // teardown and may run user code. Without one (the standalone heap) the
  // edges are dropped with their owners.
  using ReleaseFn = void (*)(void* obj, uint8_t type_tag);
  void set_release_fn(ReleaseFn f) { release_fn_ = f; }

  // Predicate: does an object of this tag lack the i64 refcount slot at
  // offset 0? Traced-only values (Strings/StringViews) have content there,
  // not a refcount — reading it as one yields garbage. The RC-accounting
  // paths (compute_gc_refs and the GAP5 leak audit) use this to leave them
  // out of the reference-count arithmetic entirely; they are reclaimed by
  // the tracing mark-sweep, never by RC. Set by the JIT runtime; the
  // standalone heap (all refcounted) leaves it null (every tag has a slot).
  using NoRcFn = bool (*)(uint8_t type_tag);
  void set_no_rc_fn(NoRcFn f) { no_rc_fn_ = f; }
  bool counted(uint8_t type_tag) const {
    return !no_rc_fn_ || !no_rc_fn_(type_tag);
  }

  // Where a collection finds its roots.
  //
  // kConservative: the machine stack scanned word by word, plus the non-stack
  // tables. Sound — a reachable object is never freed — but a stale stack or
  // register word can keep garbage alive, so WHAT one collection reclaims is
  // not deterministic. The amortised backstop uses this: a threshold trip
  // only has to bound memory, and the scan is the cheaper pass.
  //
  // kRefcounts: CPython's gc_refs (collect_refs). An object whose refcount
  // exceeds the references the heap itself holds to it is a root; nothing is
  // read off the stack for a refcounted object. The reclaimed set is then a
  // function of the refcounts alone — the same on every lane and every run —
  // which is what lets a collection the program asks for (GC.stat) promise
  // that every orphaned resource unreachable at that call is finalized by it.
  // It walks every object's edges once more than the scan (~2.5x the cost at
  // 400k objects) and it trusts the refcounts to be exact: an over-counted
  // reference merely retains, an under-counted one frees a live object. That
  // exactness is what the whole suite under CULEBRA_GC_REFS=1 (every
  // collection refcount-seeded) + CULEBRA_GC_STRESS=1 tests.
  enum class Roots { kConservative, kRefcounts };

  // Full mark-sweep from the given roots. Returns objects reclaimed. MUST be
  // called directly on the mutator thread (the conservative scan walks this
  // thread's stack, and so does the traced-only seed of the refcount mode).
  // Non-moving. Every collection that scans the stack is entered here, and the
  // scan starts at this entry (scan_roots): the collector's own frames, below
  // it, hold no roots, only words they left unwritten.
  size_t collect(Roots roots = Roots::kConservative) {
    size_t freed = 0;
    enter([&] { freed = collect_entered(roots); });
    return freed;
  }

  // Where the stack scan of the collection under way starts (nullptr when
  // none was entered), for a test of what it covers.
  void* scan_low() const { return scan_low_; }

 private:
  // Runs f as the collection's entry: a nested collection (one a finalizer
  // starts) scans from its own, and the outer one's is back when it returns.
  template <class F>
  void enter(F&& f) {
    if (marking_) fail("a collection was started while marking");
    struct Call {
      Heap& heap;
      F& f;
      void* outer;
      ~Call() { heap.scan_low_ = outer; }
    } call{*this, f, scan_low_};
    with_callee_saves_pushed(
        [](void* p, void* sp) {
          auto& c = *static_cast<Call*>(p);
          c.heap.scan_low_ = sp;
          c.f();
        },
        &call);
  }

  // A walk of the registry and its marks. An object made during one could
  // rehash the table under it, and a collection started during one would
  // reset the marks it is setting, so both abort, in every build.
  struct Marking {
    Heap& heap;
    bool outer;
    explicit Marking(Heap& h) : heap(h), outer(h.marking_) { h.marking_ = true; }
    ~Marking() { heap.marking_ = outer; }
  };
  [[noreturn]] static void fail(const char* what) {
    std::fprintf(stderr, "gc: %s\n", what);
    std::abort();
  }

  size_t collect_entered(Roots roots) {
    if (!trace()) return collect_untraced(roots);
    const char* trigger = trace_trigger_ ? trace_trigger_ : "explicit";
    trace_trigger_ = nullptr;
    const size_t objects = objects_.size(), bytes = live_bytes_, n = trace_n_;
    const double t0 = monotonic_seconds();
    const size_t freed = collect_untraced(roots);
    // It ran: not deferred, paused or disabled. A count, since a drop that
    // collects again only reaches a paused collect_impl.
    if (trace_n_ != n) {
      if (trace_id_ == 0) {
        static std::atomic<int> heaps{0};
        trace_id_ = ++heaps;
      }
      const double t1 = monotonic_seconds();
      std::fprintf(stderr,
          "[gc-trace] heap=%d n=%zu t=%.4fs trigger=%s roots=%s "
          "pause=%.2fms mark=%.2fms objects=%zu->%zu bytes=%zu->%zu\n",
          trace_id_, trace_n_, t0, trigger, roots_name(roots), (t1 - t0) * 1e3,
          trace_mark_s_ * 1e3, objects, objects_.size(), bytes, live_bytes_);
    }
    return freed;
  }

  size_t collect_untraced(Roots roots) {
    if (never()) return 0;
    // wasm: a helper frame between VM frames may hold the only reference to
    // a live object in wasm locals the scan cannot reach — defer to the next
    // eligible safepoint poll instead (kDeferToSafepoint above). This gates
    // the explicit entry points (GC.stat) the same way as threshold trips.
    if constexpr (kDeferToSafepoint) {
      if (safepoint_unsafe_depth > 0) {
        request_pending(roots);
        return 0;
      }
    }
    if (seeds_from_refcounts(roots)) return collect_refs();
    // Experimental precise-only mode (Phase 3 dry-run): seed solely from the
    // precise roots (seed_nonstack_roots) with NO conservative stack scan. A
    // missing root frees a live object, so this is the brutal coverage test
    // for the precise roots mid-program; off by default.
    if (precise_only()) {
      return collect_impl([this](auto&& push) { seed_nonstack_roots(push); });
    }
    // Dev oracle: measure how much of the conservative live set the precise
    // roots already cover, then collect normally (conservative stays primary).
    if (oracle()) return collect_with_oracle();
    return collect_impl([this](auto&& push) { scan_roots(push); });
  }
  static bool seeds_from_refcounts(Roots roots) {
    return roots == Roots::kRefcounts || gc_refs_mode();
  }
  // The roots collect_untraced seeds from, for the trace.
  static const char* roots_name(Roots roots) {
    return seeds_from_refcounts(roots) ? "refcounts"
           : precise_only()            ? "precise"
                                       : "conservative";
  }

 public:
  // Mark from an EXPLICIT root set instead of scanning the stack. Used by
  // tests to validate mark+sweep deterministically (no conservative false
  // roots), and available to the runtime for precisely-rooted entry points.
  size_t collect_precise(const std::vector<void*>& roots) {
    return collect_impl([&roots](auto&& push) {
      for (void* r : roots) push(r);
    });
  }

  // GAP5 entry point. When CULEBRA_GC_LEAK_ABORT=1,
  // classify the heap for inflated-RC leaks and, if any survive, abort with
  // their birth sites. No-op otherwise (zero cost when off).
  //
  // The live set comes from the precise roots alone, never the machine stack,
  // so the verdict is the same on every build; that needs no culebra frame
  // open (`open_frames`), which is checked rather than trusted. Runs under
  // CULEBRA_GC_NEVER too: the audit does not itself reclaim.
  void maybe_audit_leaks(int64_t open_frames) {
    if (!leak_abort()) return;
    if (open_frames != 0) {
      std::fprintf(stderr,
          "[gc-leak-abort] audit asked for with %lld culebra frame(s) open; "
          "it is only sound at a quiescent point\n",
          (long long)open_frames);
      std::abort();
    }
    audit_inflated_rc();
  }

  // Quiescent-point invariant: every release-to-zero ran through to forget(),
  // so no teardown is pending. A stale entry would be harmless in itself (its
  // address becomes a permanent root: an over-retain), which is why only the
  // assert build checks it — a pop that misses means a release path skipped
  // its forget() or ran out of order with its parent's.
  void assert_quiescent() const {
    assert(dying_.empty() && "gc: a teardown never reached forget()");
  }
  ~Heap() { assert_quiescent(); }

 private:
  // Take `p` out of the registry and everything kept beside it, in one
  // probe: its header, or nullopt if it is not registered. Its memory is the
  // caller's to free.
  std::optional<GcHeader> unregister(void* p) {
    size_t slot = objects_.find_slot(p);
    if (slot == GcRegistry::kNpos) return std::nullopt;
    GcHeader h = objects_.header_at(slot);
    live_bytes_ -= h.size;
    if (h.flags & kFlagPinned) pins_.erase(p);
    objects_.erase_slot(slot);
    if (!birth_sites_.empty()) birth_sites_.erase(p);
    return h;
  }

  // GC_STRESS=1 collects on every allocation (SpiderMonkey gcZeal style) so a
  // missing root or a teardown bug surfaces immediately under the test suite.
  static bool stress() {
    static const bool s = std::getenv("CULEBRA_GC_STRESS") != nullptr;
    return s;
  }
  // CULEBRA_GC_ORACLE=1 reports precise-vs-conservative coverage per collect.
  static bool oracle() {
    static const bool s = std::getenv("CULEBRA_GC_ORACLE") != nullptr;
    return s;
  }
  // CULEBRA_GC_TRACE=1 prints a line per collection to stderr: what set it
  // off, how long the program stopped and how much of that was marking, and
  // the objects and bytes alive before and after (memory.md §6.6).
  static bool trace() {
    static const bool s = std::getenv("CULEBRA_GC_TRACE") != nullptr;
    return s;
  }
  // CULEBRA_GC_PRECISE_ONLY=1 drops the conservative stack scan (see collect()).
  static bool precise_only() {
    static const bool s = std::getenv("CULEBRA_GC_PRECISE_ONLY") != nullptr;
    return s;
  }
  // CULEBRA_GC_REFS=1 makes EVERY collection refcount-seeded, the threshold
  // and stress ones included (Roots::kRefcounts only covers the explicit
  // ones). This is the test axis for the refcounts' exactness, not a mode a
  // program would pick.
  static bool gc_refs_mode() {
    static const bool s = std::getenv("CULEBRA_GC_REFS") != nullptr;
    return s;
  }
  // CULEBRA_GC_NEVER=1 disables every collect (threshold and explicit). A
  // diagnostic discriminator for crashes: one that persists with collects off
  // cannot be a GC rooting/sweep problem — it is an RC over-release. This is
  // how the two reverted lazy-combinator "fixes" were shown to be refcount
  // bugs, not rooting gaps.
  static bool never() {
    static const bool s = std::getenv("CULEBRA_GC_NEVER") != nullptr;
    return s;
  }

  // Refcount-seeded cycle collection (CPython's gc_refs algorithm; the
  // Roots::kRefcounts mode). Roots are found from the reference counts the
  // compiler maintains, not by scanning the stack:
  //   1. gc_refs[o] = o's refcount (the i64 at offset 0 of every GC struct).
  //   2. For each object, walk its children and subtract one from each — this
  //      removes the references that live INSIDE the heap.
  //   3. Whatever refcount remains came from OUTSIDE the heap (a stack/register
  //      value, a global table, a borrow) — i.e. o is reachable from a root.
  //      Seed those (plus pinned) and let the shared core mark transitively.
  // Unmarked survivors are reachable only from each other = an unreferenced
  // cycle; the shared sweep reclaims them. RC already freed everything else.
  //
  // Safety rests on the same accuracy the deterministic-drop RC already needs:
  // enumerate_children must report each internal reference exactly as many
  // times as it is counted in the child's refcount (no over-report). An
  // UNDER-report or a too-high refcount only over-retains (safe); the danger
  // is over-subtraction, which the GC_STRESS + difftest gates catch.
  // Build the gc_refs table: each object's refcount (the i64 @ offset 0) minus
  // its internal (heap) in-edges. A positive residue means a reference from
  // OUTSIDE the heap (a root/borrow) still holds it. This edge accounting is
  // load-bearing and over-subtraction is the one unsafe direction (see the
  // collect_refs docblock), so both users — collect_refs (cycle collection) and
  // classify_leaks (leak diagnostics) — share this single construction.
  //
  // The table is indexed by registry slot, not keyed by address: a hash map
  // here cost a node allocation per object and a pointer chase per edge, and
  // was the bulk of a refs collect (80 ms vs 48 ms at 400k objects). One
  // scratch vector sized by capacity(), reused across collections.
  void compute_gc_refs() {
    Marking marking(*this);
    flag_dying();
    refs_residue_.assign(objects_.capacity(), 0);
    // One walk adds each object's count to its own slot and subtracts one
    // from each child's; the sum is the same whichever lands first.
    std::vector<void*> kids;
    objects_.for_each_slot([&](size_t i, void* o, GcHeader& h) {
      // Traced-only tags have no refcount at offset 0 (content lives there),
      // so they take no part in RC arithmetic — the tracing mark-sweep is
      // their sole reclaimer. Never seeded, their slot only ever goes down
      // from 0, so it fails the > 0 root test below. A String reached only
      // from a live container is still marked via children_fn during the
      // reachability walk.
      if (counted(h.type_tag))
        refs_residue_[i] += *reinterpret_cast<int64_t*>(o);  // refcount @ off 0
      if (!children_fn_ || h.flags & (kFlagDying | kFlagActive)) return;
      kids.clear();
      children_fn_(o, h.type_tag, kids);
      for (void* c : kids) {
        size_t ci = objects_.find_slot(c);
        if (ci != GcRegistry::kNpos) refs_residue_[ci]--;
      }
    });
  }

  // Seed every object whose residue says a reference from outside the heap holds it.
  template <class Cb>
  void seed_refs_roots(Cb&& push) {
    objects_.for_each_slot([&](size_t i, void* o, GcHeader&) {
      if (refs_residue_[i] > 0) push(o);
    });
  }

  size_t collect_refs() {
    if (gc_refs_diag()) collect_refs_diag();
    return collect_impl([this](auto&& push) {
      compute_gc_refs();
      seed_refs_roots(push);
      // Traced-only values (Strings/Views) carry no refcount to seed from and
      // can live purely on the stack, so the refcount seed above cannot root
      // them — freeing one still borrowed would crash. Seed them the way the
      // conservative collector does: a stack scan restricted to their tags.
      // Dead ones are still swept (the scan won't find them), so refs-mode
      // string reclamation matches conservative — leaving this experiment a
      // faithful RC-correctness test for the refcounted objects it targets.
      if (no_rc_fn_)
        scan_roots([&](void* o) {
          GcHeader* h = objects_.find(o);
          if (h && no_rc_fn_(h->type_tag)) push(o);
        });
    });
  }

  static bool gc_refs_diag() {
    static const bool s = std::getenv("CULEBRA_GC_REFS_DIAG") != nullptr;
    return s;
  }

  // GAP5 — loud leak detection. With
  // CULEBRA_GC_LEAK_ABORT=1, the teardown quiescent-point audit (see
  // maybe_audit_leaks) classifies the unreachable-but-refcount-reachable
  // objects; any *inflated-RC* one (a phantom +1 = a definite acyclic RC leak,
  // distinct from a benign cycle) is reported with its allocation backtrace and
  // the process aborts. This turns the backstop's silent masking into an
  // actionable crash at the birth site. Off by default: production keeps
  // reclaiming (a crash would be a DoS trade, §5-GAP5); this is the debug/CI
  // net. Enabling it auto-enables birth-site capture (see birth_tracking).
  static bool leak_abort() {
    static const bool s = std::getenv("CULEBRA_GC_LEAK_ABORT") != nullptr;
    return s;
  }

  // Record each object's allocation backtrace so leak_abort can name the birth
  // site. Costly (a backtrace() per adopt), so it is opt-in: on automatically
  // under leak_abort, or standalone via CULEBRA_GC_BIRTH_SITE for diagnostics.
  static bool birth_tracking() {
    static const bool s =
        leak_abort() || std::getenv("CULEBRA_GC_BIRTH_SITE") != nullptr;
    return s;
  }

  // Classify why gc_refs over-retains: mark the gc_refs-reachable set and the
  // set reachable from `live_seed`; every object gc_refs keeps that the seed
  // does not reach is a leak. Split them: an *inflated-RC* object (refcount
  // exceeds its counted internal references) carries a phantom +1 =
  // a definite acyclic RC leak; a *transitively-held* one (refcount == internal
  // count, gc_refs residue 0) is kept only via a retained-live ancestor — the
  // shape a benign reference cycle takes, not an RC bug. Fills `inflated` with
  // the former and `by_tag` with the per-type leak histogram; returns the total
  // leaked count. This is the zero-false-positive detector GAP5 makes loud.
  template <class Seed>
  size_t classify_leaks(std::vector<void*>& inflated, size_t by_tag[256],
                        int64_t& transitively_held, Seed&& live_seed) {
    compute_gc_refs();
    std::unordered_set<void*> refs_live, live;
    mark_reachable(refs_live, [this](auto&& push) { seed_refs_roots(push); });
    mark_reachable(live, live_seed);
    size_t leak = 0;
    transitively_held = 0;
    for (void* o : refs_live) {
      if (live.count(o)) continue;  // genuinely live — keep
      leak++;
      size_t i = objects_.find_slot(o);
      if (i != GcRegistry::kNpos) by_tag[objects_.header_at(i).type_tag]++;
      // The residue is refcount - internal; > 0 means external refs remain.
      if (i != GcRegistry::kNpos && refs_residue_[i] > 0)
        inflated.push_back(o);  // phantom +1 = RC leak
      else
        transitively_held++;  // via a retained-live ancestor
    }
    return leak;
  }

  // Print the leak classification (CULEBRA_GC_REFS_DIAG diagnostic).
  void collect_refs_diag() {
    std::vector<void*> inflated;
    size_t by_tag[256] = {0};
    int64_t transitively_held = 0;
    // Mid-program, so frames may hold live values: the stack is a root here.
    size_t leak = classify_leaks(inflated, by_tag, transitively_held,
                                 [this](auto&& push) { scan_roots(push); });
    std::fprintf(stderr,
        "[gc-refs-diag] heap=%zu leak=%lld "
        "(inflated_rc=%zu transitively_held=%lld) tags:",
        objects_.size(), (long long)leak, inflated.size(),
        (long long)transitively_held);
    for (int t = 0; t < 256; t++)
      if (by_tag[t]) std::fprintf(stderr, " %d=%zu", t, by_tag[t]);
    std::fprintf(stderr, "\n");
  }

  // GAP5 worker (call only via maybe_audit_leaks, at a quiescent safepoint).
  // Classify leaks; if any inflated-RC object survives — a definite acyclic RC
  // leak the backstop would otherwise silently reclaim — dump each one's type
  // and allocation birth site, then abort so the bug surfaces where it was
  // born. Benign cycles never trigger this (their residue is transitively-held,
  // not inflated).
  void audit_inflated_rc() {
    std::vector<void*> inflated;
    size_t by_tag[256] = {0};
    int64_t transitively_held = 0;
    // No frame is open (maybe_audit_leaks checked): a stack word could only be
    // a stale alias hiding a leak.
    classify_leaks(inflated, by_tag, transitively_held,
                   [this](auto&& push) { seed_nonstack_roots(push); });
    if (inflated.empty()) return;
    std::fprintf(stderr,
        "\n[gc-leak-abort] %zu inflated-RC object(s) detected — a phantom +1 "
        "the backstop would silently reclaim. This is a definite RC leak.\n",
        inflated.size());
    size_t shown = 0;
    for (void* o : inflated) {
      if (shown++ >= kMaxLeakReports) {
        std::fprintf(stderr, "  ... and %zu more (capped)\n",
                     inflated.size() - kMaxLeakReports);
        break;
      }
      GcHeader* h = objects_.find(o);
      std::fprintf(stderr, "\n  leak: obj=%p tag=%d refcount=%lld\n", o,
                   h ? h->type_tag : -1,
                   (long long)*reinterpret_cast<int64_t*>(o));
      auto it = birth_sites_.find(o);
      if (it == birth_sites_.end() || it->second.n == 0) {
        std::fprintf(stderr,
                     "    (no birth site — set CULEBRA_GC_BIRTH_SITE=1)\n");
        continue;
      }
      char** syms = backtrace_symbols(it->second.frames.data(), it->second.n);
      std::fprintf(stderr, "    born at:\n");
      for (int i = 0; i < it->second.n; i++)
        std::fprintf(stderr, "      %s\n", syms ? syms[i] : "?");
      std::free(syms);
    }
    std::fflush(stderr);
    std::abort();
  }

  // The non-stack root sources: registered global slots plus the runtime's
  // extra-roots enumerator (module/namespace tables, the VM stack, trait
  // impls, defer stack, exception carrier, effect aborts). This is the
  // conservative scan minus the machine-stack walk — the seed for precise
  // collection and for the teardown leak audit.
  template <class Cb>
  void seed_nonstack_roots(Cb&& cb) {
    for (void** slot : global_roots_) {
      if (slot && is_object(*slot)) cb(*slot);
    }
    if (extra_roots_fn_) {
      extra_roots_.clear();
      extra_roots_fn_(extra_roots_);
      for (void* o : extra_roots_) {
        if (is_object(o)) cb(o);
      }
    }
  }

  // Mark the reachable set from a seed into `live` (no sweep). Shared by the
  // oracle's two passes.
  template <class Seed>
  void mark_reachable(std::unordered_set<void*>& live, Seed&& seed) {
    Marking marking(*this);
    flag_dying();
    std::vector<void*> work, kids;
    auto push = [&](void* o) {
      if (objects_.find(o) && live.insert(o).second) work.push_back(o);
    };
    objects_.for_each([&](void* k, GcHeader& h) {
      if (h.flags & kRootFlags) push(k);
    });
    seed(push);
    while (!work.empty()) {
      void* o = work.back();
      work.pop_back();
      if (children_fn_) {
        kids.clear();
        children_fn_(o, objects_.find(o)->type_tag, kids);
        for (void* c : kids) push(c);
      }
    }
  }

  // Dev oracle: compute the conservative and precise reachable sets on the
  // same pre-sweep population, report the gap, then collect conservatively.
  // The "missed" count (reachable conservatively but not precisely) is an
  // upper bound on the real coverage gap: it also includes conservative
  // false positives (dead objects a stale stack word retains), so it
  // overstates rather than understates. Trending toward a small, stable
  // floor across development means the shadow stack covers the live set.
  size_t collect_with_oracle() {
    std::unordered_set<void*> precise, conserv;
    mark_reachable(precise, [this](auto&& push) { seed_nonstack_roots(push); });
    mark_reachable(conserv, [this](auto&& push) { scan_roots(push); });
    size_t missed = 0;
    for (void* o : conserv) {
      if (!precise.count(o)) missed++;
    }
    double covered = conserv.empty()
        ? 100.0
        : 100.0 * static_cast<double>(conserv.size() - missed) /
              static_cast<double>(conserv.size());
    std::fprintf(stderr,
        "[gc-oracle] heap=%zu conservative=%zu precise=%zu missed=%zu "
        "(%.1f%% precise-covered)\n",
        objects_.size(), conserv.size(), precise.size(), missed, covered);
    return collect_impl([this](auto&& push) { scan_roots(push); });
  }

  // Threshold-triggered collect, run from adopt(). Only fires once the runtime
  // has wired its callbacks (the standalone heap collects explicitly), and
  // adapts the next threshold to the post-collect live set to keep the
  // amortised cost ~constant while bounding peak RSS.
  static constexpr size_t kMinThreshold = 100000;
  static constexpr size_t kByteFloor = 4u * 1024 * 1024;
  void maybe_collect() {
    if (never() || !callbacks_wired_ || collect_paused_) return;
    ++alloc_since_collect_;
    // Two triggers, whichever fires first:
    //  - count-based (objects*16 amortization): tuned for RC-reclaimed heaps
    //    where the collector is only a reference-CYCLE backstop. What RC has
    //    freed since counts too: a cycle can hold what live_bytes_ does not
    //    see (an Array's buffer), in a heap that hardly grows.
    //  - bytes-based (classic tracing-GC growth factor): required for
    //    traced-only values (Strings) that RC never frees, so the collector
    //    is their sole reclaimer. The floor is low so that this one, not the
    //    count, paces a program that drops Strings.
    const char* tripped = alloc_since_collect_ >= collect_threshold_ ? "count"
                          : live_bytes_ >= byte_threshold_          ? "bytes"
                                                                    : nullptr;
    if (!tripped) return;
    if (trace()) trace_trigger_ = tripped;
    // wasm: never collect at the allocation site — the object just adopted
    // (and anything a helper holds only in wasm locals) is invisible to the
    // scan. Flag it; the VM's safepoint poll runs the collect.
    if constexpr (kDeferToSafepoint) {
      request_pending(Roots::kConservative);
      return;
    }
    collect_and_rearm();
  }

  // wasm: record a deferred collection. A refcount-seeded request is never
  // downgraded by a later threshold trip; the poll runs the stronger one.
  void request_pending(Roots roots) {
    collect_pending_ = true;
    if (roots == Roots::kRefcounts) pending_roots_ = roots;
  }

  // Run a collect and reset/re-arm the trigger state as one unit — shared by
  // the native inline path above and the wasm safepoint path, so a future
  // collect entry point cannot forget the re-arm half.
  void collect_and_rearm(Roots roots = Roots::kConservative) {
    collect_pending_ = false;
    pending_roots_ = Roots::kConservative;
    alloc_since_collect_ = 0;
    collect(roots);
    rearm_thresholds();
  }

  void rearm_thresholds() {
    // The backstop is only the reclaimer of reference CYCLES — RC frees
    // everything acyclic immediately and deterministically (now leak-free on
    // the normal path), so the whole-heap subtraction pass can run far less
    // often than the per-object allocation rate. Cycles accumulate slowly,
    // so amortise it over ~16× the live set:
    // a scalar-autograd profile spends ~19% in GC bookkeeping, and raising the
    // threshold from 2 to 16 recovers ~11% wall-clock on microgpt with the
    // heap staying bounded (RC reclaims the acyclic residue regardless). The
    // multiplier is tunable via CULEBRA_GC_MULT for the frequency/memory study.
    static const size_t mult = []() -> size_t {
      if (const char* m = std::getenv("CULEBRA_GC_MULT")) {
        int64_t v = std::atol(m);
        if (v > 0) return static_cast<size_t>(v);
      }
      return 16;
    }();
    collect_threshold_ =
        stress() ? 1 : std::max(kMinThreshold, objects_.size() * mult);
    // Let the heap grow by what the last mark had to read (classic tracing-GC
    // growth factor): the objects, or the buffers they own where those are
    // larger, which live_bytes_ leaves out.
    byte_threshold_ =
        live_bytes_ + std::max({kByteFloor, live_bytes_, buffer_bytes_});
  }

  // Copy the pending teardowns into their headers (see begin_teardown). A
  // flag stays set until forget() erases the entry with it.
  void flag_dying() {
    for (void* p : dying_)
      if (GcHeader* h = objects_.find(p)) h->flags |= kFlagDying;
    for (void* p : was_active_)
      if (GcHeader* h = objects_.find(p)) h->flags &= ~kFlagActive;
    was_active_ = active_;
    for (void* p : active_)
      if (GcHeader* h = objects_.find(p)) h->flags |= kFlagActive;
  }

  // Shared mark-sweep core. `seed(push)` supplies the initial roots.
  template <class Seed>
  size_t collect_impl(Seed&& seed) {
    if (collect_paused_) return 0;  // defer re-entrant/paused collects
    const double mark_t0 = trace() ? monotonic_seconds() : 0;
    // A marked object still to trace, with its tag: nothing runs between
    // its push and its pop that could change it.
    struct Grey {
      void* obj;
      uint8_t type_tag;
    };
    std::vector<Grey> work;
    std::vector<void*> kids;
    // `again` is the look after the finalizers ran: everything outside the
    // condemned set is then a root too, whether or not a root reaches it.
    auto mark_from_roots = [&](bool again) {
      Marking marking(*this);
      buffer_bytes_ = 0;
      flag_dying();
      auto push = [&](void* o) {
        GcHeader* h = objects_.find(o);
        if (h && !h->mark) {
          h->mark = 1;
          work.push_back({o, h->type_tag});
        }
      };
      // One walk clears the last marking's marks and marks the roots: pinned
      // and mid-teardown objects always. Nothing reads a mark in between.
      objects_.for_each([&](void* k, GcHeader& h) {
        h.mark = h.flags & kRootFlags || (again && !(h.flags & kFlagCondemned));
        if (h.mark) work.push_back({k, h.type_tag});
      });
      seed(push);
      while (!work.empty()) {
        Grey g = work.back();
        work.pop_back();
        if (children_fn_) {
          kids.clear();
          buffer_bytes_ += children_fn_(g.obj, g.type_tag, kids);
          for (void* c : kids) push(c);
        }
      }
    };
    mark_from_roots(false);
    if (trace()) {
      trace_mark_s_ = monotonic_seconds() - mark_t0;
      ++trace_n_;
    }

    // The condemned, and apart the ones among them that have a count: the
    // only ones with a `drop` to run or a counted reference to give back, and
    // most of the dead are Strings.
    std::vector<void*> dead;
    std::vector<Counted> counted_dead;
    objects_.for_each([&](void* k, GcHeader& h) {
      if (h.mark) return;
      h.flags |= kFlagCondemned;
      dead.push_back(k);
      if (counted(h.type_tag)) counted_dead.push_back({k, h.type_tag});
    });
    // Finalize before any sweep: every dead object is still intact, so a
    // drop body can safely touch its (equally dead) neighbours. The hook
    // runs user code — pause threshold collects.
    if (finalize_fn_ && !counted_dead.empty()) {
      bool ran;
      {
        CollectPause pause(*this);
        ran = finalize_fn_(counted_dead);
      }
      // A body that ran may have handed a dead object to the living: stored
      // `self`, or a child, or a String, which has no count to show for it —
      // in a live object, or in one it allocated, which no root may reach
      // and which this sweep leaves alone all the same. So whatever anything
      // outside the condemned set references is no longer condemned; it
      // stays, already finalized, with everything it references.
      if (ran) {
        mark_from_roots(true);
        std::erase_if(dead, [&](void* p) {
          GcHeader* h = objects_.find(p);
          if (h->mark) h->flags &= ~kFlagCondemned;
          return h->mark != 0;
        });
        std::erase_if(counted_dead, [&](const Counted& d) {
          return !(objects_.find(d.obj)->flags & kFlagCondemned);
        });
      }
    }

    // The references the dead hold on survivors, read while the dead are
    // intact (see set_release_fn).
    std::vector<Counted> orphaned;
    if (release_fn_ && children_fn_) {
      for (const Counted& d : counted_dead) {
        kids.clear();
        children_fn_(d.obj, d.type_tag, kids);
        for (void* c : kids) {
          GcHeader* h = objects_.find(c);
          if (h && !(h->flags & kFlagCondemned) && counted(h->type_tag))
            orphaned.push_back({c, h->type_tag});
        }
      }
    }

    // Sweep. With a runtime sweep_fn the object is a `new`d JIT struct:
    // de-register it (before delete, so a re-entrant lookup can't see it),
    // then run the buffer-teardown + delete. Without one (the standalone
    // heap) fall back to free_object's malloc/free + poison.
    for (void* p : dead) {
      if (sweep_fn_) {
        sweep_fn_(p, unregister(p)->type_tag);
      } else {
        free_object(p);
      }
    }

    // Each entry is a counted reference this function now holds, in a vector
    // no scan reads: a collect from a `drop` one of these releases runs must
    // not sweep the rest, so it waits.
    if (!orphaned.empty()) {
      CollectPause pause(*this);
      for (const Counted& e : orphaned) release_fn_(e.obj, e.type_tag);
    }
    // Nothing above holds a slot or a header past this point, and the scratch
    // by slot is read only inside a seed: it follows the table down here, as
    // a collection that never seeds from the refcounts again would leave it
    // (assign gives no memory back).
    objects_.shrink();
    if (refs_residue_.capacity() > objects_.capacity() * 2)
      std::vector<int64_t>().swap(refs_residue_);
    return dead.size();
  }

 public:

  // Conservatively scan the current thread's machine stack, from the entry of
  // the collection under way (registers pushed there) to the stack base, plus
  // the registered roots; call `cb(obj)` for each candidate root found.
  // Called outside a collection, it enters the same way first, so it finds
  // what a collection its caller started would. MUST run on the mutator
  // thread whose stack holds the live values.
  template <class Cb>
  void scan_roots(Cb&& cb) {
    if (!scan_low_) return enter([&] { scan_roots(cb); });
    scan_range(scan_low_, stack_base(), cb);
    // Conservative = the machine-stack walk above PLUS the non-stack roots.
    // Sharing seed_nonstack_roots keeps the conservative and precise seeds
    // from drifting apart as root sources are added.
    seed_nonstack_roots(cb);
  }

 private:
  // Scan [lo, hi) word-aligned, reporting any word that is a live object.
  //
  // The conservative read of every stack word is deliberately out of
  // bounds w.r.t. any single object: it walks across frames, padding, and
  // ASan's poisoned redzones. Exempt the function from AddressSanitizer
  // (the standard Boehm/Ruby trick) so that intentional scan doesn't trip
  // a stack-buffer-underflow; without it ASan aborts every JIT GC collect.
  template <class Cb>
  __attribute__((no_sanitize("address")))
  void scan_range(void* lo, void* hi, Cb&& cb) {
    auto a = reinterpret_cast<uintptr_t>(lo);
    auto b = reinterpret_cast<uintptr_t>(hi);
    if (a > b) std::swap(a, b);
    a = (a + sizeof(void*) - 1) & ~(uintptr_t)(sizeof(void*) - 1);  // align up
    for (auto w = a; w + sizeof(void*) <= b; w += sizeof(void*)) {
      void* candidate = *reinterpret_cast<void**>(w);
      if (is_object(candidate)) cb(candidate);
    }
  }


  // GAP5 birth-site side table (populated only under birth_tracking): the
  // captured allocation backtrace per live object, symbolized on a leak abort.
  // A side map keeps GcHeader at its load-bearing 8 bytes and costs nothing
  // when the feature is off.
  static constexpr int kBirthFrames = 12;
  static constexpr size_t kMaxLeakReports = 20;  // cap the abort dump
  struct BirthSite {
    std::array<void*, kBirthFrames> frames{};
    int n = 0;
  };
  std::unordered_map<void*, BirthSite> birth_sites_;

  GcRegistry objects_;
  std::unordered_map<void*, uint32_t> pins_;  // pin() counts, while nonzero
  std::vector<void**> global_roots_;
  std::vector<void*> extra_roots_;  // scratch reused across collections
  std::vector<void*> dying_;        // mid-teardown objects (begin_teardown)
  std::vector<void*> active_;       // objects with edges in flux (begin_active)
  std::vector<void*> was_active_;   // the ones the last collect flagged
  std::vector<int64_t> refs_residue_;  // compute_gc_refs, by registry slot
  ChildrenFn children_fn_ = nullptr;
  RootFn extra_roots_fn_ = nullptr;
  SweepFn sweep_fn_ = nullptr;
  FinalizeFn finalize_fn_ = nullptr;
  ReleaseFn release_fn_ = nullptr;
  NoRcFn no_rc_fn_ = nullptr;
  size_t live_bytes_ = 0;
  bool callbacks_wired_ = false;
  void* scan_low_ = nullptr;  // see enter
  bool marking_ = false;      // see Marking
  int collect_paused_ = 0;
  bool collect_pending_ = false;  // wasm safepoint flag (kDeferToSafepoint)
  Roots pending_roots_ = Roots::kConservative;  // what the pending poll runs
  size_t alloc_since_collect_ = 0;
  size_t collect_threshold_ = stress() ? 1 : kMinThreshold;
  size_t byte_threshold_ = kByteFloor;
  size_t buffer_bytes_ = 0;  // what the last mark's children_fn_ calls read
  // CULEBRA_GC_TRACE: the threshold that set off the next collect (null: a
  // direct collect() call), the last one's marking time, and how many have
  // run.
  const char* trace_trigger_ = nullptr;
  double trace_mark_s_ = 0;
  size_t trace_n_ = 0;
  int trace_id_ = 0;
};

}  // namespace culebra::gc
