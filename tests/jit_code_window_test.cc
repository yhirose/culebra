// Every graph the JIT links within reach of every other (jit/code_window.h),
// with the builder set up as jit.h sets it up.
//
// 1. Two graphs with C++ exception handling, linked with 3 GB mapped in
//    between: JITLink's default memory manager put the second out of reach
//    of the first's DW.ref.__gxx_personality_v0 and failed its link.
// 2. A window too small for the second graph fails its link with an error
//    that names the window, rather than reserving more space elsewhere.
//
// Checks are explicit rather than `assert`: every lane builds Release.

#include "jit/code_window.h"

#include <llvm/AsmParser/Parser.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>

#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <string>

using namespace llvm;
namespace cw = culebra::code_window;

static int failures = 0;
static void check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

static const size_t kPage = cantFail(sys::Process::getPageSize());

static std::unique_ptr<orc::LLJIT> jit_with_window(size_t window) {
  orc::LLJITBuilder lb;
  cw::use(lb, window);
  auto jit = cantFail(lb.create());
  jit->getMainJITDylib().addGenerator(
      cantFail(orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
          jit->getDataLayout().getGlobalPrefix())));
  return jit;
}

// Links a function with a landing pad, so its object has .eh_frame with a
// CIE naming the personality, and returns its address. Never run.
static Expected<orc::ExecutorAddr> link(orc::LLJIT& jit,
                                        const std::string& name) {
  auto ctx = std::make_unique<LLVMContext>();
  const std::string ir = R"(
declare i32 @__gxx_personality_v0(...)
declare void @abort()
define void @)" + name + R"(() personality ptr @__gxx_personality_v0 {
entry:
  invoke void @abort() to label %ok unwind label %pad
ok:
  ret void
pad:
  %lp = landingpad { ptr, i32 } cleanup
  resume { ptr, i32 } %lp
}
)";
  SMDiagnostic diag;
  auto mod = parseAssemblyString(ir, diag, *ctx);
  if (!mod) {
    diag.print(name.c_str(), errs());
    std::exit(2);
  }
  cantFail(jit.addIRModule(
      orc::ThreadSafeModule(std::move(mod), std::move(ctx))));
  return jit.lookup(name);
}

static uint64_t distance(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

// Maps `bytes` of address space no graph may use, then fills the holes near
// `near` page by page, so the OS's next mapping lies past what was mapped.
static void push_mappings_away(uint64_t near, size_t bytes) {
  constexpr int kFlags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
  mmap(nullptr, bytes, PROT_NONE, kFlags, -1, 0);
  for (int i = 0; i < (1 << 16); ++i) {
    void* p = mmap(nullptr, kPage, PROT_NONE, kFlags, -1, 0);
    if (p == MAP_FAILED) break;
    if (distance(reinterpret_cast<uint64_t>(p), near) > (uint64_t(1) << 31)) {
      munmap(p, kPage);
      break;
    }
  }
}

static void graphs_stay_in_reach() {
  auto jit = jit_with_window(cw::kBytes);
  auto first = link(*jit, "first");
  if (!first) {
    check(false, "the first graph links: " + toString(first.takeError()));
    return;
  }
  push_mappings_away(first->getValue(), size_t(3) << 30);
  auto second = link(*jit, "second");
  if (!second) {
    check(false, "the second graph links after 3 GB were mapped: " +
                     toString(second.takeError()));
    return;
  }
  check(distance(first->getValue(), second->getValue()) < cw::kBytes,
        "both graphs lie in one window");
}

static void a_full_window_says_so() {
  // One page: the first graph's reservation, rounded up to it, has no room
  // left for the second.
  auto jit = jit_with_window(kPage);
  // The link's own error goes to the session; the lookup only says the
  // symbol was not materialized.
  std::string reported;
  jit->getExecutionSession().setErrorReporter(
      [&](Error e) { reported += toString(std::move(e)) + "\n"; });
  if (auto first = link(*jit, "first"); !first) {
    check(false, "the first graph links: " + toString(first.takeError()));
    return;
  }
  auto second = link(*jit, "second");
  if (second) {
    check(false, "the second graph is refused once the window is full");
    return;
  }
  consumeError(second.takeError());
  check(reported.find("code window is full") != std::string::npos,
        "the refusal names the window; got: " + reported);
}

int main() {
  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
  graphs_stay_in_reach();
  a_full_window_says_so();
  if (failures) return 1;
  std::printf("jit_code_window_test OK\n");
  return 0;
}
