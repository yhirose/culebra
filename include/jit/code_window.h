// Where JITLink puts one LLJIT's code and data: one reservation of address
// space, so every graph stays within the 2 GB the small code model reaches.
// On ELF each graph's .eh_frame reaches the first graph's (weak, shared)
// DW.ref.__gxx_personality_v0 with a 32-bit offset; mapped one by one, a
// graph linked after the program grew could land out of that reach.
// Windows keeps its code near the image instead (jit.h, NearImageMapper).
//
// LLVM alone, so tests/jit_code_window_test.cc includes it as is.
#pragma once

#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/MapperJITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/MemoryMapper.h>
#if LLVM_VERSION_MAJOR < 23
#if __has_include(<llvm/ExecutionEngine/Orc/SelfExecutorProcessControl.h>)
#include <llvm/ExecutionEngine/Orc/SelfExecutorProcessControl.h>
#else  // LLVM 20 declares it here
#include <llvm/ExecutionEngine/Orc/ExecutorProcessControl.h>
#endif
#endif
#include <llvm/Support/Error.h>
#include <llvm/Support/Process.h>

#include <cstddef>
#include <memory>

namespace culebra::code_window {

// Half the reach of a 32-bit PC-relative fixup. Every graph an LLJIT links in
// its life, reoptimized ones too, comes out of it: no code is freed before
// the LLJIT goes. Mapped read-write at the first graph, so it counts toward
// the address space at once; a page costs memory once a graph is written to
// it.
inline constexpr size_t kBytes = size_t(1) << 30;

// The in-process mapper, refusing a second reservation: one anywhere else
// would break the reach the window exists for.
class OneReservation : public llvm::orc::InProcessMemoryMapper {
 public:
  using InProcessMemoryMapper::InProcessMemoryMapper;

  // Called under MapperJITLinkMemoryManager's lock.
  void reserve(size_t bytes, OnReservedFunction on_reserved) override {
    if (reserved_)
      return on_reserved(llvm::make_error<llvm::StringError>(
          "the JIT's code window is full: this program's compiled code "
          "does not fit in one window of address space",
          llvm::inconvertibleErrorCode()));
    reserved_ = true;
    InProcessMemoryMapper::reserve(bytes, std::move(on_reserved));
  }

 private:
  bool reserved_ = false;
};

// Has `lb` link every graph into one window of `window` bytes, reserved at
// the first graph.
inline void use(llvm::orc::LLJITBuilder& lb, size_t window = kBytes) {
  using namespace llvm;
  auto manager = [window]() -> std::unique_ptr<jitlink::JITLinkMemoryManager> {
    return std::make_unique<orc::MapperJITLinkMemoryManager>(
        window, std::make_unique<OneReservation>(
                    cantFail(sys::Process::getPageSize())));
  };
#if LLVM_VERSION_MAJOR >= 23
  lb.setMemoryManagerCreator(
      [manager](orc::ExecutionSession&)
          -> Expected<std::unique_ptr<jitlink::JITLinkMemoryManager>> {
        return manager();
      });
#else
  // Before 23 the process control owns it. One of our own would turn on
  // LLJIT's concurrent compilation; the JIT compiles on the calling thread.
  lb.setExecutorProcessControl(cantFail(
      orc::SelfExecutorProcessControl::Create(nullptr, nullptr, manager())));
  lb.setSupportConcurrentCompilation(false);
#endif
}

}  // namespace culebra::code_window
