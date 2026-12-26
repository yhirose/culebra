// The live-object registry (include/rt/gc.h's GcRegistry) on its own: how
// full it lets itself get, that births and deaths at a steady live count do
// not grow it, that neither loses an entry, and that addresses freed in slot
// order and handed out again do not pile up.
//
//   clang++ -std=c++20 -O2 -Iinclude tests/rt_gc_registry.cc -o /tmp/gcr && /tmp/gcr

#include "rt/gc.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using culebra::gc::GcHeader;
using culebra::gc::GcRegistry;

// A Release build compiles assert out, so the checks are spelled out.
static void check(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "rt_gc_registry: FAILED: %s\n", what);
  std::exit(1);
}

// The registry never reads through a key: any 16-aligned address will do.
static void* key(size_t i) {
  return reinterpret_cast<void*>(uintptr_t(0x100000000) + i * 16);
}
static GcHeader header(size_t i) {
  return GcHeader{0, 0, 0, 0, static_cast<uint32_t>(i)};
}

int main() {
  // --- never more than 5/8 full, at any size on the way up ---
  GcRegistry grown;
  for (size_t i = 0; i < 100000; i++) {
    grown.insert(key(i), header(i));
    check(grown.size() * 8 <= grown.capacity() * 5, "over 5/8 full");
  }
  check(grown.size() == 100000, "an insert was lost");

  // --- a steady live count: the dead's slots are taken back, not added to ---
  constexpr size_t kLive = 1000, kChurn = 200000;
  GcRegistry steady;
  for (size_t i = 0; i < kLive; i++) steady.insert(key(i), header(i));
  for (size_t i = kLive; i < kLive + kChurn; i++) {
    steady.insert(key(i), header(i));
    size_t slot = steady.find_slot(key(i - kLive));  // the oldest dies
    check(slot != GcRegistry::kNpos, "a live entry was not found");
    check(steady.header_at(slot).size == i - kLive, "an entry has another's header");
    steady.erase_slot(slot);
  }
  check(steady.size() == kLive, "the live count drifted");
  check(steady.capacity() <= 4096, "churn at a steady live count grew the table");

  // --- what is left is exactly the last kLive, each with its own header ---
  for (size_t i = 0; i < kChurn; i++)
    check(steady.find(key(i)) == nullptr, "a dead entry is still found");
  for (size_t i = kChurn; i < kChurn + kLive; i++) {
    GcHeader* h = steady.find(key(i));
    check(h && h->size == i, "a survivor was lost");
  }
  size_t walked = 0;
  steady.for_each([&](void*, GcHeader&) { walked++; });
  check(walked == kLive, "the walk and the count disagree");

  // --- shrink(): after a burst, the table sized for what is left ---
  constexpr size_t kBurst = 300000, kLeft = 1000;
  GcRegistry burst;
  for (size_t i = 0; i < kBurst; i++) burst.insert(key(i), header(i));
  const size_t peak = burst.capacity();
  for (size_t i = kLeft; i < kBurst; i++) burst.erase_slot(burst.find_slot(key(i)));
  check(burst.capacity() == peak, "a death resized the table");
  burst.shrink();
  const size_t shrunk = burst.capacity();
  check(shrunk * 16 <= peak, "shrink left the table near its peak");
  check(burst.size() == kLeft, "shrink lost or made an entry");
  // half of the 5/8 it may hold, at most: room to double before it grows
  check(burst.size() * 16 <= burst.capacity() * 5, "shrink left under half its room");
  for (size_t i = 0; i < kLeft; i++) {
    GcHeader* h = burst.find(key(i));
    check(h && h->size == i, "a survivor of the shrink was lost");
  }
  for (size_t i = kLeft; i < kLeft + 1000; i++)
    check(burst.find(key(i)) == nullptr, "a dead entry came back with the shrink");
  // and it grows again as any table does
  for (size_t i = kLeft; i < kBurst; i++) burst.insert(key(i), header(i));
  check(burst.size() == kBurst && burst.capacity() == peak, "growth after a shrink");
  for (size_t i = 0; i < kBurst; i += 997) {
    GcHeader* h = burst.find(key(i));
    check(h && h->size == i, "an entry was lost growing after a shrink");
  }

  // --- a table under four times what its entries call for is left alone: a
  // live count that swings does not rehash at every collection ---
  GcRegistry swing;
  for (size_t i = 0; i < 3000; i++) swing.insert(key(i), header(i));
  const size_t held = swing.capacity();
  for (size_t i = 1100; i < 3000; i++) swing.erase_slot(swing.find_slot(key(i)));
  swing.shrink();
  check(swing.capacity() == held, "shrink rehashed a table not far too large");
  GcRegistry empty;
  empty.shrink();
  check(empty.capacity() == 16 && empty.size() == 0, "shrink of an empty table");

  // --- a collection's cycle: the sweep frees in slot order, the table
  // shrinks, and the allocator hands out first what was freed last. The
  // births find no long run of taken slots ---
  constexpr size_t kPeak = 160000, kStay = 20000;
  std::mt19937_64 chance(7);  // the same on every platform, as the keys are
  GcRegistry cycle;
  for (size_t i = 0; i < kPeak; i++) cycle.insert(key(i), header(i));
  std::vector<void*> freed;
  cycle.for_each([&](void* k, GcHeader&) {
    if (chance() % kPeak >= kStay) freed.push_back(k);
  });
  for (void* k : freed) cycle.erase_slot(cycle.find_slot(k));
  cycle.shrink();
  const size_t room = cycle.capacity();
  check(room == 65536, "the cycle's table is not the size it is about");
  while ((cycle.size() + 1) * 8 < room * 5) {
    cycle.insert(freed.back(), header(0));
    freed.pop_back();
  }
  check(cycle.capacity() == room, "the births grew the table");
  size_t longest = 0, run = 0, next = 0;
  cycle.for_each_slot([&](size_t i, void*, GcHeader&) {
    run = i == next ? run + 1 : 1;
    next = i + 1;
    longest = std::max(longest, run);
  });
  // some 60 with a multiplier of its own; 20,000 with the larger table's
  check(longest < 200, "addresses freed together pile up in the shrunk table");

  std::printf("rt_gc_registry: OK  (grown cap=%zu steady cap=%zu shrunk cap=%zu)\n",
              grown.capacity(), steady.capacity(), shrunk);
  return 0;
}
