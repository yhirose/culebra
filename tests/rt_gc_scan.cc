// Where the conservative stack scan reads (include/rt/gc.h): from the frame
// that entered the collector, registers pushed there, up to the stack base.
//
//   * Every callee-saved register the caller holds when it enters the
//     collector is read (V8's IteratePointersFindsCalleeSavedRegisters): an
//     object whose address only a register holds survives the collection.
//   * The collector's own frames are not read: a local of the frame that
//     calls collect() is at or above the scan's start, a local of a callback
//     the collector makes is below it.
//
// Failures exit 1 in every build (assert is compiled out of Release).
//
//   clang++ -std=c++20 -O2 -Iinclude tests/rt_gc_scan.cc -o /tmp/gcs && /tmp/gcs

#include "rt/gc.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using culebra::gc::Heap;

static void must(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "rt_gc_scan: FAILED: %s\n", what);
  std::exit(1);
}

// --- every callee-saved register -------------------------------------------

// rt_gc_call_with_callee_saved(inverted, fn, arg) calls fn(arg) with each
// callee-saved register set to ~inverted[i], so that the address it holds is
// nowhere else, and gives the caller its registers back. Written per ABI,
// since no C++ can place a value in a given register.
extern "C" void rt_gc_call_with_callee_saved(const uintptr_t* inverted,
                                             void (*fn)(void*), void* arg);

#if defined(__APPLE__)
#define RT_GC_SYM "_rt_gc_call_with_callee_saved"
#else
#define RT_GC_SYM "rt_gc_call_with_callee_saved"
#endif

#if defined(__x86_64__) && defined(_WIN64)
static const char* const kRegs[] = {
    "rbx",  "rbp",  "rdi",   "rsi",   "r12",   "r13",   "r14",   "r15",  "xmm6",
    "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"};
// rcx = inverted, rdx = fn, r8 = arg; 32 bytes of home space for the callee.
__asm__(
    ".text\n"
    ".globl " RT_GC_SYM "\n" RT_GC_SYM ":\n"
    "  push %rbp\n  push %rbx\n  push %rdi\n  push %rsi\n"
    "  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  sub $200, %rsp\n"
    "  movdqu %xmm6, 32(%rsp)\n  movdqu %xmm7, 48(%rsp)\n"
    "  movdqu %xmm8, 64(%rsp)\n  movdqu %xmm9, 80(%rsp)\n"
    "  movdqu %xmm10, 96(%rsp)\n  movdqu %xmm11, 112(%rsp)\n"
    "  movdqu %xmm12, 128(%rsp)\n  movdqu %xmm13, 144(%rsp)\n"
    "  movdqu %xmm14, 160(%rsp)\n  movdqu %xmm15, 176(%rsp)\n"
    "  mov %rdx, %rax\n"
    "  mov 0(%rcx), %rbx\n  not %rbx\n"
    "  mov 8(%rcx), %rbp\n  not %rbp\n"
    "  mov 16(%rcx), %rdi\n  not %rdi\n"
    "  mov 24(%rcx), %rsi\n  not %rsi\n"
    "  mov 32(%rcx), %r12\n  not %r12\n"
    "  mov 40(%rcx), %r13\n  not %r13\n"
    "  mov 48(%rcx), %r14\n  not %r14\n"
    "  mov 56(%rcx), %r15\n  not %r15\n"
    "  mov 64(%rcx), %r10\n  not %r10\n  movq %r10, %xmm6\n"
    "  mov 72(%rcx), %r10\n  not %r10\n  movq %r10, %xmm7\n"
    "  mov 80(%rcx), %r10\n  not %r10\n  movq %r10, %xmm8\n"
    "  mov 88(%rcx), %r10\n  not %r10\n  movq %r10, %xmm9\n"
    "  mov 96(%rcx), %r10\n  not %r10\n  movq %r10, %xmm10\n"
    "  mov 104(%rcx), %r10\n  not %r10\n  movq %r10, %xmm11\n"
    "  mov 112(%rcx), %r10\n  not %r10\n  movq %r10, %xmm12\n"
    "  mov 120(%rcx), %r10\n  not %r10\n  movq %r10, %xmm13\n"
    "  mov 128(%rcx), %r10\n  not %r10\n  movq %r10, %xmm14\n"
    "  mov 136(%rcx), %r10\n  not %r10\n  movq %r10, %xmm15\n"
    "  xor %r10d, %r10d\n"
    "  mov %r8, %rcx\n"
    "  call *%rax\n"
    "  movdqu 32(%rsp), %xmm6\n  movdqu 48(%rsp), %xmm7\n"
    "  movdqu 64(%rsp), %xmm8\n  movdqu 80(%rsp), %xmm9\n"
    "  movdqu 96(%rsp), %xmm10\n  movdqu 112(%rsp), %xmm11\n"
    "  movdqu 128(%rsp), %xmm12\n  movdqu 144(%rsp), %xmm13\n"
    "  movdqu 160(%rsp), %xmm14\n  movdqu 176(%rsp), %xmm15\n"
    "  add $200, %rsp\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n"
    "  pop %rsi\n  pop %rdi\n  pop %rbx\n  pop %rbp\n"
    "  ret\n");
#elif defined(__x86_64__)
static const char* const kRegs[] = {"rbx", "rbp", "r12", "r13", "r14", "r15"};
// rdi = inverted, rsi = fn, rdx = arg.
__asm__(
    ".text\n"
    ".globl " RT_GC_SYM "\n" RT_GC_SYM ":\n"
    "  push %rbp\n  push %rbx\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  sub $8, %rsp\n"
    "  mov %rsi, %rax\n"
    "  mov 0(%rdi), %rbx\n  not %rbx\n"
    "  mov 8(%rdi), %rbp\n  not %rbp\n"
    "  mov 16(%rdi), %r12\n  not %r12\n"
    "  mov 24(%rdi), %r13\n  not %r13\n"
    "  mov 32(%rdi), %r14\n  not %r14\n"
    "  mov 40(%rdi), %r15\n  not %r15\n"
    "  mov %rdx, %rdi\n"
    "  call *%rax\n"
    "  add $8, %rsp\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n  pop %rbx\n  pop %rbp\n"
    "  ret\n");
#elif defined(__aarch64__)
static const char* const kRegs[] = {
    "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28",
    "x29", "d8",  "d9",  "d10", "d11", "d12", "d13", "d14", "d15"};
// x0 = inverted, x1 = fn, x2 = arg. x29 is the frame pointer: the frame
// record the callee pushes keeps the value, as it does a caller's.
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl " RT_GC_SYM "\n" RT_GC_SYM ":\n"
    "  stp x29, x30, [sp, #-160]!\n"
    "  stp x19, x20, [sp, #16]\n  stp x21, x22, [sp, #32]\n"
    "  stp x23, x24, [sp, #48]\n  stp x25, x26, [sp, #64]\n"
    "  stp x27, x28, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n"
    "  stp d12, d13, [sp, #128]\n  stp d14, d15, [sp, #144]\n"
    "  mov x16, x1\n"
    "  ldr x19, [x0, #0]\n  mvn x19, x19\n"
    "  ldr x20, [x0, #8]\n  mvn x20, x20\n"
    "  ldr x21, [x0, #16]\n  mvn x21, x21\n"
    "  ldr x22, [x0, #24]\n  mvn x22, x22\n"
    "  ldr x23, [x0, #32]\n  mvn x23, x23\n"
    "  ldr x24, [x0, #40]\n  mvn x24, x24\n"
    "  ldr x25, [x0, #48]\n  mvn x25, x25\n"
    "  ldr x26, [x0, #56]\n  mvn x26, x26\n"
    "  ldr x27, [x0, #64]\n  mvn x27, x27\n"
    "  ldr x28, [x0, #72]\n  mvn x28, x28\n"
    "  ldr x29, [x0, #80]\n  mvn x29, x29\n"
    "  ldr x17, [x0, #88]\n  mvn x17, x17\n  fmov d8, x17\n"
    "  ldr x17, [x0, #96]\n  mvn x17, x17\n  fmov d9, x17\n"
    "  ldr x17, [x0, #104]\n  mvn x17, x17\n  fmov d10, x17\n"
    "  ldr x17, [x0, #112]\n  mvn x17, x17\n  fmov d11, x17\n"
    "  ldr x17, [x0, #120]\n  mvn x17, x17\n  fmov d12, x17\n"
    "  ldr x17, [x0, #128]\n  mvn x17, x17\n  fmov d13, x17\n"
    "  ldr x17, [x0, #136]\n  mvn x17, x17\n  fmov d14, x17\n"
    "  ldr x17, [x0, #144]\n  mvn x17, x17\n  fmov d15, x17\n"
    "  mov x17, #0\n"
    "  mov x0, x2\n"
    "  blr x16\n"
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n"
    "  ldp d12, d13, [sp, #128]\n  ldp d14, d15, [sp, #144]\n"
    "  ldp x19, x20, [sp, #16]\n  ldp x21, x22, [sp, #32]\n"
    "  ldp x23, x24, [sp, #48]\n  ldp x25, x26, [sp, #64]\n"
    "  ldp x27, x28, [sp, #80]\n"
    "  ldp x29, x30, [sp], #160\n"
    "  ret\n");
#else
#error "rt_gc_scan: no callee-saved register list for this target"
#endif

constexpr int kRegCount = sizeof(kRegs) / sizeof(kRegs[0]);

struct Needles {
  uintptr_t inverted[kRegCount];
  uintptr_t control;  // in no register: what nothing holds
};

// The objects, their addresses kept inverted only.
[[gnu::noinline]] static void make_needles(Heap& heap, Needles& n) {
  for (auto& v : n.inverted)
    v = ~reinterpret_cast<uintptr_t>(heap.alloc(16, 1));
  n.control = ~reinterpret_cast<uintptr_t>(heap.alloc(16, 1));
}

// The stack the collector's frames will take, cleared of what making the
// objects left there.
[[gnu::noinline]] static void wipe_stack() {
  volatile unsigned char pad[32 * 1024];
  for (auto& c : pad) c = 0;
}

static void collect_heap(void* heap) { static_cast<Heap*>(heap)->collect(); }

static void callee_saved_registers_are_read() {
  Heap heap;
  Needles n;
  make_needles(heap, n);
  wipe_stack();
  rt_gc_call_with_callee_saved(n.inverted, &collect_heap, &heap);
  // Else a stale word keeps what it likes, and a survivor below proves nothing.
  must(!heap.is_object(reinterpret_cast<void*>(~n.control)),
       "an object nothing holds survived");
  bool all = true;
  for (int i = 0; i < kRegCount; i++) {
    if (heap.is_object(reinterpret_cast<void*>(~n.inverted[i]))) continue;
    std::fprintf(stderr, "rt_gc_scan: an object only %s held was freed\n",
                 kRegs[i]);
    all = false;
  }
  must(all, "a callee-saved register was not read");
}

// --- the collector's own frames ----------------------------------------------

static Heap* g_heap;
static uintptr_t g_children_low, g_children_local;
static uintptr_t g_finalize_low, g_finalize_local, g_nested_low;

[[gnu::noinline]] static size_t children_probe(void*, uint8_t,
                                               std::vector<void*>&) {
  volatile int local = 0;
  g_children_low = reinterpret_cast<uintptr_t>(g_heap->scan_low());
  g_children_local = reinterpret_cast<uintptr_t>(&local);
  return 0;
}

[[gnu::noinline]] static bool finalize_probe(const std::vector<Heap::Counted>&) {
  volatile int local = 0;
  g_finalize_low = reinterpret_cast<uintptr_t>(g_heap->scan_low());
  g_finalize_local = reinterpret_cast<uintptr_t>(&local);
  g_heap->collect();  // nested: paused, but entered all the same
  g_nested_low = reinterpret_cast<uintptr_t>(g_heap->scan_low());
  return false;
}

// Objects no root reaches, for the finalizer to be handed.
[[gnu::noinline]] static void make_garbage(Heap& heap) {
  for (int i = 0; i < 64; i++) heap.alloc(16, 1);
}

[[gnu::noinline]] static void collector_frames_are_not_read() {
  Heap heap;
  g_heap = &heap;
  heap.set_children_fn(&children_probe);
  heap.set_finalize_fn(&finalize_probe);
  static void* root;  // traced, so the children callback runs
  root = heap.alloc(16, 1);
  heap.register_global_root(&root);
  make_garbage(heap);
  volatile int local = 0;
  heap.collect();
  const auto caller = reinterpret_cast<uintptr_t>(&local);
  must(g_children_low && g_finalize_low, "a callback did not run");
  must(g_children_low == g_finalize_low, "one collection, two starts");
  must(caller >= g_children_low,
       "a local of the frame that called collect() is not scanned");
  must(g_children_local < g_children_low,
       "a local of the children callback is scanned");
  must(g_finalize_local < g_finalize_low, "a local of the finalizer is scanned");
  must(g_nested_low == g_finalize_low,
       "a nested collection did not give the outer one its start back");
  must(heap.scan_low() == nullptr, "the start outlived the collection");
}

int main() {
  callee_saved_registers_are_read();
  collector_frames_are_not_read();
  std::printf("rt_gc_scan: OK (%d callee-saved registers read, collector frames not)\n",
              kRegCount);
  return 0;
}
