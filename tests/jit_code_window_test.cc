// Where the JIT puts its code (jit/code_window.h), with the builder set up as
// jit.h sets it up.
//
// 1. Two graphs linked with 3 GB mapped in between: an exception thrown in one
//    is caught in the other, and both lie in one window. On ELF they must:
//    JITLink's default memory manager put the second out of reach of the
//    first's DW.ref.__gxx_personality_v0 and failed its link.
// 2. A window too small for the second graph: on ELF its link fails with an
//    error that names the window, rather than reserving more space elsewhere;
//    on Mach-O a second window takes it, however far, and the exception is
//    caught all the same.
// 3. macOS arm64: the window fits a 300 MB hole beside the image, so calls
//    into the runtime stay in its 4 GB region.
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
#include <vector>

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

static Expected<orc::ExecutorAddr> link(orc::LLJIT& jit, const char* name,
                                        const char* ir) {
  auto ctx = std::make_unique<LLVMContext>();
  SMDiagnostic diag;
  auto mod = parseAssemblyString(ir, diag, *ctx);
  if (!mod) {
    diag.print(name, errs());
    std::exit(2);
  }
  cantFail(jit.addIRModule(
      orc::ThreadSafeModule(std::move(mod), std::move(ctx))));
  return jit.lookup(name);
}

// Two graphs, each with a landing pad, so each object has .eh_frame with a CIE
// naming the personality.
static Expected<orc::ExecutorAddr> link_thrower(orc::LLJIT& jit) {
  return link(jit, "thrower", R"(
@_ZTIi = external constant ptr
declare i32 @__gxx_personality_v0(...)
declare ptr @__cxa_allocate_exception(i64)
declare void @__cxa_throw(ptr, ptr, ptr)
define void @thrower() personality ptr @__gxx_personality_v0 {
entry:
  %e = call ptr @__cxa_allocate_exception(i64 4)
  store i32 42, ptr %e
  invoke void @__cxa_throw(ptr %e, ptr @_ZTIi, ptr null)
      to label %never unwind label %pad
never:
  unreachable
pad:
  %lp = landingpad { ptr, i32 } cleanup
  resume { ptr, i32 } %lp
}
)");
}

static Expected<orc::ExecutorAddr> link_catcher(orc::LLJIT& jit) {
  return link(jit, "catcher", R"(
@_ZTIi = external constant ptr
declare i32 @__gxx_personality_v0(...)
declare void @thrower()
declare ptr @__cxa_begin_catch(ptr)
declare void @__cxa_end_catch()
define i32 @catcher() personality ptr @__gxx_personality_v0 {
entry:
  invoke void @thrower() to label %ok unwind label %pad
ok:
  ret i32 0
pad:
  %lp = landingpad { ptr, i32 } catch ptr @_ZTIi
  %p = extractvalue { ptr, i32 } %lp, 0
  %v = call ptr @__cxa_begin_catch(ptr %p)
  %x = load i32, ptr %v
  call void @__cxa_end_catch()
  ret i32 %x
}
)");
}

static uint64_t distance(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

// Address space no graph may use.
static void* map_unusable(size_t bytes) {
  return mmap(nullptr, bytes, PROT_NONE,
              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
}

// Maps `bytes`, then fills the holes within 2 GB of `near`, the largest
// pieces first, so the OS's next mapping lies past what was mapped.
static void push_mappings_away(uint64_t near, size_t bytes) {
  map_unusable(bytes);
  for (size_t piece = size_t(64) << 20; piece >= kPage; piece /= 2) {
    for (;;) {
      void* p = map_unusable(piece);
      if (p == MAP_FAILED) break;
      if (distance(reinterpret_cast<uint64_t>(p), near) > uint64_t(1) << 31) {
        munmap(p, piece);
        break;
      }
    }
  }
}

// Links the two graphs into windows of `window` bytes with 3 GB mapped in
// between, runs the throw, and returns how far apart they lie.
static uint64_t catch_across_graphs(size_t window, const std::string& where) {
  auto jit = jit_with_window(window);
  auto thrower = link_thrower(*jit);
  if (!thrower) {
    check(false, "the first graph links, " + where + ": " +
                     toString(thrower.takeError()));
    return 0;
  }
  push_mappings_away(thrower->getValue(), size_t(3) << 30);
  auto catcher = link_catcher(*jit);
  if (!catcher) {
    check(false, "the second graph links after 3 GB were mapped, " + where +
                     ": " + toString(catcher.takeError()));
    return 0;
  }
  check(catcher->toPtr<int (*)()>()() == 42,
        "one graph catches what the other throws, " + where);
  return distance(thrower->getValue(), catcher->getValue());
}

static void graphs_share_a_window() {
  check(catch_across_graphs(cw::kBytes, "in one window") < cw::kBytes,
        "both graphs lie in one window");
}

#ifdef __APPLE__
static void a_full_window_is_followed_by_another() {
  check(catch_across_graphs(kPage, "in two windows") > uint64_t(1) << 31,
        "the second window lies beyond a 32-bit offset");
}
#else
static void a_full_window_says_so() {
  // One page: the first graph's reservation, rounded up to it, has no room
  // left for the second.
  auto jit = jit_with_window(kPage);
  // The link's own error goes to the session; the lookup only says the
  // symbol was not materialized.
  std::string reported;
  jit->getExecutionSession().setErrorReporter(
      [&](Error e) { reported += toString(std::move(e)) + "\n"; });
  if (auto first = link_thrower(*jit); !first) {
    check(false, "the first graph links: " + toString(first.takeError()));
    return;
  }
  auto second = link_catcher(*jit);
  if (second) {
    check(false, "the second graph is refused once the window is full");
    return;
  }
  consumeError(second.takeError());
  check(reported.find("code window is full") != std::string::npos,
        "the refusal names the window; got: " + reported);
}
#endif

#if defined(__APPLE__) && defined(__aarch64__)
// Leaves one 300 MB hole in the image's 4 GB region, a little under what a
// `culebra` process starts with (code_window.h), and reserves the window.
static void the_window_fits_beside_the_image() {
  constexpr size_t kHole = size_t(300) << 20, kFill = size_t(64) << 20;
  const auto region = [](const void* p) {
    return reinterpret_cast<uint64_t>(p) >> 32;
  };
  const auto image = region(reinterpret_cast<const void*>(&check));
  void* hole = map_unusable(kHole);
  check(region(hole) == image, "the image's region has room for the hole");
  std::vector<void*> fill;
  while (region(fill.emplace_back(map_unusable(kFill))) == image) {
  }
  munmap(hole, kHole);

  cw::Mapper mapper(kPage);
  mapper.reserve(cw::kBytes, [&](Expected<orc::ExecutorAddrRange> window) {
    if (!window) {
      check(false, "the window is reserved: " + toString(window.takeError()));
      return;
    }
    check(region(window->Start.toPtr<void*>()) == image &&
              region((window->End - 1).toPtr<void*>()) == image,
          "the window lies in the image's 4 GB region");
  });
  for (void* p : fill) munmap(p, kFill);
}
#endif

int main() {
  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
#if defined(__APPLE__) && defined(__aarch64__)
  the_window_fits_beside_the_image();  // first: the others map gigabytes
#endif
  graphs_share_a_window();
#ifdef __APPLE__
  a_full_window_is_followed_by_another();
#else
  a_full_window_says_so();
#endif
  if (failures) return 1;
  std::printf("jit_code_window_test OK\n");
  return 0;
}
