// Phase 0 standalone validation of the conservative mark-sweep
// (include/rt/gc.h). Two properties, tested at the right strength:
//
//   * mark+sweep is exact when roots are precise  -> collect_precise()
//     asserts the unreachable set is reclaimed deterministically.
//   * conservative collect() is SOUND but not complete -> it must never
//     free a reachable object, but MAY over-retain an unreachable one
//     (a stale stack/register word that looks like a pointer). So we only
//     assert "reachable survives" for collect(), never an exact count.
//
//   clang++ -std=c++20 -O2 -Iinclude tests/rt_gc_collect.cc -o /tmp/gcc && /tmp/gcc

#include "rt/gc.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using culebra::gc::GcHeader;
using culebra::gc::Heap;

struct Node {
  GcHeader h;
  void* kids[2];
};
static constexpr uint8_t kNodeTag = 1;

static size_t node_children(void* obj, uint8_t /*tag*/,
                            std::vector<void*>& out) {
  auto* n = static_cast<Node*>(obj);
  if (n->kids[0]) out.push_back(n->kids[0]);
  if (n->kids[1]) out.push_back(n->kids[1]);
  return 0;
}

static Node* new_node(Heap& h, void* k0 = nullptr, void* k1 = nullptr) {
  auto* n = static_cast<Node*>(h.alloc(sizeof(Node), kNodeTag));
  n->kids[0] = k0;
  n->kids[1] = k1;
  return n;
}

int main() {
  Heap heap;
  heap.set_children_fn(&node_children);

  // Reachable from `root`: R -> {A, D}, A -> B.  Orphans: X -> Y.
  Node* B = new_node(heap);
  Node* A = new_node(heap, B);
  Node* D = new_node(heap);
  Node* root = new_node(heap, A, D);
  Node* Y = new_node(heap);
  Node* X = new_node(heap, Y);
  void* Xp = X;
  void* Yp = Y;
  assert(heap.live_count() == 6);

  // --- deterministic mark+sweep from explicit roots = {root} ---
  size_t freed = heap.collect_precise({root});
  assert(freed == 2);  // X, Y (unreachable from root)
  assert(heap.live_count() == 4);
  assert(heap.is_object(root) && heap.is_object(A) && heap.is_object(B) &&
         heap.is_object(D));
  assert(!heap.is_object(Xp) && !heap.is_object(Yp));

  // idempotent: nothing else to free
  assert(heap.collect_precise({root}) == 0);

  // sever A -> B; B becomes unreachable and is reclaimed
  void* Bp = B;
  A->kids[0] = nullptr;
  assert(heap.collect_precise({root}) == 1);
  assert(!heap.is_object(Bp));
  assert(heap.live_count() == 3);  // root, A, D

  // --- conservative collect(): SOUNDNESS only (reachable must survive) ---
  Node* P = new_node(heap);
  Node* Q = new_node(heap, P);
  Node* root2 = new_node(heap, Q);
  heap.collect();  // may over-retain, must not free anything reachable
  assert(heap.is_object(root) && heap.is_object(A) && heap.is_object(D));
  assert(heap.is_object(root2) && heap.is_object(Q) && heap.is_object(P));
  assert(heap.live_count() >= 6);  // 6 reachable objects all survive

  // --- a finalizer hands a dead object to the living: that object stays,
  // with what it references, and the rest of the dead are still swept ---
  {
    Heap h2;
    h2.set_children_fn(&node_children);
    static Heap* heap2;
    static Node* live;
    static Node* taken;
    static Node* boxed;
    static void* box;
    static int finalize_calls;
    heap2 = &h2;
    live = new_node(h2);
    Node* kid = new_node(h2);
    taken = new_node(h2, kid);
    boxed = new_node(h2);
    void* gone = new_node(h2);
    finalize_calls = 0;
    h2.set_finalize_fn([](const std::vector<Heap::Counted>& dead) {
      finalize_calls++;
      assert(dead.size() == 4);  // taken, kid, boxed, gone
      live->kids[0] = taken;
      // Stored in an object the finalizer made, which no root reaches: this
      // sweep leaves that object alone, so what it references stays too.
      box = new_node(*heap2, boxed);
      return true;  // user code ran
    });
    assert(h2.collect_precise({live}) == 1);
    assert(finalize_calls == 1);
    assert(h2.is_object(taken) && h2.is_object(kid) && !h2.is_object(gone));
    assert(h2.is_object(box) && h2.is_object(boxed));

    // A pass that ran nothing is believed: the dead are swept as found.
    live->kids[0] = nullptr;
    h2.set_finalize_fn([](const std::vector<Heap::Counted>&) { return false; });
    assert(h2.collect_precise({live}) == 4);  // taken, kid, box, boxed
    assert(h2.live_count() == 1);
  }

  // --- the dead give back what they held on survivors: one release per
  // edge that leaves the dead set, none for an edge inside it ---
  {
    Heap h3;
    h3.set_children_fn(&node_children);
    static std::vector<void*> released;
    static Heap* heap3;
    static void* swept[2];
    heap3 = &h3;
    released.clear();
    Node* survivor = new_node(h3);
    Node* g1 = new_node(h3, survivor, survivor);
    Node* g2 = new_node(h3, g1, survivor);
    swept[0] = g1;
    swept[1] = g2;
    h3.set_release_fn([](void* o, uint8_t tag) {
      assert(tag == kNodeTag);
      // After the sweep: a release may run user code, which must find no
      // half-swept object.
      assert(!heap3->is_object(swept[0]) && !heap3->is_object(swept[1]));
      released.push_back(o);
    });
    assert(h3.collect_precise({survivor}) == 2);
    assert(released == std::vector<void*>(3, survivor));
    assert(h3.is_object(survivor));
  }

  // --- a collection leaves the registry sized for what survived it: a burst
  // of the short-lived does not hold its table for the life of the heap ---
  // (spelled out, not asserted: a Release build checks it too)
  {
    auto must = [](bool ok, const char* what) {
      if (ok) return;
      std::fprintf(stderr, "rt_gc_collect: FAILED: %s\n", what);
      std::exit(1);
    };
    constexpr size_t kBurst = 200000, kChain = 10;
    Heap h4;
    h4.set_children_fn(&node_children);
    Node* kept = nullptr;
    for (size_t i = 0; i < kChain; i++) kept = new_node(h4, kept);
    const size_t before = h4.registry_capacity();
    for (size_t i = 0; i < kBurst; i++) new_node(h4);
    const size_t peak = h4.registry_capacity();
    must(peak >= kBurst, "the burst did not grow the registry");
    must(h4.collect_precise({kept}) == kBurst, "the burst was not swept whole");
    must(h4.live_count() == kChain, "the chain lost or gained a node");
    must(h4.registry_capacity() <= before * 4,
         "the registry kept the burst's size");
    size_t walked = 0;
    for (Node* n = kept; n; n = static_cast<Node*>(n->kids[0])) {
      must(h4.is_object(n), "a survivor left the registry as it shrank");
      must(h4.header(n)->type_tag == kNodeTag && h4.header(n)->size == sizeof(Node),
           "a survivor has another's header");
      walked++;
    }
    must(walked == kChain, "the chain is not whole");
    // and it grows again as before
    for (size_t i = 0; i < kBurst; i++) new_node(h4);
    must(h4.live_count() == kChain + kBurst, "an insert after the shrink was lost");
    must(h4.collect_precise({kept}) == kBurst, "the second burst was not swept whole");

    // The scratch a collection seeded from the refcounts fills by slot goes
    // down with the table in that same collection: a heap seeded so once at
    // its peak, and conservatively ever after, does not keep the peak's. A
    // node's count is the i64 at its start: 2 holds it from outside the heap
    // whatever points at it, 0 leaves it to the sweep.
    auto counted = [](Node* n, int64_t rc) {
      std::memcpy(static_cast<void*>(n), &rc, sizeof rc);
      return n;
    };
    Heap h5;
    h5.set_children_fn(&node_children);
    Node* held = nullptr;
    for (size_t i = 0; i < kChain; i++) held = counted(new_node(h5, held), 2);
    for (size_t i = 0; i < kBurst; i++) counted(new_node(h5), 0);
    must(h5.collect(Heap::Roots::kRefcounts) == kBurst,
         "the refcounts did not sweep the burst whole");
    must(h5.live_count() == kChain && h5.is_object(held), "the held chain is not whole");
    must(h5.scratch_capacity() <= h5.registry_capacity() * 2,
         "the scratch by slot kept the burst's size");
  }

  // keep roots live to end so they're genuine roots during collect()
  asm volatile("" : : "r"(root), "r"(A), "r"(D), "r"(root2), "r"(Q), "r"(P)
               : "memory");
  std::printf("jit_gc collect: OK  (precise frees exact; conservative sound)\n");
  return 0;
}
