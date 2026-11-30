// The live-object registry (include/rt/gc.h's GcRegistry) on its own: how
// full it lets itself get, that births and deaths at a steady live count do
// not grow it, and that neither loses an entry.
//
//   clang++ -std=c++20 -O2 -Iinclude tests/rt_gc_registry.cc -o /tmp/gcr && /tmp/gcr

#include "rt/gc.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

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

  std::printf("rt_gc_registry: OK  (grown cap=%zu steady cap=%zu shrunk cap=%zu)\n",
              grown.capacity(), steady.capacity(), shrunk);
  return 0;
}
