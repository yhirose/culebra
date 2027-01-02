#pragma once

#ifdef CULEBRA_JIT_ENABLED

// The value model, the extern "C" helpers and the front-end contract that
// this compiler and the VM executor both build on. Conservative backstop
// collector included from there too.
#include <rt/rt.h>

#include <frontend/module_loader.h>  // LoadedModule — the embedding entries' argument
#include <base/core_math.h>  // the C functions Math lowers to
#include <stdlib/preamble.h>  // baked_preambles — symbols every JITDylib defines
#include <vm/script_teardown.h>  // ScriptTeardownGuard, at the end of exec()
#include <base/exit_hooks.h>  // arm_exit_hook (Reoptimizer)
#include <base/os_compat.h>  // os_release_free_heap
#include <base/user_dirs.h>  // where the object cache goes

#include <atomic>
#include <chrono>  // time_phase (CULEBRA_JIT_TIME_PASSES)
#include <condition_variable>  // Reoptimizer's queue
#include <deque>
#include <filesystem>  // the object cache's directory
#include <map>  // trace_dwarf
#include <mutex>
#include <ranges>  // trace_table
#include <thread>  // Reoptimizer's compiler
#include <unordered_map>  // trace_dwarf

#include "llvm/ExecutionEngine/ObjectCache.h"
#include "llvm/ExecutionEngine/Orc/CompileUtils.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/OptimizationLevel.h"
#include "llvm/IR/PassTimingInfo.h"  // TimePassesHandler (CULEBRA_JIT_TIME_PASSES)
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/StandardInstrumentations.h"  // OptNoneInstrumentation
#include "llvm/Config/llvm-config.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/ADT/StringExtras.h"  // toHex (the object cache's keys)
#include "llvm/Support/BLAKE3.h"  // the digest of a module's text
#include "llvm/Support/LEB128.h"  // trace_table
#include "llvm/Support/Process.h"  // the object cache's temporary file names
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/xxhash.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/ADT/DepthFirstIterator.h"  // arith_versions
#include "llvm/Transforms/IPO/GlobalDCE.h"  // drop_unused_globals
#include "llvm/Transforms/Utils/BasicBlockUtils.h"  // settle_pad_release_tests
#include "llvm/Transforms/Utils/Local.h"  // settle_pad_release_tests
#include "llvm/Transforms/Utils/Cloning.h"  // snapshot_for_reoptimizing
#include "llvm/Transforms/Utils/ModuleUtils.h"  // nameUnamedGlobals
#include "llvm/ADT/EquivalenceClasses.h"  // split_into_parts
#include "llvm/ADT/MapVector.h"  // split_into_parts
#include "llvm/ADT/SmallSet.h"   // split_into_parts
#include "llvm/ADT/StringMap.h"  // split_into_parts
#include "llvm/ExecutionEngine/Orc/CompileUtils.h"  // SimpleCompiler
#include "llvm/IR/InstIterator.h"  // split_into_parts
#include "llvm/Bitcode/BitcodeReader.h"  // a snapshot, read back by Reoptimizer
#include "llvm/Bitcode/BitcodeWriter.h"  // a snapshot, written
#include "jit/trace_dwarf.h"  // an error's trace through the JIT's code
#include "jit/code_window.h"  // where JITLink puts the code
#include "jit/call_area_rule.h"  // the call area's rule, read off the IR

#ifdef _WIN32
#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"  // orc::absoluteSymbols
#include "llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h"  // RTDyld layer
#include "llvm/ExecutionEngine/SectionMemoryManager.h"  // JIT memory manager
#include "llvm/Support/Memory.h"  // sys::Memory / MemoryBlock (near-image mapper)
#include <cxxabi.h>  // __cxa_begin_catch / __cxa_end_catch / __cxa_rethrow
#include <unwind.h>  // _Unwind_Resume_or_Rethrow (the rethrow relay's exit)
// The mingw SEH personality has no public header; declare it to take its address
// for the absolute-symbol map (see define_windows_eh_symbols) and for the
// unwind-table fixup in WinSEHMemoryManager below.
extern "C" int __gxx_personality_seh0(...);
// libgcc's stack-probe helper. LLVM's X86 backend emits a call to `___chkstk_ms`
// in the prologue of any JIT'd function whose frame exceeds one page (4 KB) — a
// user method body reaches that once its args/ret-slot allocas add up — to touch
// the guard pages before moving %rsp. Like the EH entry points it lives in
// libgcc (excluded from export), so declare it to take its in-process address for
// the absolute-symbol map. Its real ABI is nonstandard (size in %rax, preserves
// all regs); this signature exists only to name the symbol for &-taking.
extern "C" void ___chkstk_ms();
#endif

// An error's trace through compiled code (TraceCode, rt/runtime.inc.h): the
// JIT's objects are read as jit/trace_dwarf.h says; here is where the runtime
// learns of them.

namespace culebra::trace_dwarf {

// A linked object as TraceCodeMap reads it: the calls at each return address,
// interned once. TraceCodeMap's lock serializes every call into it.
class TraceObject final : public TraceCode {
 public:
  explicit TraceObject(LinkedObject& code) : code_(code) {}

  void calls_at(uintptr_t pc, std::vector<TraceCode::Call>& out) override {
    auto [it, fresh] = cache_.try_emplace(pc);
    if (fresh) {
      calls_.clear();
      code_.calls_at(pc, calls_);
      for (const auto& c : calls_)
        it->second.push_back(
            c.library ? TraceCode::kLibraryCall
                      : TraceCode::Call{intern_trace_names(c.file, c.function),
                                        c.line, c.col, c.continues});
    }
    out.insert(out.end(), it->second.begin(), it->second.end());
  }

 private:
  LinkedObject& code_;
  std::vector<trace_dwarf::Call> calls_;
  std::unordered_map<uintptr_t, std::vector<TraceCode::Call>> cache_;
};

// What the JIT's linker tells of the code it places and lets go of, put in
// TraceCodeMap: each placed piece is a range of its own, so the ranges stay
// disjoint however a linker lays an object out.
class TraceCodeSink final : public Sink {
 public:
  static TraceCodeSink& get() {
    static auto* sink = new TraceCodeSink();  // raises may outlive statics
    return *sink;
  }
  void placed(LinkedObject& code) override {
    auto reader = std::make_unique<TraceObject>(code);
    for (const auto& p : code.placed())
      TraceCodeMap::get().add(reader.get(), static_cast<uintptr_t>(p.start),
                              static_cast<uintptr_t>(p.end));
    std::lock_guard lock(mu_);
    readers_[&code] = std::move(reader);
  }
  void removed(LinkedObject& code) override {
    std::unique_ptr<TraceObject> gone;
    {
      std::lock_guard lock(mu_);
      auto it = readers_.find(&code);
      if (it == readers_.end()) return;
      gone = std::move(it->second);
      readers_.erase(it);
    }
    TraceCodeMap::get().remove(gone.get());
  }

 private:
  std::mutex mu_;
  std::unordered_map<const LinkedObject*, std::unique_ptr<TraceObject>> readers_;
};

// `culebra build --error-trace`'s side: the table TraceTable spells
// (rt/runtime.inc.h), read off the program's objects. Each array is
// TraceTable's of the same name.
struct TraceTableData {
  std::vector<TraceTable::Fn> fns;
  std::vector<TraceTable::Block> blocks;
  std::vector<TraceTable::Call> calls;
  std::vector<TraceTable::Names> names;
  llvm::SmallVector<char, 0> rows;
  std::string strings;
};
// One of the program's objects, for trace_table: where it is, and its functions
// in the order of its `__culebra_trace_fns.<n>`, by the names it spells them
// with.
struct ProgramObject {
  std::string path;
  std::vector<std::string> fns;
};
// Returns the path of an object it cannot read, or nothing.
inline std::string trace_table(const std::vector<ProgramObject>& objects,
                               TraceTableData& out) {
  using namespace llvm;
  // Where in `table` the entry `e` is, put there the first time.
  auto intern = [](auto& seen, auto& table, const auto& e) {
    auto [it, fresh] = seen.try_emplace(e, static_cast<uint32_t>(table.size()));
    if (fresh) table.push_back(e);
    return it->second;
  };
  std::unordered_map<std::string, uint32_t> strings;
  auto str = [&](const std::string& s) {
    auto [it, fresh] =
        strings.try_emplace(s, static_cast<uint32_t>(out.strings.size()));
    if (fresh) out.strings.append(s).push_back('\0');
    return it->second;
  };
  std::map<TraceTable::Names, uint32_t> names;
  std::map<TraceTable::Call, uint32_t> calls;
  // The number of the innermost of `at`, 0 for none.
  auto number = [&](const std::vector<Call>& at) {
    uint32_t caller = 0;
    for (const auto& c : at | std::views::reverse) {
      const uint32_t who =
          c.library ? TraceTable::kNoNames
                    : intern(names, out.names,
                             TraceTable::Names{str(c.file), str(c.function)});
      caller = 1 + intern(calls, out.calls,
                          TraceTable::Call{
                              .names = who,
                              .line = static_cast<uint32_t>(c.line),
                              .col_flag = static_cast<uint32_t>(c.col) * 2 +
                                          (c.continues ? 1 : 0),
                              .caller = caller});
    }
    return caller;
  };
  raw_svector_ostream rows(out.rows);
  auto n_blocks = [&] { return static_cast<uint32_t>(out.blocks.size()); };
  std::vector<Call> at;
  auto add = [&](ObjectLines& lines, const std::string& name) {
    auto it = lines.syms.find(name);
    const bool found = it != lines.syms.end();
    out.fns.push_back({.size = found ? static_cast<uint32_t>(it->second.size) : 0,
                       .block = n_blocks()});
    if (!found) return;
    const auto& sym = it->second;
    uint32_t n = 0, last = 0, offset = 0;
    for (const auto& [addr, info] : lines.dw->getLineInfoForAddressRange(
             {sym.addr, sym.section}, sym.size)) {
      at.clear();
      trace_dwarf::calls_at(*lines.dw, {addr, sym.section}, at);
      const uint32_t call = number(at);
      if (n && call == last) continue;  // the row before says the same
      const auto here = static_cast<uint32_t>(addr - sym.addr);
      if (n++ % TraceTable::kBlockRows == 0) {
        out.blocks.push_back(
            {.offset = here, .rows = static_cast<uint32_t>(out.rows.size())});
        offset = here;
        last = 0;
      }
      const auto step = static_cast<int32_t>(call - last);
      encodeULEB128(here - offset, rows);
      encodeULEB128((static_cast<uint32_t>(step) << 1) ^
                        static_cast<uint32_t>(step >> 31),
                    rows);
      offset = here;
      last = call;
    }
  };
  for (const auto& object : objects) {
    auto buf = MemoryBuffer::getFile(object.path);
    auto lines = buf ? ObjectLines::read((*buf)->getMemBufferRef(),
                                         /*with_symbols=*/true)
                     : nullptr;
    if (!lines) return object.path;
    for (const auto& name : object.fns) add(*lines, name);
  }
  out.fns.push_back({.size = 0, .block = n_blocks()});
  out.blocks.push_back(
      {.offset = 0, .rows = static_cast<uint32_t>(out.rows.size())});
  return {};
}

}  // namespace culebra::trace_dwarf

namespace culebra {

// The bytecode VM's LLVM lowering (vm_lowering.h) reuses this compiler as its
// codegen context, so it is a JIT friend like JitExtension below. The compiler
// and executor it shares a bytecode with need nothing from here — they build
// on rt.h alone.
namespace vm {
struct Lowering;
}

#ifdef _WIN32
// RTDyld memory manager that registers Win64 unwind tables for JIT'd code, so a
// throw can unwind *through* a JIT frame in-process (reaching its defers and an
// outer catch). Without this the seh0 personality is emitted correctly but the
// OS SEH unwinder never learns the JIT'd frames exist: LLVM's RTDyld collects
// each object's `.pdata` (an array of RUNTIME_FUNCTION) and calls
// registerEHFrames(), but its in-process body is a Win64 no-op (llvm#24607). We
// override it to call RtlAddFunctionTable against the object's image base — the
// lowest section address, which all the `.pdata`/`.xdata` RVAs are relative to.
// This is the mingw/Itanium half of the old clang-interpreter Win64 example;
// culebra throws via __cxa_throw + __gxx_personality_seh0 (not MSVC
// _CxxThrowException), so none of that example's throw-record image-base fixup
// is needed.
//
// Reachability: the `.xdata` handler field and RtlAddFunctionTable's base are
// both 32-bit image-relative, so the whole thing only works when the JIT slab
// lands within 4 GB of the runtime's __gxx_personality_seh0. By default
// VirtualAlloc puts the slab in the low address space, gigabytes below the
// ASLR'd main image — the personality RVA can't reach it and the OS unwinder
// jumps into the slab instead. NearImageMapper (below) forces every page just
// under the main image so the RVA fits.
//
// Maps LLVM's page requests (SectionMemoryManager's default source) into a
// 2 GB window immediately below the main module, via VirtualAlloc2 with an
// address requirement. That keeps personality - slab_base positive and well
// under 4 GB, so RTDyld writes a correct ADDR32NB RVA and the OS computes the
// handler as slab_base + RVA == the real personality. Resolved dynamically so a
// mingw import lib without VirtualAlloc2, or a failed reservation, falls back to
// the default allocator (JIT still runs; that object just won't unwind).
class NearImageMapper : public llvm::SectionMemoryManager::MemoryMapper {
  using Purpose = llvm::SectionMemoryManager::AllocationPurpose;
  using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                         MEM_EXTENDED_PARAMETER*, ULONG);

 public:
  llvm::sys::MemoryBlock allocateMappedMemory(
      Purpose /*P*/, size_t NumBytes,
      const llvm::sys::MemoryBlock* const NearBlock, unsigned Flags,
      std::error_code& EC) override {
    static VirtualAlloc2Fn va2 = reinterpret_cast<VirtualAlloc2Fn>(
        ::GetProcAddress(::GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
    if (va2) {
      if (!low_) compute_window();
      const size_t gran = 0x10000;  // Windows allocation granularity
      size_t sz = (NumBytes + gran - 1) & ~(gran - 1);
      MEM_ADDRESS_REQUIREMENTS req{};
      req.LowestStartingAddress = reinterpret_cast<PVOID>(low_);
      req.HighestEndingAddress = reinterpret_cast<PVOID>(high_);
      req.Alignment = 0;
      MEM_EXTENDED_PARAMETER ep{};
      ep.Type = MemExtendedParameterAddressRequirements;
      ep.Pointer = &req;
      void* p = va2(nullptr, nullptr, sz, MEM_RESERVE | MEM_COMMIT,
                    to_win_prot(Flags), &ep, 1);
      if (p) {
        EC = std::error_code();
        return llvm::sys::MemoryBlock(p, sz);
      }
    }
    // No VirtualAlloc2, or the window is full: fall back to the OS default.
    return llvm::sys::Memory::allocateMappedMemory(NumBytes, NearBlock, Flags, EC);
  }
  std::error_code protectMappedMemory(const llvm::sys::MemoryBlock& Block,
                                      unsigned Flags) override {
    return llvm::sys::Memory::protectMappedMemory(Block, Flags);
  }
  std::error_code releaseMappedMemory(llvm::sys::MemoryBlock& M) override {
    return llvm::sys::Memory::releaseMappedMemory(M);
  }

 private:
  void compute_window() {
    auto base = reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));
    // Reserve strictly below the image base so every personality RVA is
    // positive; a 2 GB window keeps it comfortably under the 4 GB ADDR32NB cap.
    high_ = base - 1;  // module base is 64K-aligned, so this ends in 0xFFFF
    uintptr_t span = 0x80000000ull;
    low_ = base > span ? base - span : 0x10000;
  }
  static DWORD to_win_prot(unsigned f) {
    using M = llvm::sys::Memory;
    bool w = f & M::MF_WRITE, x = f & M::MF_EXEC, r = f & M::MF_READ;
    if (x) return w ? PAGE_EXECUTE_READWRITE : (r ? PAGE_EXECUTE_READ : PAGE_EXECUTE);
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
  }
  uintptr_t low_ = 0, high_ = 0;
};

inline NearImageMapper& near_image_mapper() {
  static NearImageMapper m;
  return m;
}

class WinSEHMemoryManager : public llvm::SectionMemoryManager {
 public:
  WinSEHMemoryManager() : llvm::SectionMemoryManager(&near_image_mapper()) {}

  uint8_t* allocateCodeSection(uintptr_t Size, unsigned Align, unsigned ID,
                               llvm::StringRef Name) override {
    uint8_t* p = SectionMemoryManager::allocateCodeSection(Size, Align, ID, Name);
    note_base(p);
    return p;
  }
  uint8_t* allocateDataSection(uintptr_t Size, unsigned Align, unsigned ID,
                               llvm::StringRef Name, bool RO) override {
    uint8_t* p =
        SectionMemoryManager::allocateDataSection(Size, Align, ID, Name, RO);
    note_base(p);
    return p;
  }
  // Addr points at the loaded `.pdata` section = a RUNTIME_FUNCTION array. We do
  // not chain to the base implementation: its in-process path feeds the block to
  // the DWARF __register_frame machinery, which would misread these COFF unwind
  // records. We keep our own list for teardown instead.
  void registerEHFrames(uint8_t* Addr, uint64_t /*LoadAddr*/,
                        size_t Size) override {
    auto* fns = reinterpret_cast<PRUNTIME_FUNCTION>(Addr);
    DWORD n = static_cast<DWORD>(Size / sizeof(RUNTIME_FUNCTION));
    if (n && image_base_ && ::RtlAddFunctionTable(fns, n, image_base_)) {
      registered_.push_back(fns);
      fixup_personality(fns, n);
    }
  }
  void deregisterEHFrames() override {
    for (auto* fns : registered_) ::RtlDeleteFunctionTable(fns);
    registered_.clear();
  }

 private:
  // RTDyld loads .xdata (with setProcessAllSections) but does not relocate the
  // exception-handler RVA inside each UNWIND_INFO — it keeps the object-file
  // placeholder, so the OS unwinder dispatches into the middle of .xdata and
  // crashes. Point every EH/UH handler at the real __gxx_personality_seh0. The
  // near-image mapper guarantees personality - image_base fits in the 32-bit
  // RVA. See the Win64 UNWIND_INFO layout: byte0 = Version:3|Flags:5, byte2 =
  // CountOfCodes, then that many 2-byte codes (padded to an even count),
  // immediately followed by the handler RVA when UNW_FLAG_[EU]HANDLER is set.
  void fixup_personality(PRUNTIME_FUNCTION fns, DWORD n) {
    const uintptr_t base = image_base_;
    const uint32_t rva = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(&__gxx_personality_seh0) - base);
    for (DWORD i = 0; i < n; ++i) {
      uint32_t unwind = reinterpret_cast<const uint32_t*>(&fns[i])[2];
      auto* ui = reinterpret_cast<uint8_t*>(base + unwind);
      if (!((ui[0] >> 3) & 0x3)) continue;  // no EH/UH handler on this frame
      uint8_t codes = ui[2];
      auto* handler =
          reinterpret_cast<uint32_t*>(ui + 4 + ((codes + 1) & ~1) * 2);
      DWORD old;
      if (::VirtualProtect(handler, sizeof(uint32_t), PAGE_READWRITE, &old)) {
        *handler = rva;
        DWORD tmp;
        ::VirtualProtect(handler, sizeof(uint32_t), old, &tmp);
      }
    }
  }
  void note_base(uint8_t* p) {
    if (!p) return;
    auto a = reinterpret_cast<uintptr_t>(p);
    if (!image_base_ || a < image_base_) image_base_ = a;
  }
  uintptr_t image_base_ = 0;
  std::vector<PRUNTIME_FUNCTION> registered_;
};
#endif  // _WIN32

// --- JIT compiler implementation ---

struct JIT {
  // The front-end analysis (FuncInfo: captures derived from resolve.h,
  // EH/defer flags) lives in fn_analysis.h, shared with the bytecode compiler
  // (docs/internals/vm.md §4); `analysis_` below holds this compilation's
  // instance and its accumulated results.

 private:
  struct Owned;  // defined below (the +1 ownership handle)

 public:
  // When inside a `try { ... }` region, points at the landingpad BB
  // that catches `CulebraException` for that region. Any call emitted
  // while this is non-null is emitted as `invoke` with this as the
  // unwind destination, so a user `throw` propagates back to the
  // nearest enclosing `try`. Nested try blocks save/restore.
  llvm::BasicBlock* current_lpad_ = nullptr;

  // Unified call-site emitter: `invoke` if inside a try, else `call`.
  // All JIT-generated call sites (runtime functions, user functions,
  // closures) go through this so user `throw` propagates uniformly.
  // A nounwind callee can never unwind, so it needs no landing-pad edge
  // even inside a try — emit it as a plain `call`.
  llvm::CallBase* emit_call(llvm::FunctionCallee callee,
                            llvm::ArrayRef<llvm::Value*> args,
                            const llvm::Twine& name = "") {
    auto* f = llvm::dyn_cast<llvm::Function>(callee.getCallee());
    bool may_throw = !f || !f->doesNotThrow();
    if (current_lpad_ && may_throw) {
      // Automatic unwind-temp window: spill the live Owned +1s around
      // this one invoke so the cleanup-pad chain releases them on a throw.
      auto armed = open_unwind_window();
      auto fn = builder_.GetInsertBlock()->getParent();
      auto contBB = llvm::BasicBlock::Create(ctx_, "call.cont", fn);
      auto inv =
          builder_.CreateInvoke(callee, contBB, current_lpad_, args, name);
      note_call_area_unwind(*inv);
      builder_.SetInsertPoint(contBB);
      // Stores only: this comes between the call and its window's clear of
      // the call area, before which the call area's rule allows no call.
      close_unwind_window(armed);
      return inv;
    }
    return builder_.CreateCall(callee, args, name);
  }

  // Call a runtime helper that returns a 16-byte JitValue BY VALUE, recovering
  // the result. On Win64 the C ABI (GCC) returns a 16-byte aggregate through a
  // hidden pointer passed as the first integer argument (RCX), but LLVM's
  // raw-IR `{i64,i64}` return is two-register — the two disagree, so every
  // argument shifts one slot and the callee reads garbage (tags come out
  // "Unknown", positions become junk). Match GCC by passing an explicit result
  // slot as a leading pointer argument and calling a void-returning form: the
  // slot lands in RCX exactly where GCC's implicit sret pointer goes, so the
  // remaining args line up. On SysV a 16-byte struct is returned in two
  // registers by both LLVM and GCC, so it's a plain value-returning call.
  llvm::Value* emit_value_call(llvm::FunctionCallee callee,
                               llvm::ArrayRef<llvm::Value*> args,
                               const llvm::Twine& name = "") {
#ifdef _WIN32
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto* origTy = callee.getFunctionType();
    std::vector<llvm::Type*> params;
    params.reserve(origTy->getNumParams() + 1);
    params.push_back(ptrTy);  // result slot (matches GCC's hidden sret ptr)
    params.insert(params.end(), origTy->param_begin(), origTy->param_end());
    auto* voidTy = llvm::FunctionType::get(builder_.getVoidTy(), params,
                                           origTy->isVarArg());
    // The slot is the frame's call result slot (CallArea), read and
    // cleared as the call returns.
    std::vector<llvm::Value*> newArgs;
    newArgs.reserve(args.size() + 1);
    newArgs.push_back(open_call_result());
    newArgs.insert(newArgs.end(), args.begin(), args.end());
    emit_call(llvm::FunctionCallee(voidTy, callee.getCallee()), newArgs);
    return take_call_result(name);
#else
    // No slot is handed here, but the result slot open around this call is
    // the same misuse as on Win64, where open_call_result reports it.
    note_result_slot_taken();
    return emit_call(callee, args, name);
#endif
  }

  // The terminator this block ends with, or null while it is still open.
  // Not `BasicBlock::getTerminator()`: LLVM 23 turned that into an asserting
  // accessor that returns the last instruction whatever it is (the nullable
  // form is the new `getTerminatorOrNull()`, absent before 23), so with
  // NDEBUG a `!getTerminator()` test read "already closed" for every open
  // block and the branch that should have closed it was never emitted.
  static llvm::Instruction* terminator_of(llvm::BasicBlock* bb) {
    return bb->empty() || !bb->back().isTerminator() ? nullptr : &bb->back();
  }

  // Close the current block — unless something inside it already did: an arm
  // that threw and left an `unreachable`, or a `br` an inner diamond emitted.
  // Every "terminate what I am sitting on" site goes through these two, so
  // the question above is asked in one place.
  void close_block(llvm::BasicBlock* dest) {
    if (!terminator_of(builder_.GetInsertBlock())) builder_.CreateBr(dest);
  }
  void close_block_unreachable() {
    if (!terminator_of(builder_.GetInsertBlock()))
      builder_.CreateUnreachable();
  }

  // Loop safepoint: inline a relaxed load of the process "wake" flag and a cold
  // branch to the throwing slow path. One byte load + one not-taken branch on the
  // hot path; the truth check (Ctrl+C vs per-isolate cancel) and the throw live
  // in the rarely-taken `culebra_runtime_safepoint`. The wake flag is set by both
  // a real Ctrl+C and a per-isolate cancel, so even a JIT isolate's tight loop —
  // whose only interrupt is its `core->interrupt`, invisible to inlined code — is
  // interruptible, mirroring the interpreter's per-iteration poll. The enclosing
  // function gets a personality via scan_eh_defer flagging loops as has_eh, so the
  // throw unwinds cleanly even with no try in scope.
  void emit_safepoint() {
    auto i8Ty = builder_.getInt8Ty();
    auto fn = builder_.GetInsertBlock()->getParent();
    auto gv = module_->getOrInsertGlobal("culebra_g_wake", i8Ty);
    auto ld = builder_.CreateLoad(i8Ty, gv, "wake");
    ld->setAtomic(llvm::AtomicOrdering::Monotonic);
    ld->setAlignment(llvm::Align(1));
    auto hit = builder_.CreateICmpNE(
        ld, llvm::ConstantInt::get(i8Ty, 0), "sigint.hit");
    auto slowBB = llvm::BasicBlock::Create(ctx_, "safepoint.slow", fn);
    auto contBB = llvm::BasicBlock::Create(ctx_, "safepoint.cont", fn);
    llvm::MDBuilder mdb(ctx_);
    builder_.CreateCondBr(hit, slowBB, contBB,
                          mdb.createBranchWeights(1, 1u << 20));
    builder_.SetInsertPoint(slowBB);
    // Throws Interrupted when still set; returns (rejoining the loop) if a
    // racing consumer already cleared the flag.
    emit_call(module_->getFunction(rt::safepoint), {});
    close_block(contBB);
    builder_.SetInsertPoint(contBB);
  }

  // Indirect-call overload (function pointer + explicit FunctionType).
  // Delegates to the FunctionCallee path: an indirect callee has no
  // Function* to query, so dyn_cast there fails and it always takes the
  // unwinding path inside a try — the behaviour this overload had directly.
  llvm::CallBase* emit_call(llvm::FunctionType* fty, llvm::Value* fnPtr,
                            llvm::ArrayRef<llvm::Value*> args,
                            const llvm::Twine& name = "") {
    return emit_call(llvm::FunctionCallee(fty, fnPtr), args, name);
  }

  // Re-raise from a pad that *handled* the exception — it called
  // `__cxa_begin_catch`, so the ABI's handler count is open and has to be
  // closed again before the exception travels on. The only such re-raise is
  // emit_lpad_classify's foreign arm; a cleanup pad never opens the exception
  // at all (see CleanupPad) and continues the unwind directly.
  //
  // The exception goes on as a cleanup region's does (emit_unwind_onward):
  // into `outerBody`, the enclosing region of the same function, or out of
  // the function when there is none.
  void emit_handler_rethrow(llvm::BasicBlock* outerBody) {
    auto rethrowFn = module_->getOrInsertFunction(
        "__cxa_rethrow", builder_.getVoidTy());
    auto fn = builder_.GetInsertBlock()->getParent();

    // `__cxa_rethrow` negates the exception's handler count and restarts the
    // unwind; the ABI closes the rethrowing handler on the rethrow's own
    // unwind edge, which is where this pad's `__cxa_begin_catch`
    // (emit_handler_prologue) is paired off. Same shape GCC emits for
    // `catch (...) { throw; }`. Without the pairing the count never returns to
    // zero, so libsupc++ never runs `_Unwind_DeleteException` and the
    // exception object is stranded. The `end_catch` belongs on this edge and
    // not at the receiving pad's head: that pad also collects ordinary invoke
    // edges, where ending a catch would discard a live exception.
    auto relayBB = llvm::BasicBlock::Create(ctx_, "rethrow.relay", fn);
    auto deadBB = llvm::BasicBlock::Create(ctx_, "rethrow.dead", fn);
    builder_.CreateInvoke(rethrowFn, deadBB, relayBB, {});
    builder_.SetInsertPoint(deadBB);
    builder_.CreateUnreachable();

    emit_landingpad(relayBB, "rethrow.exc", /*open=*/false);
    builder_.CreateCall(
        module_->getOrInsertFunction("__cxa_end_catch", builder_.getVoidTy()));
    // The exception is closed but still alive (a rethrown handler's end_catch
    // pops it without deleting), and in the exception slot as any landing
    // leaves it.
    emit_unwind_onward(outerBody);
  }

  // Hand the exception in the slot on from the end of a region: by a branch
  // into `outerBody`, the enclosing region's body in this function, or, when
  // there is none, out of the function by a re-raise (not a resume: every
  // landing pad is a catch-all, so phase 1 stopped at this frame; see
  // emit_landingpad). Re-raising into the encloser's landing instead would
  // cost a fresh two-phase raise for every region crossed, each stopping
  // again in this frame.
  void emit_unwind_onward(llvm::BasicBlock* outerBody) {
    if (outerBody) {
      builder_.CreateBr(outerBody);
      return;
    }
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    builder_.CreateCall(
        module_->getOrInsertFunction(rt_unwind_resume, builder_.getInt32Ty(),
                                     ptrTy),
        {builder_.CreateLoad(ptrTy, exception_slot(), "exc")});
    builder_.CreateUnreachable();
  }

  // Itanium-ABI unwinder entry the rethrow relay continues on (libgcc; the
  // same call `__cxa_rethrow` makes internally). Named once so the Windows
  // absolute-symbol table below and the emitter cannot drift apart.
  static constexpr const char* rt_unwind_resume = "_Unwind_Resume_or_Rethrow";

  // A nil-initialised entry-block slot for an in-flight `+1`: store the value
  // before a call that can throw and clear it (store nil) once the value is
  // handed on; a cleanup pad releases whatever it holds. Releasing nil is a
  // no-op, so that release is unconditional. The unwind-temp pool's slots
  // are such slots.
  llvm::Value* make_pending_guard() {
    auto fn = builder_.GetInsertBlock()->getParent();
    llvm::IRBuilder<> entryB(&fn->getEntryBlock(),
                             fn->getEntryBlock().begin());
    auto a = entryB.CreateAlloca(valueType_, nullptr, "build.guard");
    entryB.CreateStore(llvm::ConstantAggregateZero::get(valueType_), a);
    return a;
  }

  void clear_pending_guard(llvm::Value* guard) {
    builder_.CreateStore(llvm::ConstantAggregateZero::get(valueType_), guard);
  }

  // Release whatever a guard slot still holds, then nil it so an outer pad on
  // the same unwind chain no-ops. Slot is nil outside its window, and
  // releasing nil is a no-op, so this is unconditional at any cleanup site.
  void release_pending_guard(llvm::Value* guard) {
    emit_value_release(builder_.CreateLoad(valueType_, guard, "pending.temp"));
    clear_pending_guard(guard);
  }

  // Catch-all landingpad at `padBB`, leaving the insertion point there.
  // `open` says whether this pad takes the exception over: a pad that *ends*
  // the throw (emit_lpad_classify's handled arm, the iterator dispose
  // swallow) opens it with `__cxa_begin_catch` and owes exactly one
  // `__cxa_end_catch`; a pad that only cleans up and hands the throw on does
  // not (CleanupPad), so the ABI's handler count reaches the real handler
  // untouched and the exception object is freed exactly once.
  //
  // `replaces` is the third kind: a pad inside a cleanup region, reached by a
  // `defer` that threw while the region was carrying an exception. The one it
  // was carrying ends here — opened and closed on the spot, which is what
  // frees it — and the region carries the new one from now on.
  llvm::LandingPadInst* emit_landingpad(llvm::BasicBlock* padBB,
                                        const char* name, bool open,
                                        bool replaces = false) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    builder_.SetInsertPoint(padBB);
    auto lpadTy = llvm::StructType::get(ptrTy, builder_.getInt32Ty());
    auto lpad = builder_.CreateLandingPad(lpadTy, 1, name);
    // Catch-all rather than `cleanup`: phase 1 stops at the innermost pad, so
    // `defer` and `drop` run even for a throw nothing catches — the guarantee
    // docs/language.md makes — instead of depending on a handler further out.
    lpad->addClause(llvm::ConstantPointerNull::get(ptrTy));
    auto excPtr = builder_.CreateExtractValue(lpad, {0});
    if (open) {
      builder_.CreateCall(
          module_->getOrInsertFunction("__cxa_begin_catch", ptrTy, ptrTy),
          {excPtr});
    } else {
      if (replaces) {
        emit_open_exception();
        builder_.CreateCall(module_->getOrInsertFunction(
            "__cxa_end_catch", builder_.getVoidTy()));
      }
      builder_.CreateStore(excPtr, exception_slot());
    }
    return lpad;
  }

  // A pad that handles the exception: opens it, and owes an `__cxa_end_catch`
  // on every path out (emit_handler_rethrow provides it for the re-raising one).
  llvm::LandingPadInst* emit_handler_prologue(llvm::BasicBlock* padBB,
                                              const char* name) {
    return emit_landingpad(padBB, name, /*open=*/true);
  }


  // Take over the exception a cleanup pad stored (emit_landingpad's
  // `open=false` arm) so the classification below can end the throw. The VM
  // lowering's try scopes run their scope cleanup between the two, which is
  // why the pad head and the classification are separable here.
  void emit_open_exception() {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    builder_.CreateCall(
        module_->getOrInsertFunction("__cxa_begin_catch", ptrTy, ptrTy),
        {builder_.CreateLoad(ptrTy, exception_slot(), "exc")});
  }

  // emit_lpad_classify's second half, from the current insertion point with
  // the exception already open.
  void emit_classify_tail(llvm::BasicBlock* foreignTarget,
                          llvm::Value* depthSlot, llvm::Value* caughtSlot,
                          llvm::BasicBlock* handlerBB) {
    auto fn = builder_.GetInsertBlock()->getParent();
    builder_.CreateCall(module_->getOrInsertFunction(
        "culebra_runtime_try_translate", builder_.getVoidTy()));
    auto flagVal = builder_.CreateCall(
        module_->getOrInsertFunction("culebra_runtime_get_is_throw",
                                     builder_.getInt8Ty()),
        {}, "is_throw");
    auto isOurs = builder_.CreateICmpNE(flagVal, builder_.getInt8(0));
    auto handleBB = llvm::BasicBlock::Create(ctx_, "lpad.handle", fn);
    auto foreignBB = llvm::BasicBlock::Create(ctx_, "lpad.foreign", fn);
    builder_.CreateCondBr(isOurs, handleBB, foreignBB);

    builder_.SetInsertPoint(foreignBB);
    emit_handler_rethrow(foreignTarget);

    builder_.SetInsertPoint(handleBB);
    builder_.CreateCall(module_->getOrInsertFunction(
        "culebra_runtime_clear_is_throw", builder_.getVoidTy()));
    builder_.CreateCall(
        module_->getOrInsertFunction("__cxa_end_catch", builder_.getVoidTy()));
    builder_.CreateCall(
        module_->getOrInsertFunction(rt::recursion_restore,
                                     builder_.getVoidTy(),
                                     builder_.getInt64Ty()),
        {builder_.CreateLoad(builder_.getInt64Ty(), depthSlot, "rec.d")});
    auto tagVal = builder_.CreateCall(
        module_->getOrInsertFunction("culebra_runtime_get_thrown_tag",
                                     builder_.getInt8Ty()),
        {}, "exc.tag");
    auto dataVal = builder_.CreateCall(
        module_->getOrInsertFunction("culebra_runtime_get_thrown_data",
                                     builder_.getInt64Ty()),
        {}, "exc.data");
    builder_.CreateStore(make_value(tagVal, dataVal), caughtSlot);
    builder_.CreateBr(handlerBB);
  }

  // C++ personality routine for this module's target. Windows (mingw) uses the
  // SEH personality `__gxx_personality_seh0` with the *same* Itanium-shaped
  // landingpad IR the rest of the JIT emits — only the personality name differs
  // (confirmed on the real mingw LLVM: landingpad+seh0 lowers to COFF EH tables
  // that interoperate with libstdc++/libgcc; MSVC funclets are NOT needed since
  // culebra links libstdc++, not the MSVC STL). Every other target uses v0.
  // Read from the module's target triple — set before any emission in every
  // codegen entry (JIT exec, AOT build_object) — so a cross-compiled Windows
  // object also gets seh0.
  llvm::Constant* get_personality_fn() {
    auto fty = llvm::FunctionType::get(builder_.getInt32Ty(), {}, true);
    const char* name = module_->getTargetTriple().isOSWindows()
                           ? "__gxx_personality_seh0"
                           : "__gxx_personality_v0";
    auto callee = module_->getOrInsertFunction(name, fty);
    return llvm::cast<llvm::Constant>(callee.getCallee());
  }

  // AArch64's early if-conversion speculates a small `if` arm into fcsel
  // whatever the branch's odds, and an arm that assigns a loop-carried
  // Float then puts fcmp+fcsel on the loop's critical path (the scalars
  // row of tools/bench/vector_loop.cul; the Vector2 row's arm is too big
  // to convert and never paid it). x86 does not run the pass by default,
  // and neither does the generic CPU that AOT compiles for — the call
  // from the AOT path keeps the two from diverging if that changes.
  //
  // A flat script is one function whose entry-block values (the thread
  // state, the owned-stack pointer, the top-level slots) live across all of
  // it, and the register coalescer joins every call site's copy of those
  // against that whole interval — 42% of a `--jit` start on a large test
  // file (docs/internals/vm.md §7, with the numbers). The threshold is
  // LLVM's own bound on how many times such an interval is joined;
  // process-wide like the ifcvt knob, so `culebra build` allocates under it
  // too.
  //
  // One table for what is set and for what backend_identity says was set: a
  // cached object is keyed by the settings it was compiled under, so a knob
  // added here is in the key by being here.
  struct BackendKnob {
    const char* name;
    bool is_bool;
    unsigned value;
  };
  static constexpr BackendKnob kBackendKnobs[] = {
      {"aarch64-enable-early-ifcvt", true, 0},
      {"large-interval-freq-threshold", false, 16},
  };
  static void tune_backend() {
    auto& opts = llvm::cl::getRegisteredOptions();
    for (const auto& k : kBackendKnobs) {
      auto it = opts.find(k.name);
      if (it == opts.end()) continue;
      if (k.is_bool)
        static_cast<llvm::cl::opt<bool>*>(it->second)->setValue(k.value != 0);
      else
        static_cast<llvm::cl::opt<unsigned>*>(it->second)->setValue(k.value);
    }
  }

  // Process-wide LLVM target init. Concurrent callers race on the
  // built-in target registry, so guard with std::call_once. Each
  // JIT::run() goes through this before touching ORC.
  static void ensure_native_target_init() {
    static std::once_flag flag;
    std::call_once(flag, []() {
      llvm::InitializeNativeTarget();
      llvm::InitializeNativeTargetAsmPrinter();
      tune_backend();
    });
  }

  // Cross-compile target init. With CULEBRA_LLVM_ALL_TARGETS the driver
  // links every LLVM backend (~31 MB) and registers them all so that
  // `culebra build --target=<triple>` accepts any triple. Without the
  // option the driver only links Native + WebAssembly (default), so
  // only those two are registered here. Lazy + idempotent; only the
  // AOT path pays this cost.
  static void ensure_all_targets_init() {
    static std::once_flag flag;
    std::call_once(flag, []() {
#ifdef CULEBRA_LLVM_ALL_TARGETS
      llvm::InitializeAllTargetInfos();
      llvm::InitializeAllTargets();
      llvm::InitializeAllTargetMCs();
      llvm::InitializeAllAsmPrinters();
      llvm::InitializeAllAsmParsers();
#else
      llvm::InitializeNativeTarget();
      llvm::InitializeNativeTargetAsmPrinter();
      llvm::InitializeNativeTargetAsmParser();
      LLVMInitializeWebAssemblyTargetInfo();
      LLVMInitializeWebAssemblyTarget();
      LLVMInitializeWebAssemblyTargetMC();
      LLVMInitializeWebAssemblyAsmPrinter();
      LLVMInitializeWebAssemblyAsmParser();
#endif
      tune_backend();
    });
  }

  // On-disk cache for compiled native objects (CULEBRA_JIT_CACHE). Two keys
  // lead to an object, each made of exactly what the stage it lets a run skip
  // would have read:
  //
  //   the object key   the optimized module's text, with backend_identity —
  //                    the LLVM this binary carries, the host CPU, the
  //                    backend's settings. A hit skips the backend, and holds
  //                    for any build that hands this module to this backend:
  //                    whatever the lowering, the runtime or the IR pipeline
  //                    were changed to do is in the text.
  //   the source key   the module as lowered, with the stages' settings and
  //                    this very binary (source_key_for). It names the object
  //                    keys the program came to, one per part, so a hit skips
  //                    the IR pipeline as well — for the binary that wrote it
  //                    and no other.
  //
  // Per-step throughput is unaffected either way: a cached object is the
  // byte-identical code a cold start compiles.
  static constexpr const char* kCacheKeyTag = "culebra#";

  class FileObjectCache : public llvm::ObjectCache {
   public:
    explicit FileObjectCache(std::string dir) : dir_(std::move(dir)) {
      std::error_code ec;
      std::filesystem::create_directories(dir_, ec);
      if (const char* mb = std::getenv("CULEBRA_JIT_CACHE_MAX_MB"))
        max_bytes_ = std::strtoull(mb, nullptr, 10) * 1024 * 1024;
    }
    // Only a keyed name is an entry; a module still under its plain
    // name passes the cache by.
    static bool is_key(llvm::StringRef name) {
      return name.starts_with(kCacheKeyTag);
    }
    // The compile layer's half: a module named by its object key (keyed_object)
    // stores what the backend made of it.
    void notifyObjectCompiled(const llvm::Module* m,
                              llvm::MemoryBufferRef obj) override {
      store(m->getModuleIdentifier(), obj.getBuffer());
      trim_if_due();
    }
    void store(llvm::StringRef object_key, llvm::StringRef object) {
      if (!is_key(object_key)) return;
      write(path(object_key, ".o"), object);
    }
    std::unique_ptr<llvm::MemoryBuffer> getObject(
        const llvm::Module* m) override {
      return object(m->getModuleIdentifier());
    }
    // The object stored under `object_key`, or null.
    std::unique_ptr<llvm::MemoryBuffer> object(llvm::StringRef object_key) {
      return entry(object_key, ".o");
    }
    // What was kept under `key` (an object key, a source key, or
    // program_key) with `ext`, or null. A hit is touched: eviction goes by
    // age, and an entry every run reads is not the oldest.
    std::unique_ptr<llvm::MemoryBuffer> entry(llvm::StringRef key,
                                              const char* ext) {
      if (!is_key(key)) return nullptr;
      auto p = path(key, ext);
      auto buf = llvm::MemoryBuffer::getFile(p, /*IsText=*/false);
      if (!buf) return nullptr;
      std::error_code ec;
      std::filesystem::last_write_time(
          p, std::filesystem::file_time_type::clock::now(), ec);
      return llvm::MemoryBuffer::getMemBufferCopy(
          (*buf)->getBuffer(), (*buf)->getBufferIdentifier());
    }
    void keep(llvm::StringRef key, const char* ext, llvm::StringRef bytes) {
      if (is_key(key)) write(path(key, ext), bytes);
    }
    // The object keys `source_key` last came to, one per part of the program,
    // or none.
    std::vector<std::string> object_keys_of(llvm::StringRef source_key) {
      std::vector<std::string> keys;
      auto buf = entry(source_key, kRefExt);
      if (!buf) return keys;
      llvm::SmallVector<llvm::StringRef, 32> lines;
      buf->getBuffer().trim().split(lines, '\n');
      for (auto line : lines) {
        if (!is_key(line)) return {};
        keys.push_back(line.str());
      }
      return keys;
    }
    void remember(llvm::StringRef source_key,
                  const std::vector<std::string>& object_keys) {
      std::string lines;
      for (const auto& k : object_keys) lines += k + '\n';
      keep(source_key, kRefExt, lines);
    }
    // A source key's entry: the object keys it came to.
    static constexpr const char* kRefExt = ".ref";

    // Bound the cache. An entry unread for kUnreadLimit goes (Go's build cache
    // drops what went unused for five days): an edited program never asks for
    // its old code again. The rest stays under a soft byte cap, longest unread
    // first. The walk stats every entry, so it runs at most once per
    // kTrimInterval among all the processes sharing the directory (Go's
    // trim.txt).
    static constexpr auto kTrimInterval = std::chrono::minutes(10);
    static constexpr auto kUnreadLimit = std::chrono::days(5);
    void trim_if_due() {
      namespace fs = std::filesystem;
      std::error_code ec;
      const auto now = fs::file_time_type::clock::now();
      // The stamp is when the last walk began. One from the future (a copied
      // directory, a clock set back) does not put the next walk off.
      const auto stamp = dir_ + "/trimmed";
      const auto last = fs::last_write_time(stamp, ec);
      if (!ec && last <= now && now - last < kTrimInterval) return;
      // Claimed before the walk, so a process storing alongside finds the
      // stamp fresh; two that look in the same instant both walk, and an
      // entry the other removed counts as freed, so neither evicts more.
      write(stamp, "");
      struct Entry {
        fs::file_time_type read;
        uintmax_t size;
        fs::path path;
      };
      std::vector<Entry> entries;
      uintmax_t total = 0;
      for (auto& e : fs::directory_iterator(dir_, ec)) {
        if (!is_key(e.path().filename().string()) || !e.is_regular_file(ec))
          continue;
        auto read = e.last_write_time(ec);
        if (ec) continue;
        if (now - read > kUnreadLimit) {
          fs::remove(e.path(), ec);
          continue;
        }
        auto size = e.file_size(ec);
        if (ec) continue;
        // What it takes on disk: most entries are smaller than a block.
        size = (size + 4095) / 4096 * 4096;
        total += size;
        entries.push_back({read, size, e.path()});
      }
      if (total <= max_bytes_) return;
      std::sort(entries.begin(), entries.end(),
                [](const auto& a, const auto& b) { return a.read < b.read; });
      for (const auto& e : entries) {
        if (total <= max_bytes_) break;
        fs::remove(e.path, ec);  // false, with no error, if already gone
        if (!ec) total -= e.size;
      }
    }

   private:
    std::string path(llvm::StringRef key, const char* ext) const {
      return dir_ + "/" + key.str() + ext;
    }
    // Written beside its name and renamed onto it: a second process running
    // the same program reads the entry whole or not at all.
    void write(const std::string& p, llvm::StringRef bytes) {
      auto tmp = p + "." + std::to_string(llvm::sys::Process::getProcessId());
      std::ofstream out(tmp, std::ios::binary);
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      out.close();
      std::error_code ec;
      if (out) std::filesystem::rename(tmp, p, ec);
      if (!out || ec) std::filesystem::remove(tmp, ec);
    }
    std::string dir_;
    uintmax_t max_bytes_ = 512ull * 1024 * 1024;  // 512 MB; CULEBRA_JIT_CACHE_MAX_MB
  };

  // Whether a process that sets no CULEBRA_JIT_CACHE keeps a cache: the
  // `culebra` command does (main.cc). A program embedding the library writes
  // to its user's disk only when told to.
  static inline bool cache_by_default = false;

  // Resolve the JIT object-cache directory, or nullopt when there is none.
  // CULEBRA_JIT_CACHE: "off" / "0" / "" -> none; "1" / "on" / "auto", and
  // unset under cache_by_default -> culebra/jit in the user's cache directory,
  // if it is private to them; any other value -> that path, as it is.
  static std::optional<std::string> jit_cache_dir() {
    const char* env = std::getenv("CULEBRA_JIT_CACHE");
    std::string_view v = env ? env : cache_by_default ? "auto" : "off";
    if (v.empty() || v == "off" || v == "0") return std::nullopt;
    if (v != "1" && v != "on" && v != "auto") return std::string(v);
    auto dir = user_cache_dir();
    if (dir.empty()) return std::nullopt;
    dir = dir / "culebra" / "jit";
    if (!make_private_dir(dir)) return std::nullopt;
    return dir.string();
  }

  // The process's object cache, or null when there is none.
  static FileObjectCache* object_cache() {
    static const std::unique_ptr<FileObjectCache> cache =
        []() -> std::unique_ptr<FileObjectCache> {
      auto dir = jit_cache_dir();
      if (!dir) return nullptr;
      return std::make_unique<FileObjectCache>(*dir);
    }();
    return cache.get();
  }

  // What the backend reads besides the module it is handed: the LLVM this
  // binary carries, the host CPU the JIT compiles for, and the settings of
  // kBackendKnobs. CULEBRA_LLVM_BUILD_ID is CMake's stamp of the libraries it
  // linked — a package snapshot changes under one version string. A build
  // without the stamp names itself instead, which is the most a key can say:
  // its objects are then its own, as its source keys are.
  static const std::string& backend_identity() {
    static const std::string id = [] {
      std::string s = LLVM_VERSION_STRING;
      s += '|';
#ifdef CULEBRA_LLVM_BUILD_ID
      s += CULEBRA_LLVM_BUILD_ID;
#else
      s += jit_cache_salt();
#endif
      s += '|';
      s += llvm::sys::getHostCPUName();
      std::vector<std::string> features;
      for (const auto& f : llvm::sys::getHostCPUFeatures())
        features.push_back((f.second ? "+" : "-") + f.first().str());
      std::sort(features.begin(), features.end());
      for (const auto& f : features) s += ',' + f;
      for (const auto& k : kBackendKnobs)
        s += std::string("|") + k.name + '=' + std::to_string(k.value);
      return s;
    }();
    return id;
  }

  // A stream that keeps the digest of what is written to it and nothing else.
  struct DigestStream : llvm::raw_ostream {
    llvm::BLAKE3 digest;
    uint64_t written = 0;
    ~DigestStream() override { flush(); }
    void write_impl(const char* p, size_t n) override {
      digest.update(llvm::StringRef(p, n));
      written += n;
    }
    uint64_t current_pos() const override { return written; }
  };

  // The object key of a module as the backend is about to receive it.
  static std::string object_key_for(const llvm::Module& mod,
                                    bool fast_codegen) {
    DigestStream os;
    os << backend_identity() << (fast_codegen ? "|fast\n" : "|full\n");
    mod.print(os, nullptr);
    os.flush();
    auto d = os.digest.final();
    return kCacheKeyTag +
           llvm::toHex(llvm::ArrayRef<uint8_t>(d.data(), 16), /*LowerCase=*/true);
  }

  // The objects the program named by `source_key` compiled to under this
  // binary, or none: a hit stands for the lowered module after the IR pipeline
  // and the backend both, and `exec` links them in place of running either.
  static std::vector<std::unique_ptr<llvm::MemoryBuffer>> cached_objects(
      const std::string& source_key) {
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
    auto* cache = object_cache();
    if (!cache) return objects;
    for (const auto& key : cache->object_keys_of(source_key)) {
      auto object = cache->object(key);
      if (!object) return {};  // a part evicted: compile the program again
      objects.push_back(std::move(object));
    }
    return objects;
  }

  // A key of the cache made of `text`.
  static std::string hashed_key(llvm::StringRef text) {
    return kCacheKeyTag + std::to_string(llvm::xxh3_64bits(text));
  }

  // The one name of the program those object keys make, which what is kept
  // beside its objects goes under.
  static std::string program_key(const std::vector<std::string>& keys) {
    if (keys.size() == 1) return keys[0];
    std::string all;
    for (const auto& k : keys) all += k;
    return hashed_key(all);
  }

  // Past the IR pipeline: name the module by its object key — which is where
  // the compile layer stores the object, should the backend have to run — let
  // `source_key` find it next time, and return the object when some earlier
  // run, of this binary or another, already compiled this module.
  static std::unique_ptr<llvm::MemoryBuffer> keyed_object(
      llvm::Module& mod, const std::string& source_key, bool fast_codegen) {
    auto* cache = object_cache();
    if (!cache) return nullptr;
    auto object_key = object_key_for(mod, fast_codegen);
    mod.setModuleIdentifier(object_key);
    cache->remember(source_key, {object_key});
    return cache->object(object_key);
  }

  // What a function past the cut is optimized again from: its name, the
  // module snapshot_for_reoptimizing made of it, in bitcode, and the level
  // the rest of the program was optimized at.
  struct Reoptimizable {
    std::string name;
    std::string bitcode;
    int opt_level = 2;
  };

  // The snapshots of the functions past the cut, kept under the program_key of
  // the run that took them: a source-key hit links that run's objects, whose
  // symbols are the ones its own snapshots name.
  static constexpr const char* kSnapshotsExt = ".reopt";

  static void keep_snapshots(llvm::StringRef program,
                             const std::vector<Reoptimizable>& snapshots) {
    auto* cache = object_cache();
    if (!cache || snapshots.empty()) return;
    std::string bytes;
    for (const auto& s : snapshots)
      bytes += std::format("{} {} {}\n{}{}", s.opt_level, s.name.size(),
                           s.bitcode.size(), s.name, s.bitcode);
    cache->keep(program, kSnapshotsExt, bytes);
  }

  static std::vector<Reoptimizable> cached_snapshots(
      const std::string& source_key) {
    std::vector<Reoptimizable> snapshots;
    auto* cache = object_cache();
    if (!cache) return snapshots;
    auto keys = cache->object_keys_of(source_key);
    if (keys.empty()) return snapshots;
    auto buf = cache->entry(program_key(keys), kSnapshotsExt);
    if (!buf) return snapshots;
    llvm::StringRef rest = buf->getBuffer();
    while (!rest.empty()) {
      auto [head, tail] = rest.split('\n');
      llvm::SmallVector<llvm::StringRef, 3> f;
      head.split(f, ' ');
      Reoptimizable s;
      size_t name_size = 0, bitcode_size = 0;
      if (f.size() != 3 || f[0].getAsInteger(10, s.opt_level) ||
          f[1].getAsInteger(10, name_size) ||
          f[2].getAsInteger(10, bitcode_size) ||
          tail.size() < name_size + bitcode_size)
        return {};  // not what keep_snapshots wrote: no snapshot at all
      s.name = tail.substr(0, name_size).str();
      s.bitcode = tail.substr(name_size, bitcode_size).str();
      snapshots.push_back(std::move(s));
      rest = tail.substr(name_size + bitcode_size);
    }
    return snapshots;
  }

  // A salt uniquely identifying this binary, computed once. The executable's
  // path + size + mtime change on any rebuild — even an incremental one that
  // left __DATE__/__TIME__ unchanged — and the LLVM version + host triple
  // guard a toolchain or target swap. Cheap: a single stat, no binary read.
  static const std::string& jit_cache_salt() {
    static const std::string salt = [] {
      std::string s = LLVM_VERSION_STRING;
      s += '|';
      s += llvm::sys::getDefaultTargetTriple();
      std::string exe = llvm::sys::fs::getMainExecutable(
          nullptr, reinterpret_cast<void*>(&create_jit_instance));
      llvm::sys::fs::file_status st;
      if (!exe.empty() && !llvm::sys::fs::status(exe, st)) {
        s += '|' + exe + '|' + std::to_string(st.getSize()) + '|' +
             std::to_string(llvm::sys::toTimeT(st.getLastModificationTime()));
      }
      // A hit skips the optimizer and with it the check after it
      // (check_call_area_survivors): a checked run reuses only what a
      // checked run compiled.
      if (check_call_area()) s += "|check";
      return s;
    }();
    return salt;
  }

  // The source key (see FileObjectCache) of a module as it was lowered, in
  // bitcode: whatever the lowering read, a source or an option or a variable,
  // is in there, so no list of them is kept here. Beside it go what the
  // stages after read: this binary, whose pipeline it is, the backend, and
  // the levels the two run at.
  static std::string source_key_for(llvm::StringRef bitcode, int opt_level,
                                    bool fast_codegen) {
    return hashed_key(jit_cache_salt() + '|' + backend_identity() +
                      (fast_codegen ? "|fast|O" : "|O") +
                      std::to_string(opt_level) + "|part" +
                      std::to_string(part_instructions()) + '|' +
                      std::to_string(llvm::xxh3_64bits(bitcode)));
  }

  // Backend configuration for `--jit-faststart`, and for a part that
  // compiles_fast.
  //
  // `CodeGenOptLevel::None` selects FastISel plus RegAllocFast, and
  // RegAllocFast is the half of the warmup win that lives in the backend —
  // FastISel over the greedy allocator recovers almost none of it. Skipping
  // the IR pipeline buys about as much again. It is also unsound above a
  // threshold: RegAllocFast miscompiles a landing pad carrying more than ten
  // live phi values, running out of scratch registers and sourcing the
  // eleventh from x1, which the Itanium EH ABI has already overwritten with
  // the exception selector. The corrupted value then flows into the pad's
  // release calls and the process dies dereferencing it. See
  // tests/llvm_regalloc_landingpad_phi/ for a ~40-line reproducer with no
  // culebra involvement.
  //
  // We stay outside that threshold structurally rather than by luck: our
  // own codegen never puts a phi in a landing pad — every value crossing
  // an unwind edge goes through an alloca — so at IR-O0 the pads
  // carry zero phis. Only mem2reg/SROA, which run from IR-O1 up, promote
  // those allocas into pad phis (measured: 26-47 of them on the tests that
  // used to crash). Hence `--jit-faststart` pins the IR pipeline to O0
  // too; main.cc rejects an explicit conflicting -O rather than silently
  // reinstating the broken combination. A part that holds one function
  // `optnone` keeps at IR-O0 takes it too (compiles_fast).
  static void apply_fast_codegen(llvm::orc::JITTargetMachineBuilder& jtmb) {
    jtmb.setCodeGenOptLevel(llvm::CodeGenOptLevel::None);
  }

  // Build a fresh, ready-to-use LLJIT instance with the host's process
  // symbols available. Used by one-shot `exec` (script mode).
  //
  // `fast_codegen` drops the *backend* to FastISel + fast regalloc; callers
  // pin the IR pipeline to O0 alongside it, never on its own — see
  // apply_fast_codegen above for the LLVM bug that rules out the mixed
  // configuration. The machine code is worse, so this trades steady-state
  // throughput for startup latency — a clear win when the hot compute lives
  // in the C++/BLAS runtime (Tensor) rather than in JIT-emitted arithmetic
  // (scalar).
  // `target`, when given, receives the settings this LLJIT compiles with.
  static std::unique_ptr<llvm::orc::LLJIT> create_jit_instance(
      bool fast_codegen = false,
      std::optional<llvm::orc::JITTargetMachineBuilder>* target = nullptr) {
    using namespace llvm;
    orc::LLJITBuilder lb;
    // A compiler of our own: it hands the object cache the backend's output
    // and `target` the settings LLJIT chose for the host.
    auto* cache = object_cache();
    lb.setCompileFunctionCreator(
        [fast_codegen, cache, target](orc::JITTargetMachineBuilder jtmb)
            -> Expected<std::unique_ptr<orc::IRCompileLayer::IRCompiler>> {
          if (fast_codegen) apply_fast_codegen(jtmb);
          if (target) target->emplace(jtmb);
          auto tm = jtmb.createTargetMachine();
          if (!tm) return tm.takeError();
          return std::make_unique<orc::TMOwningSimpleCompiler>(std::move(*tm),
                                                               cache);
        });
#ifdef _WIN32
    // Windows LLJIT already defaults to RTDyld; swap in the same layer backed by
    // a memory manager that registers Win64 unwind tables (WinSEHMemoryManager),
    // so JIT'd exceptions can unwind in-process. Transparent for non-throwing
    // code — it only adds RtlAddFunctionTable calls for each object's .pdata.
    // (The creator's parameters after the session differ by LLVM version —
    // none through 22, JITLink's memory manager after — and RTDyld takes none.)
    lb.setObjectLinkingLayerCreator(
        [](orc::ExecutionSession& es,
           auto&&...) -> Expected<std::unique_ptr<orc::ObjectLayer>> {
          auto layer = std::make_unique<orc::RTDyldObjectLinkingLayer>(
              es, [](const MemoryBuffer&)
                      -> std::unique_ptr<RuntimeDyld::MemoryManager> {
                return std::make_unique<WinSEHMemoryManager>();
              });
          // Force-load .pdata/.xdata. They are orphan sections — no code
          // relocation references them — so RuntimeDyld skips them by default,
          // and RuntimeDyldCOFFX86_64::registerEHFrames then has no .pdata to
          // hand our memory manager. Without this the unwind tables never reach
          // the OS and a JIT'd throw crashes instead of unwinding.
          layer->setProcessAllSections(true);
          // Where an error's trace reads this code's calls (trace_dwarf).
          static trace_dwarf::LoadListener trace_listener(
              trace_dwarf::TraceCodeSink::get());
          layer->registerJITEventListener(trace_listener);
          return layer;
        });
#else
    code_window::use(lb);  // where JITLink puts the code
#endif
    auto jit = cantFail(lb.create());
#ifndef _WIN32
    // Where an error's trace reads this code's calls (trace_dwarf).
    static_cast<orc::ObjectLinkingLayer&>(jit->getObjLinkingLayer())
        .addPlugin(std::make_shared<trace_dwarf::LinkPlugin>(
            trace_dwarf::TraceCodeSink::get()));
#endif
    auto& jd = jit->getMainJITDylib();
    auto gen = cantFail(
        orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
            jit->getDataLayout().getGlobalPrefix()));
    jd.addGenerator(std::move(gen));
    define_baked_preambles(*jit, jd);
    define_core_math(*jit, jd);
    cantFail(jd.define(orc::absoluteSymbols(
        {{jit->mangleAndIntern(kReoptRequest),
          orc::ExecutorSymbolDef(
              orc::ExecutorAddr::fromPtr(&Reoptimizer::request_from_code),
              JITSymbolFlags::Exported | JITSymbolFlags::Callable)}})));
#ifdef _WIN32
    define_windows_eh_symbols(*jit, jd);
#endif
    return jit;
  }

  // The baked stdlib modules' entries (stdlib_preamble.h), which a lowered
  // program calls by name (Lowering::lower_program). Defined from the
  // driver's own table rather than found through the process resolver: that
  // one reads each platform's dynamic-symbol/export view, and whether a
  // `culebra_preamble_<Name>` shows up there differs by OS and linker flags
  // (the same seam that once lost every runtime helper to macOS's
  // dead_strip). The table is the address in every build.
  static void define_baked_preambles(llvm::orc::LLJIT& jit,
                                     llvm::orc::JITDylib& jd) {
    using namespace llvm;
    orc::SymbolMap syms;
    for (const auto& bp : baked_preambles())
      syms[jit.mangleAndIntern(baked_preamble_symbol(bp.name))] =
          orc::ExecutorSymbolDef(
              orc::ExecutorAddr::fromPtr(bp.init),
              JITSymbolFlags::Exported | JITSymbolFlags::Callable);
    if (!syms.empty()) cantFail(jd.define(orc::absoluteSymbols(std::move(syms))));
  }

  // The CORE-MATH functions Math lowers to (base/core_math.h): C names
  // outside the `culebra_*` export list, so defined from their addresses in
  // this image, as the baked preambles are.
  static void define_core_math(llvm::orc::LLJIT& jit,
                               llvm::orc::JITDylib& jd) {
    using namespace llvm;
    orc::SymbolMap syms;
    for (const auto& s : core_math::kSymbols)
      syms[jit.mangleAndIntern(s.name)] = orc::ExecutorSymbolDef(
          orc::ExecutorAddr::fromPtr(s.addr),
          JITSymbolFlags::Exported | JITSymbolFlags::Callable);
    cantFail(jd.define(orc::absoluteSymbols(std::move(syms))));
  }

#ifdef _WIN32
  // The process-symbol resolver (GetForCurrentProcess) reads the PE export
  // table, which carries culebra's own runtime symbols but NOT the
  // libstdc++/libgcc C++ EH entry points the JIT'd landingpads reference: the
  // export list is the culebra_* names read off the driver's objects
  // (culebra_export_jit_symbols, CMakeLists.txt — exporting the static libs
  // too would overflow the 65535-export limit once LLVM is linked in). They
  // are still present in this image (culebra's own C++ uses exceptions), so
  // define them for the
  // JIT as absolute symbols pointing at their in-process addresses. The POSIX
  // path needs none of this — -rdynamic exports the static EH symbols too.
  static void define_windows_eh_symbols(llvm::orc::LLJIT& jit,
                                        llvm::orc::JITDylib& jd) {
    using namespace llvm;
    auto& es = jit.getExecutionSession();
    orc::SymbolMap syms;
    auto add = [&](const char* n, void* p) {
      syms[es.intern(n)] = orc::ExecutorSymbolDef(
          orc::ExecutorAddr::fromPtr(p),
          JITSymbolFlags::Exported | JITSymbolFlags::Callable);
    };
    add("__gxx_personality_seh0",
        reinterpret_cast<void*>(&__gxx_personality_seh0));
    // Namespace-qualified: GCC predeclares these globally for its own EH
    // lowering, clang only knows <cxxabi.h>'s declarations.
    add("__cxa_begin_catch", reinterpret_cast<void*>(&abi::__cxa_begin_catch));
    add("__cxa_end_catch", reinterpret_cast<void*>(&abi::__cxa_end_catch));
    add("__cxa_rethrow", reinterpret_cast<void*>(&abi::__cxa_rethrow));
    // Where a frame's last region hands the throw on (emit_unwind_onward):
    // libgcc is static here too, so the PE export table cannot supply it.
    add(rt_unwind_resume, reinterpret_cast<void*>(&_Unwind_Resume_or_Rethrow));
    // Stack-probe helper for large-frame prologues (see the extern declaration
    // above). Missing it makes any JIT'd function with a >4 KB frame — e.g. a
    // user class method — call an unresolved address and jump into garbage.
    add("___chkstk_ms", reinterpret_cast<void*>(&___chkstk_ms));
    cantFail(jd.define(orc::absoluteSymbols(std::move(syms))));
  }
#endif

  // Resolve `triple` and stamp the module's data layout and triple, so IR
  // struct field offsets, alignments and pointer sizes match the C++ runtime.
  // Without it a {i8, i64} Value lays out with i64 at offset 1 (no padding),
  // diverging from the 16-byte JitValue the runtime uses — any alloca-backed
  // arg-slab would break.
  static inline std::unique_ptr<llvm::TargetMachine> apply_target(
      llvm::Module& mod, const llvm::Triple& triple,
      std::string* err = nullptr, bool pic = false,
      llvm::CodeGenOptLevel codegen = llvm::CodeGenOptLevel::Default) {
    std::string lookup_err;
    auto* target = llvm::TargetRegistry::lookupTarget(triple, lookup_err);
    if (!target) {
      if (err) {
        *err = "target lookup failed for '" + triple.str() + "': " + lookup_err;
      }
      return nullptr;
    }
    std::unique_ptr<llvm::TargetMachine> tm(target->createTargetMachine(
        triple, "", "", {},
        pic ? std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_)
            : std::nullopt,
        std::nullopt, codegen));
    if (!tm) {
      if (err) *err = "target machine creation failed";
      return nullptr;
    }
    mod.setDataLayout(tm->createDataLayout());
    mod.setTargetTriple(triple);
    return tm;
  }

  // Does this call reach a refcount helper with arguments that make it do
  // nothing? Each helper opens with the guard asked about here — the value
  // pair against `_is_refcounted_value_tag` and a null payload, the cell pair
  // against a null cell — so the answer is theirs rather than a second copy
  // of it.
  static bool is_settled_refcount(const llvm::CallInst& call) {
    const auto* callee = call.getCalledFunction();
    if (!callee) return false;
    const auto name = callee->getName();
    if (name == rt::value_retain || name == rt::value_release) {
      const auto* tag =
          llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(0));
      const auto* data =
          llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(1));
      return (tag && !_is_refcounted_value_tag(
                         static_cast<int8_t>(tag->getZExtValue()))) ||
             (data && data->isZero());
    }
    if (name == rt::cell_retain || name == rt::cell_release)
      return llvm::isa<llvm::ConstantPointerNull>(call.getArgOperand(0));
    return false;
  }

  // Drop the refcount calls whose answer is already settled. LLVM cannot do
  // it on its own: the runtime is an opaque declaration in this module. And
  // the constants are mostly its own doing, not the emitter's — the Long that
  // SROA promoted out of a register slot, the absent receiver a call passes as
  // TAG_NO_SELF, the null cell of a capture that turned out to be direct — so
  // this is a peephole inside the pipeline rather than a check at emission,
  // the way LLVM's ARC optimizer treats objc_retain/objc_release. The calls
  // are `nounwind`, so a settled one is never an `invoke`.
  struct DropSettledRefcounts : llvm::PassInfoMixin<DropSettledRefcounts> {
    // Runs on an `optnone` function too (cut_big_functions), so
    // no_settled_refcounts holds for the whole module.
    static bool isRequired() { return true; }
    llvm::PreservedAnalyses run(llvm::Function& f,
                                llvm::FunctionAnalysisManager&) {
      bool dropped = false;
      for (auto& bb : f) {
        for (auto& in : llvm::make_early_inc_range(bb)) {
          auto* call = llvm::dyn_cast<llvm::CallInst>(&in);
          if (!call || !is_settled_refcount(*call)) continue;
          call->eraseFromParent();
          dropped = true;
        }
      }
      if (!dropped) return llvm::PreservedAnalyses::all();
      llvm::PreservedAnalyses pa;
      pa.preserveSet<llvm::CFGAnalyses>();
      return pa;
    }
  };

  // None survived. Nothing else would notice if the peephole stopped firing —
  // what it drops are no-ops, so every result stays identical — which is why
  // this rides the assert lane (`just test-assert` and CI's `linux-assert`
  // run the whole sweep with it armed, and a release build pays nothing).
  static bool no_settled_refcounts(const llvm::Module& mod) {
    for (const auto& f : mod)
      for (const auto& bb : f)
        for (const auto& in : bb)
          if (const auto* call = llvm::dyn_cast<llvm::CallInst>(&in))
            if (is_settled_refcount(*call)) return false;
    return true;
  }

  // A loop-carried Float travels as the i64 payload of its Value, so the phi
  // that carries one is an i64 whose incoming edges are `bitcast double` and
  // whose uses bitcast it straight back. A machine with separate integer and
  // float registers pays a register move each way, every iteration, on the
  // loop's critical path. InstCombine has this fold, but only for a phi whose
  // every incoming is a bitcast with no other user — and the emitter gives the
  // same bitcast to a second phi (the statement temp that holds the value for
  // its release), so it declines on exactly the loops that would gain most.
  //
  // Take it per connected web of phis instead, constants and poison allowed on
  // the way in, paying a bitcast back at any use that is not itself a bitcast
  // to double. That boundary is the one LLVM's own fold leaves behind when it
  // does fire; in the shapes this catches, those uses sit on the unwind path.
  //
  // What makes it sound is the incoming test alone: every edge already carries
  // a double, or a constant reinterpreted bit for bit as one. The phis change
  // type; no value changes.
  struct PromoteFloatPhis : llvm::PassInfoMixin<PromoteFloatPhis> {
    // The double behind an edge into the web, or null when the edge is not one.
    static llvm::Value* edge_double(llvm::Value* v) {
      auto* bc = llvm::dyn_cast<llvm::BitCastInst>(v);
      return bc && bc->getSrcTy()->isDoubleTy() ? bc->getOperand(0) : nullptr;
    }

    static bool reads_as_double(const llvm::User* u) {
      const auto* bc = llvm::dyn_cast<llvm::BitCastInst>(u);
      return bc && bc->getType()->isDoubleTy();
    }

    static bool carrier(const llvm::Value* v) {
      return llvm::isa<llvm::PHINode>(v) && v->getType()->isIntegerTy(64);
    }

    // The connected component of `seed` under phi-to-phi edges, in `web`.
    // False when an edge into it carries something that is not a double, a
    // constant or poison — the walk still finishes, so `seen` covers the whole
    // component and the caller skips the rest of it too.
    static bool collect(llvm::PHINode* seed,
                        llvm::SmallVectorImpl<llvm::PHINode*>& web,
                        llvm::SmallPtrSetImpl<llvm::PHINode*>& seen) {
      llvm::SmallVector<llvm::PHINode*, 8> work{seed};
      seen.insert(seed);
      web.push_back(seed);
      bool ok = true;
      while (!work.empty()) {
        auto* phi = work.pop_back_val();
        auto reach = [&](llvm::Value* v) {
          if (!carrier(v)) return false;
          auto* p = llvm::cast<llvm::PHINode>(v);
          if (seen.insert(p).second) {
            web.push_back(p);
            work.push_back(p);
          }
          return true;
        };
        for (llvm::Value* in : phi->incoming_values()) {
          if (reach(in) || llvm::isa<llvm::ConstantInt>(in) ||
              llvm::isa<llvm::UndefValue>(in) || edge_double(in))
            continue;
          ok = false;
        }
        for (llvm::User* u : phi->users()) reach(u);
      }
      return ok;
    }

    // Bitcasts the rewrite would remove against the ones it would add. A use
    // that already reads the payload as a double loses its bitcast; an
    // incoming one goes only when this web was its whole audience. Each side
    // counts what it costs where it sits: the bitcast a loop body runs every
    // iteration against the one an unwind path may never run at all. Counting
    // them one apiece declined on the plainest shape there is — a `while` in
    // a function carrying a single Float, whose two cold uses (the return
    // store, an unwind release) outvoted the loop's own — and the loop then
    // paid a register move each way, every iteration.
    static bool worth_it(const llvm::SmallVectorImpl<llvm::PHINode*>& web,
                         const llvm::SmallPtrSetImpl<llvm::PHINode*>& in_web,
                         llvm::BlockFrequencyInfo& bfi) {
      uint64_t gain = 0, cost = 0;
      auto freq = [&](const llvm::Value* v) {
        return bfi.getBlockFreq(llvm::cast<llvm::Instruction>(v)->getParent())
            .getFrequency();
      };
      llvm::SmallPtrSet<llvm::Value*, 8> edges;
      for (auto* phi : web) {
        for (llvm::Value* in : phi->incoming_values())
          if (edge_double(in)) edges.insert(in);
        for (const llvm::User* u : phi->users()) {
          if (carrier(u)) continue;
          if (reads_as_double(u)) gain += freq(u);
          else cost += freq(u);
        }
      }
      for (auto* e : edges) {
        bool only_web = true;
        for (const llvm::User* u : e->users())
          if (!carrier(u) || !in_web.contains(llvm::cast<llvm::PHINode>(u)))
            only_web = false;
        if (only_web) gain += freq(e);
      }
      return gain > 0 && gain >= cost;
    }

    static void rewrite(llvm::SmallVectorImpl<llvm::PHINode*>& web) {
      auto& ctx = web.front()->getContext();
      auto* dbl = llvm::Type::getDoubleTy(ctx);
      llvm::SmallDenseMap<llvm::PHINode*, llvm::PHINode*, 8> promoted;
      for (auto* phi : web) {
        llvm::IRBuilder<> b(phi);
        auto* np = b.CreatePHI(dbl, phi->getNumIncomingValues(), phi->getName());
        np->setDebugLoc(phi->getDebugLoc());
        promoted[phi] = np;
      }
      llvm::SmallPtrSet<llvm::Instruction*, 8> stale;
      for (auto* phi : web) {
        auto* np = promoted[phi];
        for (unsigned i = 0, n = phi->getNumIncomingValues(); i < n; ++i) {
          llvm::Value* in = phi->getIncomingValue(i);
          llvm::Value* nv;
          if (carrier(in)) {
            nv = promoted[llvm::cast<llvm::PHINode>(in)];
          } else if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(in)) {
            nv = llvm::ConstantFP::get(
                ctx, llvm::APFloat(llvm::APFloat::IEEEdouble(), c->getValue()));
          } else if (llvm::isa<llvm::UndefValue>(in)) {
            nv = llvm::PoisonValue::get(dbl);
          } else {
            nv = edge_double(in);
            stale.insert(llvm::cast<llvm::Instruction>(in));
          }
          np->addIncoming(nv, phi->getIncomingBlock(i));
        }
      }
      for (auto* phi : web) {
        auto* np = promoted[phi];
        for (llvm::Use& u : llvm::make_early_inc_range(phi->uses())) {
          auto* user = llvm::cast<llvm::Instruction>(u.getUser());
          if (carrier(user)) continue;  // its own incoming edge, already set
          if (reads_as_double(user)) {
            user->replaceAllUsesWith(np);
            user->eraseFromParent();
            continue;
          }
          llvm::IRBuilder<> b(user);
          u.set(b.CreateBitCast(np, phi->getType(), np->getName() + ".bits"));
        }
      }
      // The webs reference each other, so every phi drops its operands before
      // any of them goes.
      for (auto* phi : web)
        phi->replaceAllUsesWith(llvm::PoisonValue::get(phi->getType()));
      for (auto* phi : web) phi->eraseFromParent();
      for (auto* bc : stale)
        if (bc->use_empty()) bc->eraseFromParent();
    }

    llvm::PreservedAnalyses run(llvm::Function& f,
                                llvm::FunctionAnalysisManager& fam) {
      auto& bfi = fam.getResult<llvm::BlockFrequencyAnalysis>(f);
      llvm::SmallVector<llvm::PHINode*, 16> seeds;
      for (auto& bb : f)
        for (auto& phi : bb.phis())
          if (carrier(&phi)) seeds.push_back(&phi);

      bool changed = false;
      llvm::SmallPtrSet<llvm::PHINode*, 16> seen;
      for (auto* seed : seeds) {
        if (seen.contains(seed)) continue;
        llvm::SmallVector<llvm::PHINode*, 8> web;
        llvm::SmallPtrSet<llvm::PHINode*, 8> in_web;
        if (!collect(seed, web, in_web)) {
          seen.insert(in_web.begin(), in_web.end());
          continue;
        }
        seen.insert(in_web.begin(), in_web.end());
        if (!worth_it(web, in_web, bfi)) continue;
        rewrite(web);
        changed = true;
      }
      if (!changed) return llvm::PreservedAnalyses::all();
      llvm::PreservedAnalyses pa;
      pa.preserveSet<llvm::CFGAnalyses>();
      return pa;
    }
  };

  // CULEBRA_JIT_TIME_PASSES: the lane's phases (lower / key / optimize /
  // codegen / run) on stderr, and LLVM's own per-pass report for the IR pipeline and
  // the backend (docs/internals/vm.md §7).
  static bool time_passes() {
    static const bool on = std::getenv("CULEBRA_JIT_TIME_PASSES") != nullptr;
    return on;
  }
  // `what`: the thing the phase was for, after the time (a function's name).
  static void time_phase(const char* name,
                         std::chrono::steady_clock::time_point& t,
                         const std::string& what = {}) {
    if (!time_passes()) return;
    auto now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[jit-time] %-8s %8.1f ms%s%s\n", name,
                 std::chrono::duration<double, std::milli>(now - t).count(),
                 what.empty() ? "" : "  ", what.c_str());
    t = now;
  }

  // `--jit` compiles a function past this many blocks the way -O0 does
  // (clang's per-function `optnone` + `noinline`): passes on both sides of the
  // pipeline grow faster than the function, and one long function held a
  // start-up for most of a minute (docs/internals/vm.md §7).
  static constexpr size_t kMaxOptimizedBlocks = 4096;

  // A function past the cut the program calls often is optimized again while
  // it runs (Reoptimizer), up to this size: past it the compile would take a
  // core for tens of seconds, and an exit would wait for its backend.
  // A top level past it goes to the fast backend (cut_big_top_level).
  static constexpr size_t kMaxReoptimizedBlocks = 4 * kMaxOptimizedBlocks;

  // Marks each function past the cut -O0 and, when it may be optimized again,
  // reaches it through a code pointer, snapshots it and counts its calls.
  // The size counted is the -O0 one; optimized again, a function is compiled
  // with its Float copies and what it inlines, several times that.
  static std::vector<Reoptimizable> cut_big_functions(
      llvm::Module& mod, int opt_level) {
    struct Cut {
      llvm::Function* f;
      ArithVersions versions;
    };
    std::vector<Cut> cuts;
    llvm::SmallPtrSet<const llvm::Function*, 8> past_cut;
    for (auto& f : mod)
      if (auto versions = versions_past(f, kMaxOptimizedBlocks)) {
        cuts.push_back({&f, std::move(*versions)});
        past_cut.insert(&f);
      }
    // Every entry is in place before the first snapshot, so a snapshot names
    // another function past the cut by its entry, as the program does.
    std::vector<llvm::Function*> reopt;
    for (auto& c : cuts)
      if (c.f->getMetadata(kReoptimizable) &&
          c.versions.unversioned_size(*c.f) <= kMaxReoptimizedBlocks) {
        reach_through_code_pointer(*c.f);
        reopt.push_back(c.f);
      }
    std::vector<Reoptimizable> snapshots;
    // A snapshot declares the program's own globals by name.
    if (!reopt.empty()) llvm::nameUnamedGlobals(mod);
    for (auto* f : reopt)
      snapshots.push_back({f->getName().str(),
                           snapshot_for_reoptimizing(mod, *f, past_cut),
                           opt_level});
    for (auto& c : cuts) leave_unoptimized(*c.f, c.versions);
    for (size_t id = 0; id < reopt.size(); ++id)
      count_calls(*reopt[id], static_cast<int64_t>(id));
    return snapshots;
  }

  // Marks a function whose code may be replaced while the program runs
  // (Lowering::lower_program: a function chunk's JitFn). Past the cut it is
  // reached through reach_through_code_pointer; the pipeline drops the rest.
  static constexpr const char* kReoptimizable = "culebra.reoptimizable";

  // The host's side of re-optimizing: the Reoptimizer a module's counters
  // report to (written once the module is linked), and the function they call.
  static constexpr const char* kReoptContext = "__culebra_reopt.ctx";
  static constexpr const char* kReoptRequest = "__culebra_reoptimize";

  // A constant whose address means nothing (a string's bytes): every object
  // that reads it keeps its own copy, so it stays the pipeline's to merge.
  static bool address_means_nothing(const llvm::GlobalValue& gv) {
    auto* var = llvm::dyn_cast<llvm::GlobalVariable>(&gv);
    return var && var->isConstant() && var->hasInitializer() &&
           var->hasLocalLinkage() && var->hasAtLeastLocalUnnamedAddr();
  }

  // How the objects of one program reach each other's symbols.
  enum class ObjectLink {
    // Loaded side by side by ORC (--jit).
    loaded,
    // Linked by the system linker into the image that carries them (the baked
    // preamble, `culebra build`): a symbol stays inside it.
    linked,
  };

  // A symbol of one object, made another's to resolve.
  static void export_local(llvm::GlobalValue& own,
                           ObjectLink link = ObjectLink::loaded) {
    if (!own.hasLocalLinkage()) return;
    own.setLinkage(llvm::GlobalValue::ExternalLinkage);
    own.setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::None);
    if (link == ObjectLink::linked) {
      own.setVisibility(llvm::GlobalValue::HiddenVisibility);
      own.setDSOLocal(true);
    } else {
      own.setVisibility(llvm::GlobalValue::DefaultVisibility);
    }
  }

  // `ref` stands in one object for a symbol of another's. Loaded, it goes
  // through the indirection the object format gives such a reference (a GOT
  // entry; COFF's import pointer, for data the program `defines`); linked
  // into one image, it is a direct reference to a hidden symbol.
  static void refer_to_other_object(llvm::GlobalValue& ref, bool defines,
                                    bool coff,
                                    ObjectLink link = ObjectLink::loaded) {
    if (link == ObjectLink::linked) {
      ref.setVisibility(llvm::GlobalValue::HiddenVisibility);
      ref.setDSOLocal(true);
      return;
    }
    ref.setVisibility(llvm::GlobalValue::DefaultVisibility);
    ref.setDSOLocal(false);
    if (coff && defines && llvm::isa<llvm::GlobalVariable>(ref))
      ref.setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
  }

  // `f` before the cut as `<f>.opt`, with available_externally copies of what
  // it calls directly and of the constants it reads, so its pipeline inlines
  // and folds as the program's would; the rest declares the program's own
  // symbols, made external here before the program's pipeline can change them.
  static std::string snapshot_for_reoptimizing(
      llvm::Module& mod, llvm::Function& f,
      const llvm::SmallPtrSetImpl<const llvm::Function*>& past_cut) {
    using namespace llvm;
    SmallPtrSet<const GlobalValue*, 32> copied{&f};
    SmallVector<Function*, 32> fns{&f};
    for (size_t k = 0; k < fns.size(); ++k)
      for (auto& bb : *fns[k])
        for (auto& i : bb)
          if (auto* call = dyn_cast<CallBase>(&i))
            if (auto* callee = call->getCalledFunction();
                callee && !callee->isDeclaration() &&
                !past_cut.contains(callee) && copied.insert(callee).second)
              fns.push_back(callee);
    // The constants they read, and the constants those name.
    SmallPtrSet<const Constant*, 32> seen;
    SmallVector<const Constant*, 64> todo;
    auto reach = [&](const Value* v) {
      if (auto* c = dyn_cast<Constant>(v); c && seen.insert(c).second)
        todo.push_back(c);
    };
    for (auto* g : fns)
      for (auto& bb : *g)
        for (auto& i : bb)
          for (auto& op : i.operands()) reach(op);
    while (!todo.empty()) {
      auto* c = todo.pop_back_val();
      if (auto* var = dyn_cast<GlobalVariable>(c)) {
        if (var->isConstant() && var->hasInitializer()) {
          copied.insert(var);
          reach(var->getInitializer());
        }
      } else if (!isa<GlobalValue>(c)) {
        for (auto& op : c->operands()) reach(op);
      }
    }
    ValueToValueMapTy vmap;
    auto snap = CloneModule(
        mod, vmap, [&](const GlobalValue* gv) { return copied.contains(gv); });
    auto* opt = cast<Function>(vmap[&f]);
    opt->setName(f.getName() + ".opt");
    opt->setLinkage(GlobalValue::ExternalLinkage);
    // CloneModule declares every other global; drop those nothing uses (every
    // copied definition is reached, so one pass leaves none behind).
    for (auto& gv : make_early_inc_range(snap->global_values())) {
      if (&gv == opt) continue;
      gv.removeDeadConstantUsers();
      if (gv.use_empty()) gv.eraseFromParent();
    }
    // What is left is the program's: each resolves to its symbol in the
    // program's object.
    const bool coff = Triple(mod.getTargetTriple()).isOSBinFormatCOFF();
    for (auto& gv : snap->global_values()) {
      if (&gv == opt) continue;
      auto* own = mod.getNamedValue(gv.getName());
      assert(own && "a snapshot names a symbol the program lacks");
      if (!gv.isDeclaration() && address_means_nothing(*own)) {
        cast<GlobalVariable>(gv).setLinkage(GlobalValue::PrivateLinkage);
        continue;
      }
      export_local(*own);
      if (!gv.isDeclaration())
        gv.setLinkage(GlobalValue::AvailableExternallyLinkage);
      refer_to_other_object(gv, !own->isDeclaration(), coff);
    }
    assert(!verifyModule(*snap, &errs()));
    std::string bitcode;
    raw_string_ostream os(bitcode);
    WriteBitcodeToFile(*snap, os);
    os.flush();
    return bitcode;
  }

  // `f`, past the cut, counts its calls down from what the host stores in
  // `<f>.calls` once the module is linked, and the call that takes it to zero
  // asks for `f` to be optimized again (Reoptimizer). The count starts at
  // zero, so a run the host does not arm never asks.
  static void count_calls(llvm::Function& f, int64_t id) {
    using namespace llvm;
    auto& mod = *f.getParent();
    auto& ctx = mod.getContext();
    auto* ptrTy = PointerType::get(ctx, 0);
    auto* i64Ty = Type::getInt64Ty(ctx);
    auto* calls = new GlobalVariable(mod, i64Ty, /*isConstant=*/false,
                                     GlobalValue::ExternalLinkage,
                                     ConstantInt::get(i64Ty, 0),
                                     f.getName() + ".calls");
    auto* host = mod.getNamedGlobal(kReoptContext);
    if (!host)
      host = new GlobalVariable(mod, ptrTy, /*isConstant=*/false,
                                GlobalValue::ExternalLinkage,
                                ConstantPointerNull::get(ptrTy), kReoptContext);
    // At the end of the entry block, which keeps its allocas (the lowering
    // interleaves them with their initial stores) static.
    auto* end = f.getEntryBlock().getTerminator();
    IRBuilder<> b(end);
    auto* before = b.CreateAtomicRMW(AtomicRMWInst::Sub, calls, b.getInt64(1),
                                     MaybeAlign(8), AtomicOrdering::Monotonic);
    b.SetInsertPoint(SplitBlockAndInsertIfThen(
        b.CreateICmpEQ(before, b.getInt64(1)), end->getIterator(),
        /*Unreachable=*/false, MDBuilder(ctx).createUnlikelyBranchWeights()));
    auto request = mod.getOrInsertFunction(
        kReoptRequest, FunctionType::get(b.getVoidTy(), {ptrTy, i64Ty}, false));
    b.CreateCall(request, {b.CreateLoad(ptrTy, host), b.getInt64(id)})
        ->setDoesNotThrow();
  }

  // Every use of `f` — a direct call, the code a closure carries, its own
  // recursion — moves to `<f>.entry`, which jumps to the code `<f>.code`
  // points at, `f` until something else is stored there. The pointer is
  // external so that the pipeline, which sees no store to it, cannot fold it.
  static void reach_through_code_pointer(llvm::Function& f) {
    using namespace llvm;
    auto& mod = *f.getParent();
    auto* ptrTy = PointerType::get(mod.getContext(), 0);
    const std::string name = f.getName().str();
    auto* entry = Function::Create(f.getFunctionType(),
                                   GlobalValue::InternalLinkage,
                                   name + ".entry", mod);
    f.replaceAllUsesWith(entry);
    auto* code = new GlobalVariable(mod, ptrTy, /*isConstant=*/false,
                                    GlobalValue::ExternalLinkage, &f,
                                    name + ".code");
    IRBuilder<> b(BasicBlock::Create(mod.getContext(), "entry", entry));
    auto* target = b.CreateAlignedLoad(
        ptrTy, code, mod.getDataLayout().getPointerABIAlignment(0), "code");
    target->setAtomic(AtomicOrdering::Acquire);
    std::vector<Value*> args;
    for (auto& a : entry->args()) args.push_back(&a);
    b.CreateCall(f.getFunctionType(), target, args)
        ->setTailCallKind(CallInst::TCK_MustTail);
    b.CreateRetVoid();
  }

  // Marks the inline tag test of a release emitted inside a cleanup pad
  // (emit_value_release). Every mark is settled before the IR pipeline:
  // cut_big_functions past the cut, optimize_module the rest.
  static constexpr const char* kPadReleaseTest = "culebra.pad_release_test";

  // An optimized function keeps the test in its pads: without it the
  // register allocator spilled more at the head of the function's loops
  // (docs/internals/vm.md §7), so there the mark just goes and the pipeline
  // sees the IR it saw before there were marks. Past the cut the test only
  // makes blocks, two per release on a throw's path, so there the release
  // is the helper call alone, whose own first act is the test.
  static void settle_pad_release_tests(llvm::Function& f, bool keep_test) {
    std::vector<llvm::Instruction*> tests;
    for (auto& bb : f)
      if (auto* t = terminator_of(&bb); t && t->getMetadata(kPadReleaseTest))
        tests.push_back(t);
    for (auto* test : tests) {
      test->setMetadata(kPadReleaseTest, nullptr);
      if (keep_test) continue;
      auto* head = test->getParent();
      auto* release = test->getSuccessor(0);
      auto* cont = test->getSuccessor(1);
      // Both edges into the release, and LLVM's own folds take the diamond
      // apart: the test goes with its condition, then the blocks merge.
      cont->removePredecessor(head);
      test->setSuccessor(1, release);
      llvm::ConstantFoldTerminator(head, /*DeleteDeadConditions=*/true);
      llvm::MergeBlockIntoPredecessor(release);
      llvm::MergeBlockIntoPredecessor(cont);
    }
  }

  // Marks the guard of an arith run the lowering emitted twice (Lowering::
  // ArithRun), `br all-inputs-Float, fast, plain`, and the plain copy's
  // branch to the join. Settled like kPadReleaseTest.
  static constexpr const char* kArithVersion = "culebra.arith_version";

  // A function's arith runs, read off the marks without changing anything:
  // each guard, each join a plain copy ends in, and the Float copies' blocks.
  // In a function whose every block is reachable, a Float copy is exactly what
  // the plain code does not reach when the guards' Float edges are closed.
  struct ArithVersions {
    std::vector<llvm::BranchInst*> guards;
    std::vector<llvm::BasicBlock*> joins;
    std::vector<llvm::BasicBlock*> fast;

    // What drop_float_copies leaves: the IR an unversioned lowering makes,
    // where each plain copy's head and join are merged into the block before.
    size_t unversioned_size(const llvm::Function& f) const {
      return f.size() - fast.size() - guards.size() - joins.size();
    }
  };

  static ArithVersions arith_versions(llvm::Function& f) {
    ArithVersions v;
    for (auto& bb : f) {
      auto* t = llvm::dyn_cast_or_null<llvm::BranchInst>(terminator_of(&bb));
      if (!t || !t->getMetadata(kArithVersion)) continue;
      if (t->isConditional()) v.guards.push_back(t);
      else v.joins.push_back(t->getSuccessor(0));
    }
    if (v.guards.empty()) return v;
    // Walk the plain code with each copy's head taken as seen: every block
    // the walk does not reach is a copy's.
    llvm::df_iterator_default_set<llvm::BasicBlock*> plain;
    for (auto* g : v.guards) plain.insert(g->getSuccessor(0));
    for (auto* bb : llvm::depth_first_ext(&f.getEntryBlock(), plain)) (void)bb;
    for (auto* g : v.guards) plain.erase(g->getSuccessor(0));
    // A guard or join off the plain code would go with the copies, and
    // drop_float_copies would then use a deleted block.
    assert(llvm::all_of(v.guards, [&](auto* g) {
      return plain.contains(g->getParent());
    }));
    assert(llvm::all_of(v.joins, [&](auto* j) { return plain.contains(j); }));
    for (auto& bb : f)
      if (!plain.contains(&bb)) v.fast.push_back(&bb);
    return v;
  }

  // The marks go and both copies stay, for the pipeline to fold.
  static void drop_arith_marks(llvm::Function& f) {
    for (auto& bb : f)
      if (auto* t = terminator_of(&bb)) t->setMetadata(kArithVersion, nullptr);
  }

  // The Float copies go too, for a function past the cut.
  static void drop_float_copies(llvm::Function& f, const ArithVersions& v) {
    drop_arith_marks(f);
    for (auto* g : v.guards) g->setSuccessor(0, g->getSuccessor(1));
    llvm::DeleteDeadBlocks(v.fast);
    for (auto* g : v.guards) {
      auto* plain = g->getSuccessor(1);
      llvm::ConstantFoldTerminator(g->getParent(), /*DeleteDeadConditions=*/true);
      llvm::MergeBlockIntoPredecessor(plain);
    }
    for (auto* join : v.joins) llvm::MergeBlockIntoPredecessor(join);
  }

  // `f`'s arith runs when it is past the cut of `limit` blocks, or none.
  static std::optional<ArithVersions> versions_past(llvm::Function& f,
                                                    size_t limit) {
    if (f.size() <= limit) return std::nullopt;
    // The cut counts the code that can run: the blocks nothing reaches (code
    // the lowering emits after a `return`) go first, so every guard is live.
    llvm::EliminateUnreachableBlocks(f);
    // The function is counted without its Float copies, and keeps them under
    // the cut. Past it they go: only a pipeline folds them.
    auto versions = arith_versions(f);
    if (versions.unversioned_size(f) <= limit) return std::nullopt;
    return versions;
  }

  // `f`, past a cut, goes through the pipeline as -O0 would take it.
  static void leave_unoptimized(llvm::Function& f,
                                const ArithVersions& versions) {
    [[maybe_unused]] const size_t unversioned = versions.unversioned_size(f);
    drop_float_copies(f, versions);
    assert(f.size() == unversioned);
    f.removeFnAttr(llvm::Attribute::AlwaysInline);
    f.addFnAttr(llvm::Attribute::OptimizeNone);
    f.addFnAttr(llvm::Attribute::NoInline);
    settle_pad_release_tests(f, /*keep_test=*/false);
  }

  // Leaves a top level past kMaxReoptimizedBlocks at IR-O0 and marks it for the
  // fast backend: it runs once, holds every module's variables, and SROA walks
  // its blocks again for each of them (docs/internals/vm.md §7). The one cut
  // `culebra build` makes: it optimizes every other function, however long.
  static void cut_big_top_level(llvm::Function& top) {
    if (auto versions = versions_past(top, kMaxReoptimizedBlocks)) {
      leave_unoptimized(top, *versions);
      top.addFnAttr(kFastBackend);
    }
  }
  static constexpr const char* kFastBackend = "culebra.fast-backend";

  // Whether the fast backend compiles `entry`, the top level, in a part of its
  // own (split_into_parts): cut_big_top_level marked it. `optnone` leaves the
  // register allocator to the module, and the greedy one grows faster than the
  // function does. The top level alone: the fast one makes a frame many times
  // larger, and a function that recurses would fill the stack before the
  // recursion limit.
  static bool compiles_fast(const llvm::Function* entry) {
    return entry && entry->hasFnAttribute(kFastBackend);
  }

  // `cancel`, once set, skips every pass that is not required, so a run that
  // is ending waits for the pass in hand alone.
  static void optimize_module(llvm::Module& mod, int opt_level,
                              const std::atomic<bool>* cancel = nullptr) {
    using namespace llvm;
    for (auto& f : mod) {
      settle_pad_release_tests(f, /*keep_test=*/true);
      drop_arith_marks(f);
      f.setMetadata(kReoptimizable, nullptr);
    }
    PassInstrumentationCallbacks PIC;
    // The new pass manager skips an `optnone` function only through this
    // instrumentation; without it the attribute reaches the backend alone.
    OptNoneInstrumentation optnone(/*DebugLogging=*/false);
    optnone.registerCallbacks(PIC);
    if (cancel)
      PIC.registerShouldRunOptionalPassCallback(
          [cancel](StringRef, Any) { return !cancel->load(); });
    TimePassesHandler pass_timer(time_passes());
    pass_timer.registerCallbacks(PIC);
    PassBuilder PB(nullptr, PipelineTuningOptions(), std::nullopt, &PIC);

    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;

    // After each InstCombine, so a tag the previous round settled is gone
    // before the next one reasons about what the call keeps alive — and once
    // more at the very end, because the module-optimization tail settles tags
    // no peephole round ever sees (loop peeling and the vectorizers run after
    // the last one; six calls across tests/*.cul survived without this).
    PB.registerPeepholeEPCallback(
        [](FunctionPassManager& FPM, OptimizationLevel) {
          FPM.addPass(DropSettledRefcounts());
        });
    // PromoteFloatPhis waits for the very end: the loop passes rotate and
    // rewrite the phis it reads, and it is the one pass here that wants the
    // shape they settle on rather than the shape they were handed.
    PB.registerOptimizerLastEPCallback([](ModulePassManager& MPM,
                                          OptimizationLevel,
                                          ThinOrFullLTOPhase) {
      MPM.addPass(createModuleToFunctionPassAdaptor(DropSettledRefcounts()));
      MPM.addPass(createModuleToFunctionPassAdaptor(PromoteFloatPhis()));
    });

    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

    OptimizationLevel level;
    switch (opt_level) {
      case 1:
        level = OptimizationLevel::O1;
        break;
      case 2:
        level = OptimizationLevel::O2;
        break;
      case 3:
        level = OptimizationLevel::O3;
        break;
      default:
        level = OptimizationLevel::O2;
        break;
    }

    ModulePassManager MPM = PB.buildPerModuleDefaultPipeline(level);
    MPM.run(mod, MAM);
    if (time_passes()) pass_timer.print();
    // A cancelled run skipped passes that promote slots, and its code is
    // dropped.
    if (check_call_area() && !(cancel && cancel->load()))
      check_call_area_survivors(mod);
    assert(no_settled_refcounts(mod));
    // The lowered IR is verified before it gets here (lower_program); this
    // says the pipeline — PromoteFloatPhis included, which is the one pass
    // here that rewrites types — handed back something still well formed.
    assert(!verifyModule(mod, &errs()));
  }


  // Publish the current node's source position (current_line_/column_, which
  // PosGuard keeps pointing at the innermost compiling node — the method-call
  // node here, since arg compiles restore it) just before a fallible runtime
  // call. A positionless CulebraError the call raises is then backfilled at the
  // exception boundaries (see _jit_thread.op_line). Two i64 stores; emit only before
  // calls whose helper can throw without a position (e.g. Tensor ops).
  void emit_set_op_pos() {
    // Two stores on the frame's thread state (culebra_runtime_set_op_pos's
    // body), through the pointer the prologue holds.
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto ts = thread_state_ptr();
    builder_.CreateStore(
        builder_.getInt64(static_cast<int64_t>(current_line_)),
        builder_.CreateConstInBoundsGEP1_64(
            i8Ty, ts, offsetof(JitThreadState, op_line), "op.line.p"));
    builder_.CreateStore(
        builder_.getInt64(static_cast<int64_t>(current_column_)),
        builder_.CreateConstInBoundsGEP1_64(
            i8Ty, ts, offsetof(JitThreadState, op_col), "op.col.p"));
  }

  // Publish the current node (the postfix chain, per PosGuard) as the NEXT
  // call's boundary — where the interp's eval() boundary stamps a
  // positionless error escaping that call. Emitted at a positional UFCS
  // site after the arguments and immediately before the call, whose
  // set_call_site consumes it; every other call shape (and the kwargs UFCS
  // arms, whose ARG_LIST compiles inside the callee where a nested call
  // would consume the pending pair early) leaves the boundary defaulting
  // to its call site.
  void emit_set_call_boundary() {
    emit_call(module_->getOrInsertFunction(rt::set_call_boundary,
                                           builder_.getVoidTy(),
                                           builder_.getInt64Ty(),
                                           builder_.getInt64Ty()),
              {builder_.getInt64(static_cast<int64_t>(current_line_)),
               builder_.getInt64(static_cast<int64_t>(current_column_))});
  }


  // An inlined HOF body is the *callback's* frame emitted into the caller's,
  // so while it compiles, the callback's analysis — not the caller's — is what
  // says which of its locals a nested closure captures. Without the swap a
  // `let` in the inlined body lands in a plain stack slot and building that
  // nested closure fails with "free var 'x' is not a cell".
  struct InlinedInfoGuard {
    JIT& jit;
    const FuncInfo* saved;
    InlinedInfoGuard(JIT& j, const FuncInfo* info)
        : jit(j), saved(std::exchange(j.current_info_, info)) {}
    ~InlinedInfoGuard() { jit.current_info_ = saved; }
  };

  // The embedding entries (docs/deployment.md): run a program through LLVM
  // in this process, or emit it as an object file. Both compile the program
  // to bytecode and hand that to the lowering, so they are defined in
  // vm_lowering.h where the lowering lives — the JIT itself no longer reads
  // an AST.
  static void run(const std::shared_ptr<peg::Ast>& ast, bool emit_llvm = false,
                  bool debug = false, int opt_level = 2);
  // `modules` comes from ModuleLoader in topological order (deps first,
  // entry last).
  static void run_modules(const std::vector<LoadedModule>& modules,
                          bool emit_llvm = false, bool debug = false,
                          int opt_level = 2, bool fast_codegen = false);
  // The object gains a C `int main(int, char**)` that calls
  // `culebra_aot_bootstrap` (libculebra_rt.a) with `__culebra_main` as the
  // user-main pointer. `target_triple` empty means the host. `trace_path`,
  // when given, also writes there the object an error's trace reads the
  // program by, to link beside it. 0 on success.
  static int build_object(const std::vector<LoadedModule>& modules,
                          const std::string& out_path, int opt_level = 2,
                          bool emit_llvm = false,
                          const std::string& target_triple = "",
                          const std::string& trace_path = "");

 private:
  // Friend declared so extension implementations (e.g. JitExtension in
  // stdlib_rt.h) can reach JIT internals (builder_/module_/make_long/
  // extract_tag/...) without those being part of the public surface.
  friend struct JitExtension;
  friend struct vm::Lowering;

  llvm::LLVMContext& ctx_;
  llvm::Module* module_;
  llvm::IRBuilder<>& builder_;
  llvm::StructType* valueType_;    // {i8, i64}
  llvm::StructType* cellType_;     // {Value}
  llvm::StructType* closureType_;  // {ptr fn, i64 n, ptr captures}

  // The shared front-end analysis (fn_analysis.h) and its results
  // (func_info / scope_has_defer), one instance per compilation.
  FnAnalysis analysis_{&is_builtin_var};
  FuncInfo main_info_;


  // Currently compiling function's info (to know which locals are cells)
  const FuncInfo* current_info_ = nullptr;

  // LLVM function-level state for the function currently being compiled
  llvm::Value* current_closure_arg_ = nullptr;  // __cls__ argument
  llvm::Value* current_sret_ = nullptr;  // JitFn out-pointer (result slot)
  // Compiling a body the language guarantees a receiver for: it folds
  // TAG_NO_SELF to nil on entry, so `self` reads there skip the guard.
  bool in_receiver_frame_ = false;

  // Current AST position for error reporting
  size_t current_line_ = 0;
  size_t current_column_ = 0;



  // Defer-stack mark recorded at the current function's entry. `return`
  // lowers `defer_run_to(this mark)` before emitting `ret` so the
  // function's own defers run regardless of where the return sits.
  llvm::Value* current_fn_defer_mark_ = nullptr;
  // Per-LLVM-function cache of the thread state pointer
  // (culebra_runtime_thread_state, fetched once in the entry block — see
  // thread_state_ptr) and of the owned stack's hot pointer read through it
  // (owned_hot_ptr). Reset wherever current_fn_defer_mark_ is — an SSA value
  // must never leak into a different function.
  llvm::Value* current_thread_state_ = nullptr;
  llvm::Value* current_owned_hot_ = nullptr;

  // Recursion-guard state for the function being compiled: an entry-block
  // alloca holding the depth AFTER this frame's `recursion_enter`. Non-null
  // exactly when the prologue counted (a user body, or a field-init fn
  // serving as a default ctor) — return paths emit `recursion_leave` and
  // cleanup pads emit `recursion_restore(slot)` under the same gate, so an
  // uncounted frame (defer thunk, ctor wrapper) never underflows the count.
  llvm::Value* current_rec_depth_slot_ = nullptr;

  // Counter for generating unique function names. Process-wide so names
  // stay unique across separate JIT instances that share an `LLJIT` —
  // a per-instance counter would collide on `__culebra_fn_0` symbols.
  static inline std::atomic<int> funcCounter_{0};

  // Counter for per-callsite property-get inline-cache globals.
  int prop_ic_counter_ = 0;

  // Counter for per-callsite ObjectNewShaped shape-cache globals.
  int obj_shape_counter_ = 0;

  // Counter for per-callsite Op::ValueBox shape-cache globals.
  int value_box_counter_ = 0;

  // Counter for per-callsite Op::FieldsInit shape-cache globals.
  int fields_init_counter_ = 0;

  // Counter for per-callsite property-write transitioning-IC globals.
  int prop_set_ic_counter_ = 0;


  JIT(llvm::LLVMContext* ctx, llvm::Module* mod, llvm::IRBuilder<>& builder)
      : ctx_(*ctx), module_(mod), builder_(builder) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    // {i64 tag, i64 data}: two full eightbytes so the struct's by-value ABI
    // (esp. register return) matches the C `JitValue` exactly — see JitValue.
    valueType_ = llvm::StructType::create(
        ctx_, {builder_.getInt64Ty(), builder_.getInt64Ty()}, "Value");
    // All refcounted types have i32 refcount as field 0.
    cellType_ = llvm::StructType::create(
        ctx_, {builder_.getInt64Ty(), valueType_}, "Cell");
    closureType_ = llvm::StructType::create(
        ctx_,
        {builder_.getInt64Ty(), ptrTy, builder_.getInt64Ty(), ptrTy,
         builder_.getInt64Ty()},
        "Closure");
  }

  // --- Scope management ---

  // Stable address of the owned stack's hot fields, fetched once per
  // function invocation (lazily, at the first scope entry — which
  // dominates every later scope). Lets scope entry/exit read
  // next_id / top_stamp with plain loads instead of runtime calls:
  // tight loop bodies (whose per-iteration scope is almost always an
  // empty region) pay ~3 inline instructions, not two calls.
  // The frame's JitThreadState*, fetched once at the top of the entry block
  // — so it dominates every use, a first use inside a try region included —
  // and read through for the recursion counter, the owned stack's hot fields
  // and the call-site publishers. One thread-local lookup per frame, where
  // each of those used to make its own.
  llvm::Value* thread_state_ptr() {
    if (!current_thread_state_) {
      auto* fn = builder_.GetInsertBlock()->getParent();
      auto& entry = fn->getEntryBlock();
      llvm::IRBuilder<> eb(&entry, entry.begin());
      auto ptrTy = llvm::PointerType::get(ctx_, 0);
      current_thread_state_ = eb.CreateCall(
          module_->getOrInsertFunction(rt::thread_state, ptrTy), {},
          "thread.state");
    }
    return current_thread_state_;
  }

  // `JitThreadState::owned` as an i64 (the address the two hot fields sit
  // at), loaded right after the state pointer in the entry block.
  llvm::Value* owned_hot_ptr() {
    if (!current_owned_hot_) {
      auto ts = thread_state_ptr();
      auto* call = llvm::cast<llvm::Instruction>(ts);
      llvm::IRBuilder<> eb(call->getParent(), std::next(call->getIterator()));
      auto ptrTy = llvm::PointerType::get(ctx_, 0);
      auto ownedP = eb.CreateConstInBoundsGEP1_64(
          eb.getInt8Ty(), ts, offsetof(JitThreadState, owned), "owned.p");
      current_owned_hot_ = eb.CreatePtrToInt(
          eb.CreateLoad(ptrTy, ownedP, "owned.hot.ptr"), eb.getInt64Ty(),
          "owned.hot");
    }
    return current_owned_hot_;
  }

  // The recursion guard's two halves as loads and stores on the thread state:
  // enter tests the counter against the thread's gate and bumps it; at or
  // past the gate the helper does both, with the checks that may throw (the
  // limit, the native stack), so the RecursionError is the executor's to the
  // byte. Leave decrements. Enter returns the new depth for the cleanup pads.
  llvm::Value* emit_recursion_enter() {
    auto i64Ty = builder_.getInt64Ty();
    auto ts = thread_state_ptr();
    auto depthP = builder_.CreateConstInBoundsGEP1_64(
        builder_.getInt8Ty(), ts, offsetof(JitThreadState, depth), "rec.p");
    auto gateP = builder_.CreateConstInBoundsGEP1_64(
        builder_.getInt8Ty(), ts, offsetof(JitThreadState, depth_gate),
        "rec.gate.p");
    auto depth = builder_.CreateLoad(i64Ty, depthP, "rec.cur");
    auto gate = builder_.CreateLoad(i64Ty, gateP, "rec.gate");
    auto over = builder_.CreateICmpSGE(depth, gate, "rec.over");
    auto* fn = builder_.GetInsertBlock()->getParent();
    auto overBB = llvm::BasicBlock::Create(ctx_, "rec.check", fn);
    auto okBB = llvm::BasicBlock::Create(ctx_, "rec.ok", fn);
    auto doneBB = llvm::BasicBlock::Create(ctx_, "rec.done", fn);
    llvm::MDBuilder mdb(ctx_);
    builder_.CreateCondBr(over, overBB, okBB,
                          mdb.createBranchWeights(1, 1u << 20));
    builder_.SetInsertPoint(overBB);
    auto checked = emit_call(
        module_->getOrInsertFunction(rt::recursion_enter, i64Ty), {});
    auto checkedBB = builder_.GetInsertBlock();
    builder_.CreateBr(doneBB);
    builder_.SetInsertPoint(okBB);
    auto next = builder_.CreateAdd(depth, builder_.getInt64(1), "rec.depth");
    builder_.CreateStore(next, depthP);
    builder_.CreateBr(doneBB);
    builder_.SetInsertPoint(doneBB);
    auto phi = builder_.CreatePHI(i64Ty, 2, "rec.entered");
    phi->addIncoming(checked, checkedBB);
    phi->addIncoming(next, okBB);
    return phi;
  }
  void emit_recursion_leave() {
    auto i64Ty = builder_.getInt64Ty();
    auto depthP = builder_.CreateConstInBoundsGEP1_64(
        builder_.getInt8Ty(), thread_state_ptr(),
        offsetof(JitThreadState, depth), "rec.p");
    auto depth = builder_.CreateLoad(i64Ty, depthP, "rec.cur");
    builder_.CreateStore(builder_.CreateSub(depth, builder_.getInt64(1)),
                         depthP);
  }

  // Inline empty-region fast path: only when an entry with id >= mark
  // exists (top_stamp > mark) does the slow-path resolution call run.
  void emit_owned_scope_exit(llvm::Value* mark) {
    if (!mark) return;
    auto i64Ty = builder_.getInt64Ty();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i8Ty = builder_.getInt8Ty();
    auto hot = builder_.CreateIntToPtr(owned_hot_ptr(), ptrTy, "owned.hot.p");
    auto stampP = builder_.CreateConstInBoundsGEP1_64(
        i8Ty, hot, offsetof(JitOwnedStack, top_stamp), "owned.stamp.p");
    auto stamp = builder_.CreateLoad(i64Ty, stampP, "owned.stamp");
    auto need = builder_.CreateICmpUGT(stamp, mark, "owned.nonempty");
    auto fn = builder_.GetInsertBlock()->getParent();
    auto slowBB = llvm::BasicBlock::Create(ctx_, "owned.exit", fn);
    auto contBB = llvm::BasicBlock::Create(ctx_, "owned.cont", fn);
    llvm::MDBuilder mdb(ctx_);
    builder_.CreateCondBr(need, slowBB, contBB,
                          mdb.createBranchWeights(1, 1u << 20));
    builder_.SetInsertPoint(slowBB);
    emit_call(module_->getOrInsertFunction(rt::owned_scope_exit,
                                           builder_.getVoidTy(), i64Ty),
              {mark});
    close_block(contBB);
    builder_.SetInsertPoint(contBB);
  }

  // Store with RC semantics into a frame-owned Value slot: releases the
  // previous contents (after replacing). Caller's `val` ownership is
  // absorbed into the slot.
  void store_slot(llvm::Value* slot, llvm::Value* val) {
    auto old = builder_.CreateLoad(valueType_, slot, "old");
    builder_.CreateStore(val, slot);
    emit_value_release(old);
  }

  // Block-pinned raw `+1`: the checked form of
  // a consumed value. Once a `+1` leaves its Owned handle it is invisible to
  // every ownership layer, so it may only be used inside the basic block
  // where it was consumed — emit_call turns every may-throw call into an
  // invoke that terminates the current block, so "same block" structurally
  // means "no unwind edge and no branch can strand it". The conversion
  // operators enforce that pin; a violation is a compiler bug and aborts
  // loudly (all build modes) rather than shipping a silent leak. Values that
  // must cross a block go through a scope slot, an OwnedPhi merge, or
  // a justified consume_unchecked().
  struct Pinned {
    llvm::Value* val_ = nullptr;
    // Pin block; null = exempt (a null sentinel or a constant %Value, which
    // carries no heap +1 — the same exemption as Owned::reg_()).
    llvm::BasicBlock* bb_ = nullptr;
    JIT* jit_ = nullptr;

    Pinned(JIT* jit, llvm::Value* val) : val_(val), jit_(jit) {
      if (jit_ && val_ && !llvm::isa<llvm::Constant>(val_))
        bb_ = jit_->builder_.GetInsertBlock();
    }

    llvm::Value* get() const {
      if (bb_ && jit_->builder_.GetInsertBlock() != bb_)
        jit_->rc_pin_violation("a consumed +1 was used outside its pin block",
                               bb_);
      return val_;
    }
    operator llvm::Value*() const { return get(); }
    llvm::Value* operator->() const { return get(); }
  };

  // RAII handle for a `+1`-owned Value during codegen: must be consumed
  // exactly once (consume() hands the +1 on); if dropped unconsumed the dtor
  // emits the release, and consuming twice asserts — making an accidental
  // leak and a double-free both structurally impossible. Manages straight-line
  // expression temporaries only; values escaping into branches/loops go
  // through the scope/slot machinery. The dtor releases at the builder's
  // *current* insertion point, so a handle must be consumed-or-dropped while
  // the builder still sits on the block where the value is live.
  struct Owned {
    JIT* jit_ = nullptr;
    llvm::Value* val_ = nullptr;
    bool consumed_ = false;
    // Index into jit_->live_owned_ while this handle owns a heap-capable
    // value; SIZE_MAX when unregistered (empty, consumed, constant scalar).
    // The registry is what lets emit_call spill every live +1 across a
    // may-throw call (the automatic unwind-temp window) — registration is
    // pure codegen bookkeeping and emits no IR.
    size_t live_idx_ = SIZE_MAX;

    Owned() = default;
    Owned(JIT* jit, llvm::Value* val) : jit_(jit), val_(val) { reg_(); }

    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;

    Owned(Owned&& o) noexcept
        : jit_(o.jit_), val_(o.val_), consumed_(o.consumed_) {
      take_registration_(o);
      o.consumed_ = true;
      o.val_ = nullptr;
    }
    Owned& operator=(Owned&& o) noexcept {
      if (this != &o) {
        release_if_owned();
        jit_ = o.jit_;
        val_ = o.val_;
        consumed_ = o.consumed_;
        take_registration_(o);
        o.consumed_ = true;
        o.val_ = nullptr;
      }
      return *this;
    }

    // A constant %Value (nil / literal scalar) can never carry a heap +1, so
    // it needs no unwind window; skipping it keeps the registry (and the
    // spill traffic) limited to values that can actually leak.
    void reg_() {
      if (!jit_ || !val_ || llvm::isa<llvm::Constant>(val_)) return;
      live_idx_ = jit_->live_owned_.size();
      jit_->live_owned_.push_back(this);
    }
    void unreg_() {
      if (live_idx_ == SIZE_MAX) return;
      auto& reg = jit_->live_owned_;
      reg[live_idx_] = reg.back();
      reg[live_idx_]->live_idx_ = live_idx_;
      reg.pop_back();
      live_idx_ = SIZE_MAX;
    }
    void take_registration_(Owned& o) {
      live_idx_ = o.live_idx_;
      o.live_idx_ = SIZE_MAX;
      if (live_idx_ != SIZE_MAX) jit_->live_owned_[live_idx_] = this;
    }

    // Emit the release iff this handle still owns a value.
    void release_if_owned() {
      if (!consumed_ && val_) jit_->emit_value_release(val_);
      unreg_();
    }

    // Read the Value's tag/data for a non-consuming use (operator dispatch,
    // coercion); ownership stays with the handle.
    llvm::Value* borrow() const { return val_; }

    // Hand the `+1` on: returns the raw Value block-pinned (usable
    // only inside the current basic block; see Pinned) and marks the handle
    // spent so its destructor stays silent. Consuming twice is a
    // codegen-time bug.
    Pinned consume() {
      return Pinned(jit_, consume_unchecked());
    }

    // The unpinned escape hatch: hands the raw `+1` on with no
    // block-crossing check. Legal only where a documented contract names
    // another releaser for every CFG edge the raw can cross (a batch handoff
    // into mutually-exclusive dispatch arms, a region-scope slot that owns
    // the value) — justify each call site in a comment; the count is
    // ratcheted by tools/checks/check_rc_discipline.sh.
    llvm::Value* consume_unchecked() {
      assert(!consumed_ && "Owned value consumed twice");
      consumed_ = true;
      unreg_();
      return val_;
    }

    // Release the `+1` now, at the current insertion point, and mark the
    // handle spent (the dtor then stays silent). The explicit-release twin of
    // `consume()` for a value that is simply dead rather than handed on — use
    // it where the release must land before later IR (e.g. a `make_*` that
    // emits) so the scope-exit dtor would place it too late.
    void drop() {
      release_if_owned();
      consumed_ = true;
    }

    ~Owned() { release_if_owned(); }
  };

  // A Pinned/OwnedPhi discipline violation: a raw `+1` crossed a basic block
  // during codegen. This is a bug in the compiler, not the user program —
  // report the codegen site (source position pins which construct) and abort
  // in every build mode, so the difftest corpus catches a violating pattern
  // the first time it is *compiled* (no runtime leak repro needed). Not a
  // CulebraError: compile()'s catch would stamp a user position on it and
  // surface it as a user-facing error.
  [[noreturn]] void rc_pin_violation(const char* what, llvm::BasicBlock* pin) {
    auto* cur = builder_.GetInsertBlock();
    fprintf(stderr,
            "[rc-pin] %s at %zu:%zu (fn %s: %s -> %s) — hold it in an Owned "
            "or a scope slot across the boundary\n",
            what, current_line_, current_column_,
            cur ? cur->getParent()->getName().str().c_str() : "?",
            pin ? pin->getName().str().c_str() : "?",
            cur ? cur->getName().str().c_str() : "?");
    abort();
  }

  // --- The automatic unwind-temp window ---
  //
  // A codegen-owned `+1` held in an `Owned` is released by a C++ destructor,
  // which the runtime's LLVM-level throw cannot run — historically every
  // "Owned live across a may-throw call" site (a binop lhs while the rhs
  // compiles, a receiver while an argument compiles, …) stranded its value on
  // the unwind edge. Instead of guarding such sites one by one, emit_call
  // spills every live, uncovered Owned into a per-function pool slot for
  // exactly the duration of each may-throw call (store before the invoke,
  // nil-clear in the continuation), and the scope-chain cleanup pads release
  // the pool (release_unwind_temps). Coverage is complete by construction:
  // the only runtime events that can unwind are the calls emit_call emits.
  //
  // live_owned_ is the registry of in-flight handles (per LLVM function),
  // unwind_temp_slots_ the slot pool (slot i is
  // reused across calls — windows never overlap at runtime, a frame executes
  // one call at a time), and unwind_covered_ the values currently excluded
  // from windows because a callee-cleans contract names another
  // unwind-edge releaser (a callee-cleans helper's guard) — spilling
  // those too would double-free, the ASan-confirmed overlap trap.
  std::vector<Owned*> live_owned_;
  std::vector<llvm::Value*> unwind_temp_slots_;
  std::vector<llvm::Value*> unwind_covered_;
  // True while a cleanup pad's own contents are being emitted: releases
  // emitted inside a pad must not re-arm windows over the pool they are
  // about to release.
  bool emitting_unwind_cleanup_ = false;

  // Entry-block slot holding the exception a cleanup region is carrying, from
  // the landingpad that receives it to the edge that hands it on. One per
  // LLVM function: a frame unwinds one exception at a time, and between those
  // two points a pad calls runtime helpers only — a user `drop` or `defer`
  // body is its own function with its own slot.
  llvm::Value* exc_slot_ = nullptr;

  llvm::Value* exception_slot() {
    if (!exc_slot_) {
      auto fn = builder_.GetInsertBlock()->getParent();
      llvm::IRBuilder<> entryB(&fn->getEntryBlock(),
                               fn->getEntryBlock().begin());
      exc_slot_ = entryB.CreateAlloca(llvm::PointerType::get(ctx_, 0), nullptr,
                                      "exc.slot");
    }
    return exc_slot_;
  }

  // --- The frame's call area ---
  //
  // A call hands its arguments over in memory (JitFn's `args`, a runtime
  // helper's Value array) and gets its result back through memory (`__ret`),
  // and the stack scan reads that memory for as long as the frame lives
  // (docs/internals/memory.md §6.2). So one area per LLVM function carries
  // every call's arguments, as wide as its widest call, and one slot every
  // result, and each call's window clears what it filled once the values are
  // handed on: a value the frame dropped is not kept by the memory it crossed.
  // One area rather than one per call site, so the frame does not grow with
  // its calls. The clears are volatile: once a callee is seen not to keep
  // `args` (`captures(none)`), nothing reads the area after the call, and a
  // plain store of nil there is a dead store the optimizer deletes.
  //
  // The clears on the exception edge are recorded as the calls are emitted:
  // emit_call notes, at the landing pad each invoke unwinds to, how much of
  // the area and whether the result slot a window had open across it, and
  // settle_call_area writes those clears once the function is complete.
  struct CallArea {
    // What a landing pad clears: the area's first `width` Values (windows
    // fill from the start, so the widest one covers every other) and,
    // with `result`, the result slot.
    struct PadClear {
      uint64_t width = 0;
      bool result = false;
    };
    llvm::Function* fn = nullptr;
    llvm::AllocaInst* args = nullptr;    // [width x Value]
    llvm::AllocaInst* result = nullptr;  // Value
    uint64_t width = 0;
    uint64_t open_width = 0;  // the open window's, 0 while none is open
    bool result_open = false;
    llvm::MapVector<llvm::BasicBlock*, PadClear> pads;
    std::vector<std::string> misuse;  // reported with the rule's breaches
  };
  CallArea call_area_;

  // The area belongs to the function being emitted, and to that one only
  // (Lowering::lower_chunk resets it per function).
  llvm::Function* call_area_fn() {
    auto* fn = builder_.GetInsertBlock()->getParent();
    assert((!call_area_.fn || call_area_.fn == fn) &&
           "the call area is one function's: reset it per function");
    call_area_.fn = fn;
    return fn;
  }

  llvm::AllocaInst* call_area_args(uint64_t n) {
    auto* fn = call_area_fn();
    if (!call_area_.args) {
      llvm::IRBuilder<> entryB(&fn->getEntryBlock(),
                               fn->getEntryBlock().begin());
      call_area_.args = entryB.CreateAlloca(
          llvm::ArrayType::get(valueType_, n), nullptr, "call.area");
    } else if (n > call_area_.width) {
      call_area_.args->setAllocatedType(llvm::ArrayType::get(valueType_, n));
    }
    call_area_.width = std::max(call_area_.width, n);
    return call_area_.args;
  }

  // Store nil over `n` Values at `at`, volatile (see CallArea), at the
  // builder's position — none at the end of a block an arm already closed.
  // A Value is one store of two zero words, which the backends write as one
  // 16-byte access, where a word at a time doubles the stores and, as each is
  // volatile, none are paired. It states the slot's own alignment, 8, for the
  // code the optimizer does not touch (`-O0`, `--jit-faststart`, a function
  // past the size cut): the slot stays 8-aligned there, and a store claiming
  // 16 would be an aligned move (`movaps` on x86-64) into it. Where the
  // optimizer runs it raises the slot, its pieces and the clears to 16 itself
  // (arm64 measured; x86-64 and Win64, with and without AVX, through LLVM's
  // own tools), and no frame is realigned. One Value per store, not the whole
  // window in one: SROA gives the piece of the area it splits off the
  // alignment of the vector it is stored as, and past 16 that is a frame
  // realigned at every entry (call_area::survivors).
  void clear_values(llvm::Value* at, uint64_t n) {
    auto* bb = builder_.GetInsertBlock();
    if (builder_.GetInsertPoint() == bb->end() && terminator_of(bb)) return;
    auto* zero = llvm::Constant::getNullValue(
        llvm::FixedVectorType::get(builder_.getInt64Ty(), 2));
    for (uint64_t k = 0; k < n; ++k)
      builder_.CreateAlignedStore(
          zero, builder_.CreateConstInBoundsGEP1_64(valueType_, at, k),
          llvm::Align(8), /*isVolatile=*/true);
  }

  // The window every call that passes Values in memory goes through: fill the
  // area with `args`, emit through `call` the one call that reads it (it gets
  // the area, null for no arguments), then clear what was filled. Windows do not
  // nest — a call's arguments are all in slots before its window opens — so
  // one area serves the whole function.
  template <class F>
  auto with_call_area(llvm::ArrayRef<llvm::Value*> args, F&& call) {
    if (args.empty())
      return call(
          llvm::ConstantPointerNull::get(llvm::PointerType::get(ctx_, 0)));
    if (call_area_.open_width)
      call_area_.misuse.push_back("a call window opened inside another");
    auto* area = call_area_args(args.size());
    for (size_t k = 0; k < args.size(); ++k)
      builder_.CreateStore(args[k],
                           builder_.CreateConstInBoundsGEP1_64(valueType_,
                                                               area, k));
    call_area_.open_width = args.size();
    auto r = call(static_cast<llvm::Value*>(area));
    call_area_.open_width = 0;
    clear_values(area, args.size());
    return r;
  }

  // The slot a call's result comes back through (`__ret`), opened for the
  // one call that writes it; take_call_result, or with_call_out_pair for a
  // helper that writes it through two pointers, reads it, clears it and
  // closes it.
  llvm::Value* open_call_result() {
    auto* fn = call_area_fn();
    if (!call_area_.result) {
      llvm::IRBuilder<> entryB(&fn->getEntryBlock(),
                               fn->getEntryBlock().begin());
      call_area_.result = entryB.CreateAlloca(valueType_, nullptr,
                                              "call.result");
    }
    note_result_slot_taken();
    call_area_.result_open = true;
    return call_area_.result;
  }
  // A call that takes the result slot (or, off Win64, a Value-returning call
  // in its place) while another call's result is still in it, as a
  // with_call_out callback calling such a helper would: reported with the
  // rule's breaches, alike on every platform.
  void note_result_slot_taken() {
    if (call_area_.result_open)
      call_area_.misuse.push_back("a call made while the result slot is open");
  }
  void close_call_result() {
    clear_values(call_area_.result, 1);
    call_area_.result_open = false;
  }
  llvm::Value* take_call_result(const llvm::Twine& name = "") {
    auto* v = builder_.CreateLoad(valueType_, call_area_.result, name);
    close_call_result();
    return v;
  }

  // The same slot for a runtime helper that answers through a pair of out
  // pointers: `call` emits the call with the slot's two words, and what the
  // helper wrote there is read back, as `first` and `second`, and the slot
  // cleared at once.
  template <class F>
  std::pair<llvm::Value*, llvm::Value*> with_call_out_pair(
      F&& call, llvm::Type* first, llvm::Type* second,
      const llvm::Twine& name = "") {
    auto* slot = open_call_result();
    auto* p0 = builder_.CreateStructGEP(valueType_, slot, 0);
    auto* p1 = builder_.CreateStructGEP(valueType_, slot, 1);
    call(p0, p1);
    std::pair<llvm::Value*, llvm::Value*> r{
        builder_.CreateLoad(first, p0, name + ".0"),
        builder_.CreateLoad(second, p1, name + ".1")};
    close_call_result();
    return r;
  }
  // A Value handed back as `uint8_t* out_tag, int64_t* out_data`. The tag is
  // read as the byte the helper wrote, not as the field's eight.
  template <class F>
  llvm::Value* with_call_out(F&& call, const llvm::Twine& name = "") {
    auto [tag, data] = with_call_out_pair(std::forward<F>(call),
                                          builder_.getInt8Ty(),
                                          builder_.getInt64Ty(), name);
    return make_value(tag, data);
  }

  // An invoke emitted while a window is open, or the result slot is, takes
  // what is open (a window holds only the call it fills for: the rule's
  // (ii)), and its landing pad is to clear that on the exception edge. Keyed
  // by the invoke's own unwind destination, which is what the throw reaches.
  // The three invokes made without emit_call (the rethrow relay, the two
  // around a defer) are made with no window open; one that ever is would
  // be reported by the rule, as a fill followed by a call that does not
  // take it.
  void note_call_area_unwind(llvm::InvokeInst& inv) {
    if (!call_area_.open_width && !call_area_.result_open) return;
    auto& clear = call_area_.pads[inv.getUnwindDest()];
    clear.width = std::max(clear.width, call_area_.open_width);
    clear.result |= call_area_.result_open;
  }

  // The exception edge of every window. A callee that throws leaves the
  // area and the result slot holding what the window put there, and the
  // window's own clear is on the normal edge only. So once the function is
  // complete, each landing pad an invoke taking either unwinds to begins by
  // clearing what emit_call recorded for it. A landing pad an invoke unwinds
  // to is never erased (CleanupPad::open erases only one nothing reaches),
  // so every recorded pad is still in the function. The pads are chained
  // (docs/internals/vm.md §7.2), so a throw lands once per frame and the
  // normal path pays nothing.
  void settle_call_area(llvm::Function& fn) {
    auto& ca = call_area_;
    assert((ca.pads.empty() || ca.fn == &fn) &&
           "settled in the function it belongs to");
    {
      llvm::IRBuilderBase::InsertPointGuard keep(builder_);
      for (auto& [pad, clear] : ca.pads) {
        builder_.SetInsertPoint(pad, pad->getFirstInsertionPt());
        builder_.SetCurrentDebugLocation(
            pad->getLandingPadInst()->getDebugLoc());
        if (clear.width) clear_values(ca.args, clear.width);
        if (clear.result) clear_values(ca.result, 1);
      }
    }
    if (ca.open_width) ca.misuse.push_back("a call window is still open");
    if (ca.result_open) ca.misuse.push_back("the result slot is still open");
    if (!check_call_area()) return;
    auto t0 = std::chrono::steady_clock::now();
    auto breaches = vm::call_area::breaches(fn);
    for (const auto& m : ca.misuse)
      breaches.push_back(std::format("(ii) {}: {}", fn.getName().str(), m));
    call_area_checks_.functions++;
    call_area_checks_.time += std::chrono::steady_clock::now() - t0;
    abort_on_call_area_breaches(breaches);
  }
  // A breach of the call area's rule, as lowered or after the optimizer: each
  // printed as a `[call-area]` line, then the process stops.
  static void abort_on_call_area_breaches(
      const std::vector<std::string>& breaches) {
    for (const auto& b : breaches)
      std::fprintf(stderr, "[call-area] %s\n", b.c_str());
    if (!breaches.empty()) abort();
  }

  // How many functions settle_call_area checked, and the time it took, for
  // the `check` line of CULEBRA_JIT_TIME_PASSES: the sign that the check ran,
  // which a lane that turns it on can require
  // (tools/checks/check_call_area_live.sh).
  struct CallAreaChecks {
    size_t functions = 0;
    std::chrono::steady_clock::duration time{};
  };
  CallAreaChecks call_area_checks_;
  void report_call_area_checks() const {
    if (!time_passes() || !check_call_area()) return;
    std::fprintf(
        stderr, "[jit-time] %-8s %8.1f ms  %zu functions, as lowered\n",
        "check",
        std::chrono::duration<double, std::milli>(call_area_checks_.time)
            .count(),
        call_area_checks_.functions);
  }

  // The call area's rule after the optimizer (call_area::survivors), over
  // every function it optimized, when check_call_area() holds: a breach is
  // printed and aborts, as settle_call_area's do, and with
  // CULEBRA_JIT_TIME_PASSES the check prints its own line.
  static void check_call_area_survivors(llvm::Module& mod) {
    auto t0 = std::chrono::steady_clock::now();
    size_t functions = 0;
    std::vector<std::string> breaches;
    for (auto& f : mod) {
      if (!vm::call_area::optimized(f)) continue;
      ++functions;
      auto found = vm::call_area::survivors(f);
      breaches.insert(breaches.end(), found.begin(), found.end());
    }
    time_phase("check", t0, std::format("{} functions, optimized", functions));
    abort_on_call_area_breaches(breaches);
  }

  // Whether the call area's rule (jit/call_area_rule.h) is checked, on the
  // lowered IR (settle_call_area) and after the optimizer
  // (check_call_area_survivors): always when asserts are on, and in a
  // release build when CULEBRA_JIT_CHECK_CALL_AREA is set.
  static bool check_call_area() {
#ifndef NDEBUG
    return true;
#else
    static const bool on =
        std::getenv("CULEBRA_JIT_CHECK_CALL_AREA") != nullptr;
    return on;
#endif
  }

  void cover_on_unwind(const std::vector<llvm::Value*>& vals) {
    unwind_covered_.insert(unwind_covered_.end(), vals.begin(), vals.end());
  }
  void uncover_on_unwind(const std::vector<llvm::Value*>& vals) {
    // Erase by value (last occurrence): guards may close out of strict LIFO
    // order: the bookkeeping does not rely on covers closing LIFO.
    for (auto* v : vals) {
      auto it = std::find(unwind_covered_.rbegin(), unwind_covered_.rend(), v);
      if (it != unwind_covered_.rend()) unwind_covered_.erase(std::next(it).base());
    }
  }

  // Scoped callee-cleans declaration: while alive, the calls emitted have a
  // callee-side cleaner for `vals` on the unwind edge (an operator helper's
  // body-wide release, a pending-guard window), so the automatic unwind-temp
  // window skips them — each edge keeps exactly one releaser.
  struct UnwindCovered {
    JIT* jit_;
    std::vector<llvm::Value*> vals_;
    UnwindCovered(JIT* jit, std::vector<llvm::Value*> vals)
        : jit_(jit), vals_(std::move(vals)) {
      jit_->cover_on_unwind(vals_);
    }
    ~UnwindCovered() { jit_->uncover_on_unwind(vals_); }
    UnwindCovered(const UnwindCovered&) = delete;
    UnwindCovered& operator=(const UnwindCovered&) = delete;
  };

  // Spill every live, uncovered Owned `+1` into a pool slot for the duration
  // of one may-throw call. Returns the number of slots armed.
  size_t open_unwind_window() {
    // Diagnostic kill switch (CULEBRA_GC_NEVER's sibling): compiling with the
    // windows off discriminates "window double-free" from a pre-existing
    // over-release when bisecting an ASan report.
    static bool disabled =
        std::getenv("CULEBRA_JIT_NO_UNWIND_TEMPS") != nullptr;
    if (disabled || emitting_unwind_cleanup_ || live_owned_.empty()) return 0;
    size_t n = 0;
    for (auto* o : live_owned_) {
      if (std::find(unwind_covered_.begin(), unwind_covered_.end(), o->val_) !=
          unwind_covered_.end())
        continue;
      if (n == unwind_temp_slots_.size())
        unwind_temp_slots_.push_back(make_pending_guard());
      builder_.CreateStore(o->val_, unwind_temp_slots_[n++]);
    }
    return n;
  }
  void close_unwind_window(size_t n) {
    for (size_t i = 0; i < n; i++) clear_pending_guard(unwind_temp_slots_[i]);
  }

  // Release (then nil-clear, so an outer pad on the same unwind chain no-ops)
  // the unwind-temp pool. Runs at the top of every scope-family cleanup pad —
  // before the region's defers, matching the interpreter, where the throwing
  // expression's temporaries die as its eval frames unwind, ahead of any
  // enclosing block's defers.
  //
  // A window fills the pool from slot 0 up and clears it again in the call's
  // continuation, so above the widest window every slot is nil and its
  // release is dead code — releasing the whole pool is always safe.
  void release_unwind_temps() {
    for (size_t i = 0; i < unwind_temp_slots_.size(); i++)
      release_pending_guard(unwind_temp_slots_[i]);
  }

  // RAII flag for emitting a cleanup pad's contents (scope teardown,
  // construction cleanup): suppresses window arming inside the pad.
  struct UnwindCleanupEmission {
    JIT* jit_;
    bool prev_;
    explicit UnwindCleanupEmission(JIT* jit)
        : jit_(jit), prev_(jit->emitting_unwind_cleanup_) {
      jit->emitting_unwind_cleanup_ = true;
    }
    ~UnwindCleanupEmission() { jit_->emitting_unwind_cleanup_ = prev_; }
    UnwindCleanupEmission(const UnwindCleanupEmission&) = delete;
    UnwindCleanupEmission& operator=(const UnwindCleanupEmission&) = delete;
  };

  // One lexical cleanup region's throw path: its landingpad entries, the
  // releases they run, and the single edge that carries the throw onward.
  //
  // A cleanup pad does not handle the exception — it runs what the region
  // owes (in-flight temporaries, defers, scope slots, an iterator's dispose)
  // and hands the still-in-flight throw to the enclosing region, or out of
  // the function. So it never opens the exception: the ABI's handler count
  // stays untouched until the pad that does handle it opens and closes it
  // once, which is what lets libsupc++ free the exception object. Clang emits
  // a cleanup the same way, chaining a function's cleanups by branches; culebra
  // differs in the catch-all clause (see emit_landingpad) and so in leaving
  // the function by a re-raise (emit_unwind_onward).
  //
  // A region is two blocks, as an enclosing region is entered two ways: its
  // landing, where a throw from its own range lands, and its body, where that
  // landing and the regions nested in it go on. A frame lands once, at the
  // innermost region its throw came from (a try the throw is not culebra's
  // passes it on through one more, emit_handler_rethrow's relay), and its
  // regions follow each other by branches out to the frame's exit.
  //
  // Entries, releases and exit are one object so a region cannot be opened
  // without being continued: the destructor emits the exit, at the current
  // insertion point — `open` leaves the builder in the region's body (or its
  // landing, for one with no body of its own), which is where a single-entry
  // region's releases go; a multi-entry region (the frame's ladder) points
  // the builder at the end of its shared descent chain before this object
  // dies.
  class CleanupPad {
   public:
    // `outerBody`: the body of the enclosing region in this function, or null
    // at the frame.
    CleanupPad(JIT& jit, llvm::BasicBlock* outerBody)
        : jit_(jit),
          outer_(outerBody),
          saved_insert_(jit.builder_.GetInsertBlock()),
          cleanup_scope_(&jit) {}

    // Make `landing` an entry of this region, going on into `body` when the
    // region has one — and return whether the region is entered at all. A
    // landing nothing unwinds to is erased, and so is a body nothing reaches,
    // neither that landing nor a branch from a region nested in it. That is
    // the can-throw gate every region has: one whose range cannot throw costs
    // nothing.
    bool open(llvm::BasicBlock* landing, const char* name,
              llvm::BasicBlock* body = nullptr) {
      bool landed = !llvm::pred_empty(landing);
      if (landed) {
        // A landingpad needs the function to carry a personality; a function
        // with no try/defer of its own never set one. Idempotent.
        auto fn = landing->getParent();
        if (!fn->hasPersonalityFn())
          fn->setPersonalityFn(jit_.get_personality_fn());
        jit_.emit_landingpad(landing, name, /*open=*/false);
        if (body) jit_.builder_.CreateBr(body);
      } else {
        landing->eraseFromParent();
      }
      if (body) {
        if (llvm::pred_empty(body)) {
          body->eraseFromParent();
          return false;
        }
        jit_.builder_.SetInsertPoint(body);
      } else if (!landed) {
        return false;
      }
      opened_ = true;
      return true;
    }

    ~CleanupPad() {
      if (opened_ && !terminator_of(jit_.builder_.GetInsertBlock()))
        jit_.emit_unwind_onward(outer_);
      jit_.builder_.SetInsertPoint(saved_insert_);
    }

    CleanupPad(const CleanupPad&) = delete;
    CleanupPad& operator=(const CleanupPad&) = delete;

   private:
    JIT& jit_;
    llvm::BasicBlock* outer_;
    llvm::BasicBlock* saved_insert_;
    UnwindCleanupEmission cleanup_scope_;
    bool opened_ = false;
  };

  // Wrap a freshly produced `+1`-owned Value in an ownership handle.
  Owned own(llvm::Value* val) { return Owned(this, val); }

  // Consume a batch of Owned values into raw `+1` Values at the single
  // handoff point into the raw call emitters. The raws may be referenced
  // from mutually-exclusive dispatch branches (method/UFCS, call/__call__),
  // so each +1 is still consumed exactly once per runtime path. Takes the
  // vector by rvalue so the spent handles can't linger at the call site.
  std::vector<llvm::Value*> consume_all(std::vector<Owned>&& vals) {
    std::vector<llvm::Value*> raw;
    raw.reserve(vals.size());
    // Batch handoff into mutually-exclusive dispatch arms: each raw still
    // consumed exactly once per runtime path (see the contract above), so
    // the block-pin check does not apply.
    for (auto& v : vals) raw.push_back(v.consume_unchecked());
    return raw;
  }

  // Owned merge: the checked way to join per-arm `+1` results into a
  // `%Value` phi. Each incoming is captured *in its arm block* — either
  // consumed out of an Owned on the spot (window-covered until that instant)
  // or, for a raw, proven to be a constant or produced in the current block
  // (an intervening may-throw call would have terminated the block). finish()
  // then verifies every recorded arm still branches straight to the merge
  // block — an emit_call slipped in after add_incoming would have
  // re-terminated the arm toward its call.cont, i.e. an unwind edge crossed
  // the bare value — and builds the phi at the merge front. Emits exactly
  // the IR the hand-written CreatePHI/addIncoming pattern did: the safety is
  // codegen-time bookkeeping, not extra instructions.
  struct OwnedPhi {
    JIT* jit_;
    std::string name_;
    std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incoming_;

    OwnedPhi(JIT* jit, std::string name) : jit_(jit), name_(std::move(name)) {}

    void add_incoming(Owned&& v) {
      incoming_.emplace_back(v.consume_unchecked(),
                             jit_->builder_.GetInsertBlock());
    }
    void add_incoming(llvm::Value* v) {
      if (v && !llvm::isa<llvm::Constant>(v) && !produced_here_(v))
        jit_->rc_pin_violation("a raw phi incoming was produced outside the "
                               "current arm block",
                               llvm::isa<llvm::Instruction>(v)
                                   ? llvm::cast<llvm::Instruction>(v)
                                         ->getParent()
                                   : nullptr);
      incoming_.emplace_back(v, jit_->builder_.GetInsertBlock());
    }

    // A raw incoming is safe when nothing throw-capable ran while it was
    // bare: produced in the current block (emit_call splits blocks on every
    // may-throw call, so block identity implies that), or produced by the
    // invoke whose normal destination the builder now sits on (the value is
    // born on that edge; its own unwind edge never materialises it).
    bool produced_here_(llvm::Value* v) const {
      auto* inst = llvm::dyn_cast<llvm::Instruction>(v);
      if (!inst) return false;
      auto* cur = jit_->builder_.GetInsertBlock();
      if (inst->getParent() == cur) return true;
      auto* inv = llvm::dyn_cast<llvm::InvokeInst>(inst);
      return inv && inv->getNormalDest() == cur;
    }

    // Build the phi. The caller has already terminated every arm toward
    // `mergeBB` and (typically) sits at the merge; the phi is inserted at
    // the block front so it composes with sibling scalar phis regardless of
    // call order.
    Owned finish(llvm::BasicBlock* mergeBB) {
      for (auto& [v, bb] : incoming_) {
        auto* term = terminator_of(bb);
        bool targets_merge = false;
        for (unsigned i = 0; term && i < term->getNumSuccessors(); ++i)
          if (term->getSuccessor(i) == mergeBB) targets_merge = true;
        if (!targets_merge)
          jit_->rc_pin_violation(
              "a phi arm no longer branches to its merge block (a may-throw "
              "call was emitted after add_incoming)", bb);
        (void)v;
      }
      auto saved = jit_->builder_.saveIP();
      jit_->builder_.SetInsertPoint(mergeBB, mergeBB->begin());
      auto phi = jit_->builder_.CreatePHI(jit_->valueType_,
                                          incoming_.size(), name_);
      for (auto& [v, bb] : incoming_) phi->addIncoming(v, bb);
      jit_->builder_.restoreIP(saved);
      return Owned(jit_, phi);
    }
  };

  // One refcount helper call. Both helpers open with the same
  // `_is_refcounted_value_tag` guard (rt_mem.inc.h), so a tag the emitter already
  // knows answers it here: the call is simply not emitted, rather than emitted
  // for DropSettledRefcounts to sweep back out.
  void emit_refcount_call(const char* sym, llvm::Value* tag,
                          llvm::Value* data) {
    if (auto* k = llvm::dyn_cast<llvm::ConstantInt>(tag))
      if (!_is_refcounted_value_tag(static_cast<int8_t>(k->getZExtValue())))
        return;
    emit_call(module_->getOrInsertFunction(sym, builder_.getVoidTy(),
                                           builder_.getInt8Ty(),
                                           builder_.getInt64Ty()),
              {tag, data});
  }

  // Emit IR to retain a Value: a no-op for a non-refcounted tag, and one
  // increment for every other. Every refcounted payload keeps its count at
  // offset 0 (the invariant the collector reads through too), so behind the
  // hoisted tag test the increment is a load and a store rather than a call
  // into the runtime whose whole body would be that load and store. The
  // test stays a branch: a branchless form (select the payload or a sink
  // word, then read-modify-write unconditionally) was measured, and every
  // scalar retain then serialised on the sink through the store-forwarding
  // chain — a one-line call went from 10 to 28 ns. A constant tag settles
  // the whole thing at emission.
  void emit_value_retain(llvm::Value* val) {
    auto tag = extract_tag(val);
    auto data = extract_data(val);
    if (auto* k = llvm::dyn_cast<llvm::ConstantInt>(tag))
      if (!_is_refcounted_value_tag(static_cast<int8_t>(k->getZExtValue())))
        return;
    auto i64Ty = builder_.getInt64Ty();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto live = builder_.CreateAnd(
        emit_tag_is_refcounted(tag),
        builder_.CreateICmpNE(data, builder_.getInt64(0)), "rc.live");
    auto* fn = builder_.GetInsertBlock()->getParent();
    auto ownedBB = llvm::BasicBlock::Create(ctx_, "rc.retain", fn);
    auto contBB = llvm::BasicBlock::Create(ctx_, "rc.cont", fn);
    builder_.CreateCondBr(live, ownedBB, contBB);
    builder_.SetInsertPoint(ownedBB);
    auto p = builder_.CreateIntToPtr(data, ptrTy, "rc.p");
    auto count = builder_.CreateLoad(i64Ty, p, "rc.count");
    builder_.CreateStore(builder_.CreateAdd(count, builder_.getInt64(1)), p);
    close_block(contBB);
    builder_.SetInsertPoint(contBB);
  }

  // Borrow → +1. The caller passes a value it does not own (an element read
  // straight out of a container, a receiver it only borrows) and takes
  // ownership of the result, so whatever slot receives it releases
  // symmetrically. One named seam for the conversion instead of a bare retain
  // at each site.
  llvm::Value* emit_borrow_to_owned(llvm::Value* val) {
    emit_value_retain(val);
    return val;
  }

  // `_is_refcounted_value_tag` as IR: does this tag name a value release and
  // retain do any work for? The mask is folded out of the predicate itself, so
  // a tag that joins the set joins here too. Every refcounted tag is small; the
  // range test is what keeps the sentinels out (TAG_KWREST 125, TAG_NO_SELF
  // 126, TAG_UNFILLED 127) without a poison shift. Keep the range test:
  // folding the sentinels under `& 31` instead defeats tune_backend's
  // coalescer bound (measured, vm.md §7).
  llvm::Value* emit_tag_is_refcounted(llvm::Value* tag) {
    constexpr uint32_t kMask = [] {
      uint32_t m = 0;
      for (int t = 0; t < 32; ++t)
        if (_is_refcounted_value_tag(static_cast<int8_t>(t))) m |= 1u << t;
      return m;
    }();
    static_assert(kMask != 0, "no refcounted tag fits the mask any more");
    auto i32 = builder_.getInt32Ty();
    auto t = builder_.CreateZExt(tag, i32, "rc.tag");
    auto in_range = builder_.CreateICmpULT(t, builder_.getInt32(32));
    auto bit = builder_.CreateAnd(
        builder_.CreateLShr(builder_.getInt32(kMask),
                            builder_.CreateAnd(t, builder_.getInt32(31))),
        builder_.getInt32(1));
    return builder_.CreateAnd(
        in_range, builder_.CreateICmpNE(bit, builder_.getInt32(0)), "rc.owned");
  }

  void emit_value_release(llvm::Value* val) {
    // An undef %Value carries no ownership, so there is nothing to release.
    // Emitting release(undef,undef) is actively unsafe: at -O0 the call reads
    // whatever garbage the arg registers hold and derefs `data` whenever the
    // tag byte lands on a refcounted value (SIGBUS). Producers should yield a
    // real %Value (nil) instead — `compile()` asserts that — but this stays a
    // permanent backstop since releasing undef is never meaningful.
    if (llvm::isa<llvm::UndefValue>(val)) return;
    auto tag = extract_tag(val);
    auto data = extract_data(val);
    // A tag the emitter already knows needs no branch at all.
    if (llvm::isa<llvm::ConstantInt>(tag)) {
      emit_refcount_call(rt::value_release, tag, data);
      return;
    }
    // The helper's own first act is this test, but reaching it costs a call
    // into an opaque symbol — and on the frame path most of what a release
    // sees is a Long, a Float or an absent receiver. Hoisting the test into
    // the caller made a one-line function call 17% cheaper. The helper keeps
    // its copy: this is a fast path, not the contract.
    auto* fn = builder_.GetInsertBlock()->getParent();
    auto ownedBB = llvm::BasicBlock::Create(ctx_, "rc.release", fn);
    auto contBB = llvm::BasicBlock::Create(ctx_, "rc.cont", fn);
    auto* test =
        builder_.CreateCondBr(emit_tag_is_refcounted(tag), ownedBB, contBB);
    // A function past the cut releases in its pads without the test
    // (settle_pad_release_tests).
    if (emitting_unwind_cleanup_)
      test->setMetadata(kPadReleaseTest, llvm::MDNode::get(ctx_, {}));
    builder_.SetInsertPoint(ownedBB);
    emit_refcount_call(rt::value_release, tag, data);
    close_block(contBB);
    builder_.SetInsertPoint(contBB);
  }


  void emit_cell_retain(llvm::Value* cellPtr) {
    emit_call(
        module_->getOrInsertFunction(rt::cell_retain,
                                     builder_.getVoidTy(),
                                     llvm::PointerType::get(ctx_, 0)),
        {cellPtr});
  }

  void emit_cell_release(llvm::Value* cellPtr) {
    emit_call(
        module_->getOrInsertFunction(rt::cell_release,
                                     builder_.getVoidTy(),
                                     llvm::PointerType::get(ctx_, 0)),
        {cellPtr});
  }

  llvm::Value* current_line_val() {
    return builder_.getInt64(static_cast<int64_t>(current_line_));
  }
  llvm::Value* current_column_val() {
    return builder_.getInt64(static_cast<int64_t>(current_column_));
  }

  // Declare (or fetch) a runtime helper and stamp `noreturn` on it.
  // Every emit_*_throw goes through here so the optimizer treats the
  // call site as terminating.
  llvm::FunctionCallee declare_noreturn(
      const char* name,
      llvm::ArrayRef<llvm::Type*> args) {
    auto fnTy = llvm::FunctionType::get(builder_.getVoidTy(), args, false);
    auto callee = module_->getOrInsertFunction(name, fnTy);
    if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
      fn->setDoesNotReturn();
    }
    return callee;
  }

  // Emit a `culebra_runtime_immutable_assign(name, line, col)` call
  // that always throws — `compile_assignment` uses this to halt the
  // current path before storing into a non-mut slot.
  void emit_immutable_assign_throw(const std::string& name,
                                    size_t line, size_t col) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto namePtr = get_or_create_global_str(name, ".imm.name");
    emit_call(
        declare_noreturn(rt::immutable_assign,
                         {ptrTy, builder_.getInt64Ty(),
                          builder_.getInt64Ty()}),
        {namePtr, builder_.getInt64(line), builder_.getInt64(col)});
  }


  // "Receiver has an own slot `name`" as an i1, while the receiver value is
  // still live (before any swap/release at the call site). A name scan, so a
  // caller runs it only after the cheaper tests miss. Constant false for a
  // name that is no built-in's.
  llvm::Value* emit_has_own_field(llvm::Value* receiver,
                                   const std::string& name) {
    if (!culebra::is_builtin_method_name(name)) return builder_.getFalse();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto keyPtr = get_or_create_global_str(name, ".hof.key");
    return emit_call(
        module_->getOrInsertFunction(
            rt::object_has_own_field, builder_.getInt1Ty(),
            builder_.getInt8Ty(), builder_.getInt64Ty(), ptrTy),
        {extract_tag(receiver), extract_data(receiver), keyPtr},
        "has.own.field");
  }

  // Reject a bare reference to a value-type built-in method (`let m = x.map`):
  // it is dispatched inline with no closure to hand back, so it's not a
  // first-class value on either backend. `propResult` is the property-get
  // result — Nil for such a method (and for any receiver simply lacking the
  // property); a user-defined property resolves to a non-Nil value (or, when
  // nil-valued, is found by the cold helper) and stays first-class. A Nil
  // result branches to a cold runtime check that consults the receiver's
  // actual builtin table (the interp's reject fires per receiver type): it
  // throws only when the interp would, so `C.join` / `{}.map` read as nil
  // like every other miss. `receiver` must still be owned-live at this
  // point. No-op when `name` isn't a built-in method name.
  void emit_reject_bare_builtin_method(llvm::Value* propResult,
                                       llvm::Value* receiver,
                                       const std::string& name,
                                       int64_t line, int64_t col) {
    if (!culebra::is_builtin_method_name(name)) return;
    auto fn = builder_.GetInsertBlock()->getParent();
    auto isNil = builder_.CreateICmpEQ(extract_tag(propResult),
                                       builder_.getInt8(TAG_NIL));
    // Only a Nil result can be a miss; the helper finds a user property of
    // this name (own or proto, even nil-valued) and lets it stand, so a field
    // that shares a built-in's name (`dot`) reads at no extra cost.
    auto coldBB = llvm::BasicBlock::Create(ctx_, "bm.check", fn);
    auto contBB = llvm::BasicBlock::Create(ctx_, "bm.cont", fn);
    builder_.CreateCondBr(isNil, coldBB, contBB);
    builder_.SetInsertPoint(coldBB);
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto keyPtr = get_or_create_global_str(name, ".bm.key");
    emit_call(
        module_->getOrInsertFunction(
            rt::bare_builtin_reject, builder_.getVoidTy(),
            builder_.getInt8Ty(), builder_.getInt64Ty(), ptrTy,
            builder_.getInt64Ty(), builder_.getInt64Ty()),
        {extract_tag(receiver), extract_data(receiver), keyPtr,
         builder_.getInt64(line), builder_.getInt64(col)});
    builder_.CreateBr(contBB);
    builder_.SetInsertPoint(contBB);
  }


  // Generic compile-time-detected error → runtime throw. Used to
  // migrate previously-uncatchable `throw culebra::CulebraError(...)`
  // sites in `compile_*` so `try { ... } catch e { ... }` can observe
  // them the same way interp does.
  void emit_throw_error(const char* kind, const std::string& msg,
                         size_t line, size_t col) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto kindPtr = get_or_create_global_str(kind, ".thr.kind");
    auto msgPtr = get_or_create_global_str(msg, ".thr.msg");
    emit_call(
        declare_noreturn(rt::throw_error,
                         {ptrTy, ptrTy, builder_.getInt64Ty(),
                          builder_.getInt64Ty()}),
        {kindPtr, msgPtr,
         builder_.getInt64(line), builder_.getInt64(col)});
  }

  // rt::method_not_callable: a method call's callee is not a Function.
  // `member` is the name the site read it by (null where it recorded none),
  // `recv` the value it read it from.
  void emit_method_not_callable(llvm::Value* line, llvm::Value* col,
                                llvm::Value* callee_tag, const char* member,
                                llvm::Value* recv) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto i8Ty = builder_.getInt8Ty();
    emit_call(module_->getOrInsertFunction(rt::method_not_callable,
                                           builder_.getVoidTy(), i64Ty, i64Ty,
                                           i8Ty, ptrTy, i8Ty, i64Ty),
              {line, col, callee_tag,
               member ? static_cast<llvm::Value*>(
                            builder_.CreateGlobalString(member))
                      : llvm::ConstantPointerNull::get(ptrTy),
               extract_tag(recv), extract_data(recv)});
  }

  // Emit a typed type-error throw with "expected X, got Y" context.
  // `expected` is a compile-time string literal; `got_tag` is the i8
  // LLVM value of the actual operand's runtime tag (e.g. extract_tag(v)).
  void emit_type_error_typed(const char* expected, llvm::Value* got_tag) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto exp_str = builder_.CreateGlobalString(expected);
    emit_call(
        module_->getOrInsertFunction(rt::type_error_typed,
                                     builder_.getVoidTy(),
                                     builder_.getInt64Ty(),
                                     builder_.getInt64Ty(),
                                     ptrTy,
                                     builder_.getInt8Ty()),
        {current_line_val(), current_column_val(), exp_str, got_tag});
  }

  // rt::member_set_reject: a member write on a receiver that is no Object.
  void emit_member_set_reject(std::string_view key, llvm::Value* got_tag) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    emit_call(module_->getOrInsertFunction(rt::member_set_reject,
                                           builder_.getVoidTy(), i64Ty, i64Ty,
                                           ptrTy, builder_.getInt8Ty()),
              {current_line_val(), current_column_val(),
               get_or_create_global_str(key, ".set.key"), got_tag});
  }

  void emit_div_zero() {
    emit_call(
        module_->getOrInsertFunction(rt::div_zero,
                                     builder_.getVoidTy(),
                                     builder_.getInt64Ty(),
                                     builder_.getInt64Ty()),
        {current_line_val(), current_column_val()});
  }

  // MIN / -1 wraps like the rest of Long arithmetic (language.md:
  // "Overflow wraps") -- sdiv/srem on that pair is poison (and SIGFPE on
  // x86), so the divisor is nudged to 1 on the edge and the wrapped
  // answer (MIN for /, 0 for %) selected in. Branch-free: two icmps and
  // two selects that the optimizer folds away for constant operands.
  llvm::Value* emit_wrapping_sdiv(llvm::Value* ld, llvm::Value* rd,
                                  bool rem) {
    auto min = llvm::ConstantInt::get(builder_.getInt64Ty(),
                                      std::numeric_limits<int64_t>::min());
    auto neg1 = llvm::ConstantInt::get(builder_.getInt64Ty(), -1);
    auto one = llvm::ConstantInt::get(builder_.getInt64Ty(), 1);
    auto edge = builder_.CreateAnd(builder_.CreateICmpEQ(ld, min, "l.min"),
                                   builder_.CreateICmpEQ(rd, neg1, "r.neg1"),
                                   "div.edge");
    auto safe = builder_.CreateSelect(edge, one, rd, "div.safe");
    if (rem) {
      auto r = builder_.CreateSRem(ld, safe, "mod");
      return builder_.CreateSelect(
          edge, llvm::ConstantInt::get(builder_.getInt64Ty(), 0), r, "mod.w");
    }
    auto q = builder_.CreateSDiv(ld, safe, "div");
    return builder_.CreateSelect(edge, min, q, "div.w");
  }

  // Emit a divide-by-zero check on `divisor`. On zero, throws via
  // emit_div_zero (terminates the basic block); otherwise leaves the
  // builder positioned at the ok-path BB, ready for SDiv/SRem/FDiv/FRem.
  // The compare is selected from `divisor`'s LLVM type; `label_prefix`
  // is used for both BB IR labels (e.g. "div", "fdiv", "mod").
  void emit_div_zero_guard(llvm::Value* divisor, const char* label_prefix) {
    auto fn = builder_.GetInsertBlock()->getParent();
    llvm::Value* isZero;
    if (divisor->getType()->isFloatingPointTy()) {
      auto zero = llvm::ConstantFP::get(divisor->getType(), 0.0);
      isZero = builder_.CreateFCmpOEQ(divisor, zero, "iszero");
    } else {
      auto zero = llvm::ConstantInt::get(divisor->getType(), 0);
      isZero = builder_.CreateICmpEQ(divisor, zero, "iszero");
    }
    auto zeroBB = llvm::BasicBlock::Create(
        ctx_, std::string(label_prefix) + ".zero", fn);
    auto okBB = llvm::BasicBlock::Create(
        ctx_, std::string(label_prefix) + ".ok", fn);
    builder_.CreateCondBr(isZero, zeroBB, okBB);
    builder_.SetInsertPoint(zeroBB);
    emit_div_zero();
    builder_.CreateUnreachable();
    builder_.SetInsertPoint(okBB);
  }


  // One type check site's cache of its interned annotation, shared by the
  // module's checks against the same text: null until the first check
  // fills it (_culebra_site_annotation), since no address survives into
  // an AOT binary.
  std::unordered_map<std::string, llvm::Constant*> type_site_cache_;
  llvm::Constant* type_site_cache(std::string_view text) {
    auto [it, fresh] = type_site_cache_.try_emplace(std::string(text));
    if (fresh) {
      auto ptrTy = llvm::PointerType::get(ctx_, 0);
      it->second = new llvm::GlobalVariable(
          *module_, ptrTy, /*isConstant=*/false,
          llvm::GlobalValue::PrivateLinkage,
          llvm::ConstantPointerNull::get(ptrTy), ".type.site");
    }
    return it->second;
  }

  // Cache of compile-time string constants to avoid duplicate globals per
  // emission.
  std::unordered_map<std::string, llvm::Constant*> global_str_cache_;
  llvm::Constant* get_or_create_global_str(std::string_view s,
                                           const char* name_hint) {
    std::string key(s);
    auto it = global_str_cache_.find(key);
    if (it != global_str_cache_.end()) return it->second;
    auto* g = builder_.CreateGlobalString(key, name_hint);
    global_str_cache_.emplace(std::move(key), g);
    return g;
  }

  // Constant char*-array .rodata (a param name/type table): null for an
  // empty list. Shared by emit_multifn_register, the JitFn arity prologue,
  // and the VM lowering's multifn/arity sites.
  llvm::Value* build_str_ptr_array(const std::vector<llvm::Constant*>& ptrs,
                                   const char* tag) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    if (ptrs.empty()) return llvm::ConstantPointerNull::get(ptrTy);
    auto arrayTy = llvm::ArrayType::get(ptrTy, ptrs.size());
    auto gv = new llvm::GlobalVariable(
        *module_, arrayTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(arrayTy, ptrs), tag);
    return builder_.CreateBitCast(gv, ptrTy);
  }

  // The per-callsite Shape-cache pair every static-key-list construction
  // site's lowering needs (ObjectNewShaped, ValueBox): a private, lazily-
  // filled global pointer — a Shape* baked at AOT-compile time would be a
  // dangling address in the compiled binary's own, later, process, so
  // `_jit_resolve_cached_shape` (rt_runtime.inc.h) resolves it on first
  // execution instead — plus the key C-string pointer array that runtime
  // half reads. `prefix` names the globals for readability in an IR dump;
  // `counter` disambiguates repeat callsites sharing one prefix.
  std::pair<llvm::GlobalVariable*, llvm::Value*> build_shape_cache_globals(
      const std::vector<const char*>& keys, const char* prefix,
      int& counter) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto* cacheGlobal = new llvm::GlobalVariable(
        *module_, ptrTy, /*isConstant=*/false,
        llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantPointerNull::get(ptrTy),
        std::string(prefix) + ".cache." + std::to_string(counter++));
    std::vector<llvm::Constant*> keyPtrs;
    keyPtrs.reserve(keys.size());
    std::string keyTag = std::string(prefix) + ".key";
    for (const char* k : keys)
      keyPtrs.push_back(get_or_create_global_str(k, keyTag.c_str()));
    std::string keysTag = std::string(prefix) + ".keys";
    auto keysArray = build_str_ptr_array(keyPtrs, keysTag.c_str());
    return {cacheGlobal, keysArray};
  }

  // Class declaration `k`'s id slot in the module (vm::VmProgram::
  // class_decls[k]): 0 until culebra_runtime_class_decl_id gives it an id at
  // run time, so no id a compiling process made is baked in. One per
  // declaration, shared by its ClassMeta and every Op::DeclMatch on it.
  llvm::GlobalVariable* class_decl_slot(int32_t k) {
    auto name = std::format("__vm_class_decl.{}", k);
    if (auto* g = module_->getNamedGlobal(name)) return g;
    auto i64Ty = builder_.getInt64Ty();
    return new llvm::GlobalVariable(*module_, i64Ty, /*isConstant=*/false,
                                    llvm::GlobalValue::PrivateLinkage,
                                    llvm::ConstantInt::get(i64Ty, 0), name);
  }


  // --- Value helpers ---

  // `data` must already be i64; callers zext/bitcast/ptrtoint as needed.
  llvm::Value* make_value(uint8_t tag, llvm::Value* data) {
    // Base on a defined zero, not undef: SimplifyCFG can split the two
    // inserts across a branch so the tag-only intermediate ({tag, undef})
    // flows into an aggregate phi. SDAG materializes that undef harmlessly,
    // but FastISel turns it into garbage (a bogus tag -> "got ?"). A zero
    // base makes every intermediate {tag, 0} — defined on all backends.
    llvm::Value* val = llvm::ConstantAggregateZero::get(valueType_);
    // tag occupies the full i64 field (zero-extended); see JitValue.
    val = builder_.CreateInsertValue(val, builder_.getInt64(tag), {0});
    val = builder_.CreateInsertValue(val, data, {1});
    return val;
  }

  llvm::Value* make_nil() { return make_value(TAG_NIL, builder_.getInt64(0)); }

  // `self` handed to a call with no receiver — see TAG_NO_SELF.
  llvm::Value* make_no_self() {
    return make_value(TAG_NO_SELF, builder_.getInt64(0));
  }

  llvm::Value* make_bool(llvm::Value* b) {
    return make_value(TAG_BOOL, builder_.CreateZExt(b, builder_.getInt64Ty()));
  }

  llvm::Value* make_long(llvm::Value* l) { return make_value(TAG_LONG, l); }

  // Float is stored bit-cast into the i64 payload. The layout of
  // JitValue ({ i8 tag, i64 data }) is unchanged; only the
  // interpretation of `data` differs when tag is TAG_FLOAT.
  llvm::Value* make_float(llvm::Value* d) {
    return make_value(TAG_FLOAT,
                      builder_.CreateBitCast(d, builder_.getInt64Ty(),
                                             "f.bits"));
  }

  // A numeric operand's payload as a double: a Long widens, a Float
  // reinterprets — the promotion every both-numeric arm shares.
  llvm::Value* num_as_double(llvm::Value* isLong, llvm::Value* data,
                             const llvm::Twine& pfx) {
    auto doubleTy = builder_.getDoubleTy();
    return builder_.CreateSelect(
        isLong, builder_.CreateSIToFP(data, doubleTy, pfx + ".l2f"),
        builder_.CreateBitCast(data, doubleTy, pfx + ".f"), pfx + ".d");
  }

  llvm::Value* make_ptr_value(uint8_t tag, llvm::Value* ptr) {
    return make_value(tag,
                      builder_.CreatePtrToInt(ptr, builder_.getInt64Ty()));
  }

  llvm::Value* make_func(llvm::Value* ptr) { return make_ptr_value(TAG_FUNC, ptr); }
  llvm::Value* make_string(llvm::Value* ptr) { return make_ptr_value(TAG_STRING, ptr); }
  llvm::Value* make_stringview(llvm::Value* ptr) { return make_ptr_value(TAG_STRINGVIEW, ptr); }
  llvm::Value* make_array(llvm::Value* ptr) { return make_ptr_value(TAG_ARRAY, ptr); }
  llvm::Value* make_tuple(llvm::Value* ptr) { return make_ptr_value(TAG_TUPLE, ptr); }
  llvm::Value* make_set(llvm::Value* ptr) { return make_ptr_value(TAG_SET, ptr); }
  llvm::Value* make_object(llvm::Value* ptr) { return make_ptr_value(TAG_OBJECT, ptr); }
  llvm::Value* make_tensor(llvm::Value* ptr) { return make_ptr_value(TAG_TENSOR, ptr); }

  llvm::Value* extract_tag(llvm::Value* v) {
    // The tag field is i64 (see JitValue); truncate to i8 so all downstream
    // tag comparisons (getInt8(TAG_*)) and runtime calls keep their i8 ABI.
    // For a value built by the JIT the high bytes are 0; for one returned by a
    // C runtime fn they are padding — the truncation discards them either way.
    return builder_.CreateTrunc(builder_.CreateExtractValue(v, {0}),
                                builder_.getInt8Ty(), "tag");
  }

  // Widen an i8 tag to the i64 Value tag field for `insertvalue ..., {0}`.
  // Tag logic stays i8 throughout; only the field write needs the full width.
  llvm::Value* i64tag(llvm::Value* tag) {
    return tag->getType()->isIntegerTy(64)
               ? tag
               : builder_.CreateZExt(tag, builder_.getInt64Ty(), "tag.w");
  }

  // Build a Value from a runtime (tag, data) pair — the i8-tag twin of the
  // compile-time make_value above. The single place that widens the tag to the
  // i64 field, so no construction site can forget it (and reopen the
  // native-call tag bug — see JitValue). `data` must already be i64.
  llvm::Value* make_value(llvm::Value* tag, llvm::Value* data) {
    // Zero base, not undef — see the uint8_t overload above (FastISel
    // garbages a {tag, undef} intermediate that SimplifyCFG sinks into a phi).
    llvm::Value* val = llvm::ConstantAggregateZero::get(valueType_);
    val = builder_.CreateInsertValue(val, i64tag(tag), {0});
    val = builder_.CreateInsertValue(val, data, {1});
    return val;
  }

  llvm::Value* extract_data(llvm::Value* v) {
    return builder_.CreateExtractValue(v, {1}, "data");
  }
  // A Float's payload as the double it is.
  llvm::Value* extract_double(llvm::Value* v) {
    return builder_.CreateBitCast(extract_data(v), builder_.getDoubleTy());
  }


  // value_to_bool: returns i1. Bool is the monomorphic hot case (comparisons,
  // `&&`/`||`, loop guards) so it is inlined; Long/Float/error funnel through
  // culebra_runtime_to_bool_borrow, which keeps the strict-truthiness
  // semantics (Nil and other tags raise the same TypeError as the
  // interpreter) in one place. The operand stays frame-owned (borrow
  // contract): a region's release ladder owns the throw path.
  llvm::Value* value_to_bool(llvm::Value* v) {
    UnwindCovered cover(this, {v});
    auto tag = extract_tag(v);
    auto data = extract_data(v);

    auto fn = builder_.GetInsertBlock()->getParent();
    auto fastBB = llvm::BasicBlock::Create(ctx_, "tobool.fast", fn);
    auto slowBB = llvm::BasicBlock::Create(ctx_, "tobool.slow", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "tobool.merge", fn);

    auto isBool = builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_BOOL));
    builder_.CreateCondBr(isBool, fastBB, slowBB);

    builder_.SetInsertPoint(fastBB);
    auto fastVal = builder_.CreateICmpNE(data, builder_.getInt64(0), "bool.nz");
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(slowBB);
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto slowVal = emit_call(
        module_->getOrInsertFunction(
            rt::to_bool_borrow,
            builder_.getInt1Ty(), i8Ty, i64Ty, i64Ty, i64Ty),
        {tag, data, current_line_val(), current_column_val()});
    // emit_call may have split the block (invoke continuation); the phi's
    // incoming edge is whatever block now holds the branch.
    auto slowPred = builder_.GetInsertBlock();
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(mergeBB);
    auto phi = builder_.CreatePHI(builder_.getInt1Ty(), 2, "tobool");
    phi->addIncoming(fastVal, fastBB);
    phi->addIncoming(slowVal, slowPred);
    return phi;
  }

  // Continue only when `ok` holds; otherwise throw "expected <expected>, got
  // <tag>" at the current position.
  void emit_tag_guard(llvm::Value* ok, llvm::Value* tag, const char* expected) {
    auto fn = builder_.GetInsertBlock()->getParent();
    auto okBB = llvm::BasicBlock::Create(ctx_, "tagchk.ok", fn);
    auto errorBB = llvm::BasicBlock::Create(ctx_, "tagchk.error", fn);
    builder_.CreateCondBr(ok, okBB, errorBB);

    builder_.SetInsertPoint(errorBB);
    emit_type_error_typed(expected, tag);
    builder_.CreateUnreachable();

    builder_.SetInsertPoint(okBB);
  }

  // value_to_long: returns i64, calls type_error if not Long
  llvm::Value* value_to_long(llvm::Value* v) {
    auto tag = extract_tag(v);
    auto data = extract_data(v);
    emit_tag_guard(builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_LONG)), tag,
                   "Long");
    return data;
  }

  // Op::ChkNum: a range endpoint must be a Long or a Float.
  void check_num(llvm::Value* v) {
    auto tag = extract_tag(v);
    emit_tag_guard(
        builder_.CreateOr(builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_LONG)),
                          builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_FLOAT))),
        tag, "Long or Float");
  }


  // --- Builtin-name predicate (fed to FnAnalysis, fn_analysis.h) ---

  // --- Runtime function declarations ---

  void declare_runtime_functions() {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    module_->getOrInsertFunction(rt::inspect, builder_.getVoidTy(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::type_error_typed,
                                 builder_.getVoidTy(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(), ptrTy,
                                 builder_.getInt8Ty());
    module_->getOrInsertFunction(rt::class_parameters_walk, valueType_, ptrTy);
    // multifn_register_and_install:
    //   JitClosure* (const char* name, JitClosure* body,
    //                const char** param_types, int64_t n_param_types,
    //                int64_t variadic, int64_t min_arity,
    //                const char** param_names)
    module_->getOrInsertFunction(rt::multifn_register_and_install,
                                 ptrTy, ptrTy, ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 ptrTy);
    // User-level throw: stashes tag+data in globals and raises a
    // C++ exception; try/catch landingpads read the globals back.
    module_->getOrInsertFunction(rt::throw_,
                                 builder_.getVoidTy(), builder_.getInt8Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::rethrow,
                                 builder_.getVoidTy());
    // Defer: (push takes tag+data of a closure Value)
    module_->getOrInsertFunction(rt::defer_mark,
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::defer_push,
                                 builder_.getVoidTy(), builder_.getInt8Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::defer_run_to,
                                 builder_.getVoidTy(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::set_drop_suppressed,
                                 builder_.getVoidTy(),
                                 builder_.getInt8Ty());
    // Loop safepoint slow path (throws Interrupted on Ctrl+C).
    module_->getOrInsertFunction(rt::safepoint, builder_.getVoidTy());
    module_->getOrInsertFunction(
        rt::type_check, builder_.getVoidTy(),
        builder_.getInt8Ty(), builder_.getInt64Ty(), ptrTy, ptrTy, ptrTy,
        builder_.getInt64Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::div_zero,
                                 builder_.getVoidTy(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    // Core, not Tensor-specific, despite the name: the built-in `Eq` trait's
    // `neq` default (shared.h's builtin_trait_units) reads
    // `!self.eq(other)`, and the front end resolves a call named `eq` to
    // whichever BMethSpec is registered under that name -- which is
    // Tensor's, the only one there is. So a program that carries the trait
    // contains this call, gated at runtime by the receiver's tag, whether or
    // not that program ever mentions Tensor. Declaring it only
    // from Tensor's own declare_runtime (stdlib_rt.h) left a host that
    // skips install_jit_stdlib() with an undeclared function and a crash in
    // JIT::emit_call, not a script-level error -- getFunction() found
    // nothing to call.
    module_->getOrInsertFunction(rt::tensor_binop, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::debugger_break,
                                 builder_.getVoidTy(), ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::value_to_display, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_concat, ptrTy, ptrTy,
                                 ptrTy);
    module_->getOrInsertFunction(rt::str_eq,
                                 builder_.getInt1Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_cmp,
                                 builder_.getInt32Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::array_new, ptrTy);
    module_->getOrInsertFunction(rt::array_new_reserved, ptrTy,
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_push,
                                 builder_.getVoidTy(), ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(
        rt::array_resize, builder_.getVoidTy(), ptrTy,
        builder_.getInt64Ty(), builder_.getInt8Ty(), builder_.getInt64Ty(),
        builder_.getInt64Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(
        rt::array_set_or_push, builder_.getVoidTy(), ptrTy,
        builder_.getInt64Ty(), builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_slice, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::object_new, ptrTy);
    module_->getOrInsertFunction(
        rt::object_set, builder_.getVoidTy(), ptrTy, ptrTy,
        builder_.getInt1Ty(), builder_.getInt8Ty(), builder_.getInt64Ty(),
        builder_.getInt64Ty(), builder_.getInt64Ty(), builder_.getInt1Ty());
    module_->getOrInsertFunction(rt::object_get,
                                 builder_.getVoidTy(), ptrTy, ptrTy, ptrTy,
                                 ptrTy);
    module_->getOrInsertFunction(rt::object_has,
                                 builder_.getInt1Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::object_has_or_trait_default,
                                 builder_.getInt1Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::object_size,
                                 builder_.getInt64Ty(), ptrTy);
    module_->getOrInsertFunction(rt::cell_new, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::closure_new, ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(), ptrTy);
    module_->getOrInsertFunction(rt::value_retain,
                                 builder_.getVoidTy(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::value_release,
                                 builder_.getVoidTy(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::cell_retain,
                                 builder_.getVoidTy(), ptrTy);
    module_->getOrInsertFunction(rt::cell_release,
                                 builder_.getVoidTy(), ptrTy);

    // Built-in type methods.
    module_->getOrInsertFunction(rt::str_size,
                                 builder_.getInt64Ty(), ptrTy);
    module_->getOrInsertFunction(rt::str_upper, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_lower, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_capitalize, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_repeat, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_truncate, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_lines, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_count, builder_.getInt64Ty(), ptrTy,
                                 ptrTy);
    module_->getOrInsertFunction(rt::str_trim, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_tr, ptrTy, ptrTy, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_trim_start, ptrTy, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_trim_end, ptrTy, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_split, ptrTy, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt1Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_split_whitespace, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_title, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_normalize, ptrTy, ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_reverse, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_eq_ignore_case, builder_.getInt1Ty(),
                                 ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_index_of, builder_.getInt64Ty(), ptrTy,
                                 ptrTy, builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_last_index_of, builder_.getInt64Ty(),
                                 ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_strip_prefix, ptrTy, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_strip_suffix, ptrTy, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_is_class, builder_.getInt1Ty(), ptrTy,
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_byte_at, builder_.getInt64Ty(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_slice, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::strlike_view, ptrTy,
                                 builder_.getInt8Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::strlike_slice_view, ptrTy,
                                 builder_.getInt8Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::strlike_to_cstr, ptrTy,
                                 builder_.getInt8Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::str_contains,
                                 builder_.getInt1Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_starts_with,
                                 builder_.getInt1Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_ends_with,
                                 builder_.getInt1Ty(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::array_pop,
                                 builder_.getVoidTy(), ptrTy, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::array_slice2, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_join, ptrTy, ptrTy,
                                 ptrTy);
    module_->getOrInsertFunction(rt::array_contains,
                                 builder_.getInt1Ty(), ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_index_of,
                                 builder_.getInt64Ty(), ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_reverse,
                                 builder_.getVoidTy(), ptrTy);
    module_->getOrInsertFunction(rt::array_insert, builder_.getVoidTy(), ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt8Ty(),
                                 builder_.getInt64Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_remove_at, builder_.getVoidTy(),
                                 ptrTy, builder_.getInt64Ty(), ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::object_keys, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::object_remove,
                                 builder_.getVoidTy(), ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::is_shared_val, builder_.getInt8Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::is_namespace, builder_.getInt8Ty(),
                                 builder_.getInt64Ty());
    // Higher-order array helpers (§17.2): (arr, fn_tag, fn_data, line, col).
    module_->getOrInsertFunction(rt::array_map, ptrTy, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_filter, ptrTy,
                                 ptrTy, builder_.getInt8Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(
        rt::array_for_each, builder_.getVoidTy(), ptrTy,
        builder_.getInt8Ty(), builder_.getInt64Ty(), builder_.getInt64Ty(),
        builder_.getInt64Ty());
    module_->getOrInsertFunction(
        rt::array_reduce, builder_.getVoidTy(), ptrTy,
        builder_.getInt8Ty(), builder_.getInt64Ty(), builder_.getInt8Ty(),
        builder_.getInt64Ty(), builder_.getInt64Ty(), builder_.getInt64Ty(),
        ptrTy, ptrTy);
    // find (arr, fn_tag, fn_data, line, col, out_tag, out_data)
    module_->getOrInsertFunction(
        rt::array_find, builder_.getVoidTy(), ptrTy,
        builder_.getInt8Ty(), builder_.getInt64Ty(), builder_.getInt64Ty(),
        builder_.getInt64Ty(), ptrTy, ptrTy);
    // any/all (arr, fn_tag, fn_data, line, col) -> i64 (0/1)
    module_->getOrInsertFunction(rt::array_any,
                                 builder_.getInt64Ty(), ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_all,
                                 builder_.getInt64Ty(), ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    // flat_map (arr, fn_tag, fn_data, line, col) -> ptr
    module_->getOrInsertFunction(rt::array_flat_map, ptrTy,
                                 ptrTy, builder_.getInt8Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    // check_callback_type (fn_tag, fn_data, param_name) -> void
    module_->getOrInsertFunction(
        rt::check_callback_type, builder_.getVoidTy(), builder_.getInt8Ty(),
        builder_.getInt64Ty(), ptrTy);
    // sort_by (arr, fn_tag, fn_data, reverse, line, col)
    module_->getOrInsertFunction(
        rt::array_sort_by, builder_.getVoidTy(), ptrTy,
        builder_.getInt8Ty(), builder_.getInt64Ty(), builder_.getInt1Ty(),
        builder_.getInt64Ty(), builder_.getInt64Ty());
    // sort (arr, reverse, line, col) -> void
    module_->getOrInsertFunction(
        rt::array_sort, builder_.getVoidTy(), ptrTy, builder_.getInt1Ty(),
        builder_.getInt64Ty(), builder_.getInt64Ty());
    // Iterator terminal methods, adapters and the iterators of a String, an
    // Array and an Object: core runtime (iter.inc.h), so core declares them.
    // The open `for` and the built-in traits' default bodies reach them in a
    // host that installs no stdlib, where a lookup of an undeclared one is a
    // null callee (the `!=` case of tests/embedding/mi_smoke.cc).
    auto i64 = builder_.getInt64Ty();
    auto i8 = builder_.getInt8Ty();
    module_->getOrInsertFunction(rt::iter_collect, ptrTy, i8, i64);
    module_->getOrInsertFunction(rt::iter_join, ptrTy, i8, i64, ptrTy);
    module_->getOrInsertFunction(rt::iter_count, i64, i8, i64);
    module_->getOrInsertFunction(rt::iter_for_each, builder_.getVoidTy(),
                                 i8, i64, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_reduce, builder_.getVoidTy(),
                                 i8, i64, i8, i64, i8, i64, i64, i64,
                                 ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::iter_find, builder_.getVoidTy(),
                                 i8, i64, i8, i64, i64, i64, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::iter_position, builder_.getVoidTy(),
                                 i8, i64, i8, i64, i64, i64, ptrTy, ptrTy);
    // contains borrows the needle, so it needs no position for an error.
    module_->getOrInsertFunction(rt::iter_contains, i64, i8, i64, i8, i64);
    module_->getOrInsertFunction(rt::iter_first, builder_.getVoidTy(),
                                 i8, i64, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::iter_last, builder_.getVoidTy(),
                                 i8, i64, ptrTy, ptrTy);
    // nth carries line+col for the "n must not be negative" error.
    module_->getOrInsertFunction(rt::iter_nth, builder_.getVoidTy(),
                                 i8, i64, i64, i64, i64, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::iter_any, i64, i8, i64, i8, i64, i64,
                                 i64);
    // sum/product/min/max: (it, id, line, col) -> %Value (see the Array decls
    // below — the result tag is data-dependent).
    module_->getOrInsertFunction(rt::iter_sum, valueType_, i8, i64, i64,
                                 i64);
    module_->getOrInsertFunction(rt::iter_product, valueType_, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_min, valueType_, i8, i64, i64,
                                 i64);
    module_->getOrInsertFunction(rt::iter_max, valueType_, i8, i64, i64,
                                 i64);
    // min_by/max_by: (it, id, ft, fd, line, col) -> %Value
    module_->getOrInsertFunction(rt::iter_min_by, valueType_, i8, i64,
                                 i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_max_by, valueType_, i8, i64,
                                 i8, i64, i64, i64);
    // to_set/to_object/group_by/partition return a fresh Set / Object /
    // Object / Tuple pointer.
    module_->getOrInsertFunction(rt::iter_to_set, ptrTy, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_to_object, ptrTy, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_group_by, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_partition, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_unzip, ptrTy, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_all, i64, i8, i64, i8, i64, i64,
                                 i64);

    // Iterator lazy factories. map/filter/take_while carry line+col so the
    // eager callback-arity check can report the call site (see iter_chain/zip/
    // flat_map below, which already carry them for the "not iterable" error).
    module_->getOrInsertFunction(rt::iter_map, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_filter, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_take, ptrTy, i8, i64, i64);
    module_->getOrInsertFunction(rt::iter_skip, ptrTy, i8, i64, i64);
    module_->getOrInsertFunction(rt::iter_take_while, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_skip_while, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    // flatten/distinct carry line+col for the not-iterable / unhashable errors.
    module_->getOrInsertFunction(rt::iter_flatten, ptrTy, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_distinct, ptrTy, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::seq_flatten, valueType_, i8, i64, i64, i64);
    module_->getOrInsertFunction(rt::seq_distinct, valueType_, i8, i64, i64, i64);
    // scan takes the seed as a value pair before the callback.
    module_->getOrInsertFunction(rt::iter_scan, ptrTy, i8, i64, i8, i64, i8,
                                 i64, i64, i64);
    module_->getOrInsertFunction(rt::iter_tap, ptrTy, i8, i64, i8, i64, i64,
                                 i64);
    module_->getOrInsertFunction(rt::iter_chunk_by, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    // step_by carries line+col for the "n must be at least 1" error.
    module_->getOrInsertFunction(rt::iter_step_by, ptrTy, i8, i64, i64, i64,
                                 i64);
    // chunks/windows carry line+col for the "n must be at least 1" error.
    module_->getOrInsertFunction(rt::iter_chunks, ptrTy, i8, i64, i64, i64,
                                 i64);
    module_->getOrInsertFunction(rt::iter_windows, ptrTy, i8, i64, i64, i64,
                                 i64);
    // chain/zip/flat_map carry line+col for the "not iterable" error.
    module_->getOrInsertFunction(rt::iter_chain, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_zip, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    module_->getOrInsertFunction(rt::iter_enumerate, ptrTy, i8, i64);
    module_->getOrInsertFunction(rt::iter_flat_map, ptrTy, i8, i64, i8, i64,
                                 i64, i64);
    // (has_next_cls, next_cls, iter_tag, iter_data, &out_tag, &out_data) -> i64 (1/0)
    module_->getOrInsertFunction(rt::iter_advance, i64,
                                 ptrTy, ptrTy, i8, i64, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_code_points, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_code_point_indices, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_graphemes, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_words, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_sentences, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::str_bytes, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::array_iter, ptrTy, ptrTy);
    module_->getOrInsertFunction(rt::object_iter, ptrTy, ptrTy,
                                 builder_.getInt64Ty(), builder_.getInt64Ty());
    // sum/product/min/max: (arr, line, col) -> %Value. The result tag is
    // data-dependent (a Float element promotes sum/product; min/max return
    // the winning element), so these cannot return a bare i64.
    module_->getOrInsertFunction(rt::array_sum, valueType_,
                                 ptrTy, builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_product, valueType_,
                                 ptrTy, builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_min, valueType_,
                                 ptrTy, builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_max, valueType_,
                                 ptrTy, builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    // min_by/max_by: (arr, ft, fd, line, col) -> %Value
    module_->getOrInsertFunction(rt::array_min_by, valueType_, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_max_by, valueType_, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    // to_set/to_object/group_by/partition/unzip return a fresh Set / Object /
    // Object / Tuple / Tuple pointer.
    module_->getOrInsertFunction(rt::array_to_set, ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_to_object, ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_group_by, ptrTy, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_partition, ptrTy, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::array_unzip, ptrTy, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());

    // Core globals: range/iota are language-level integer iterator/array
    // factories (`for i in range(n) {}`). math_range backs the `..`
    // range syntax too, so its runtime decl must live in the core.
    module_->getOrInsertFunction(rt::iota, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::math_range, ptrTy,
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    // grid: also a core global (see try_compile_core_global) — two Range
    // value pairs (tag, data) + line/col for the "expects Range" /
    // "unbounded range" / "step must not be zero" diagnostics.
    module_->getOrInsertFunction(rt::grid_new, ptrTy,
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::set_call_site, builder_.getVoidTy(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::set_op_pos, builder_.getVoidTy(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::set_callback_arg_site,
                                 builder_.getVoidTy(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::set_arg_pos, builder_.getVoidTy(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty(),
                                 builder_.getInt64Ty());

    module_->getOrInsertFunction(rt::object_set_update, builder_.getInt1Ty(),
                                 ptrTy, builder_.getInt64Ty(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::is_of_decl, builder_.getInt1Ty(),
                                 builder_.getInt8Ty(), builder_.getInt64Ty(),
                                 ptrTy, builder_.getInt64Ty());
    module_->getOrInsertFunction(rt::prop_peek, ptrTy, ptrTy, ptrTy, ptrTy);

    // These never raise a culebra exception (object_set_update refuses by
    // answering false, the two guard helpers by answering no), so mark them
    // nounwind: emit_call then drops the invoke/landing-pad edge at every
    // site.
    for (auto name : {rt::value_retain, rt::value_release, rt::cell_retain,
                      rt::cell_release, rt::object_set_update, rt::is_of_decl,
                      rt::prop_peek}) {
      if (auto* f = module_->getFunction(name)) f->setDoesNotThrow();
    }

    auto& h = current_hooks();
    if (h.declare_runtime) h.declare_runtime(*this);
  }

  // A String literal as a .rodata length-prefixed buffer matching the runtime
  // _str_alloc layout: { i64 len, [N+1 x i8] bytes-with-nul }. The returned
  // pointer targets the bytes field, so TAG_STRING data points at the bytes
  // (len at data[-8]) exactly like a heap string. StringRef carries the
  // length, so embedded NUL bytes survive into .rodata. A Constant rather
  // than an instruction, so it also serves where a baked JitValue's data
  // field needs one (Op::FieldsInit's starts array).
  llvm::Constant* emit_str_literal(std::string_view bytes) {
    auto i64Ty = builder_.getInt64Ty();
    llvm::StringRef raw(bytes.data(), bytes.size());
    auto* bytesConst =
        llvm::ConstantDataArray::getString(ctx_, raw, /*AddNull=*/true);
    auto* structTy = llvm::StructType::get(ctx_, {i64Ty, bytesConst->getType()});
    auto* init = llvm::ConstantStruct::get(
        structTy, {llvm::ConstantInt::get(i64Ty, bytes.size()), bytesConst});
    auto* g = new llvm::GlobalVariable(*module_, structTy, /*isConstant=*/true,
                                       llvm::GlobalValue::PrivateLinkage, init,
                                       ".str");
    g->setAlignment(llvm::Align(8));
    g->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    llvm::Constant* idx[] = {builder_.getInt32(0), builder_.getInt32(1),
                             builder_.getInt32(0)};
    return llvm::ConstantExpr::getInBoundsGetElementPtr(structTy, g, idx);
  }


  // The two protocol-shape questions (runtime.inc.h, next to
  // _protocol_member): asked by name, so no site here spells a well-known
  // key to probe with.
  llvm::Value* emit_has_iter_method(llvm::Value* objPtr) {
    return emit_call(module_->getOrInsertFunction(
                         rt::has_iter_method, builder_.getInt1Ty(),
                         llvm::PointerType::get(ctx_, 0)),
                     {objPtr}, "has.iter");
  }
  // i1: an iterator or a Range (culebra_runtime_is_sequence_object, fixed.inc.h).
  llvm::Value* emit_is_sequence_object(llvm::Value* objPtr) {
    return emit_call(module_->getOrInsertFunction(
                         rt::is_sequence_object, builder_.getInt1Ty(),
                         llvm::PointerType::get(ctx_, 0)),
                     {objPtr}, "seq.object");
  }

  // The property arm's test in both UFCS gates: an Object receiver takes it
  // when it resolves `method` itself — own slot, class meta, or a trait
  // default it inherits (the wider question only this gate asks; the
  // iterator-protocol and dispose probes read a concrete slot in the
  // runtime) — or when it is a closed namespace, which resolves the
  // name either way (see emit_object_is_namespace).
  llvm::Value* emit_receiver_resolves_method(llvm::Value* receiver,
                                             const std::string& method) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto data = extract_data(receiver);
    auto objPtr = builder_.CreateIntToPtr(data, ptrTy);
    auto keyPtr = get_or_create_global_str(method, ".mkey");
    auto has = emit_call(
        module_->getOrInsertFunction(rt::object_has_or_trait_default,
                                     builder_.getInt1Ty(), ptrTy, ptrTy),
        {objPtr, keyPtr}, "has.prop.trait");
    return builder_.CreateOr(has, emit_object_is_namespace(data));
  }

  // Materialize a builtin global (`IO`, `Time`, `inspect`, `assert_eq`) as a
  // value: one +1 reference to whatever the runtime resolver hands back for
  // that name on this Runtime. Callers own the result.
  llvm::Value* emit_builtin_var_get(const std::string& name) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto namePtr = get_or_create_global_str(name, ".ns.name");
    return with_call_out(
        [&](llvm::Value* tag, llvm::Value* data) {
          emit_call(module_->getOrInsertFunction(rt::namespace_get,
                                                 builder_.getVoidTy(), ptrTy,
                                                 ptrTy, ptrTy),
                    {namePtr, tag, data});
        },
        "ns");
  }


  // Build a range value via culebra_runtime_make_range. start/end are whole
  // values (tag and payload pass through); a null one is an open endpoint,
  // passed as Nil. A null step (an i64 payload) defaults to 1.
  llvm::Value* emit_make_range(llvm::Value* startV, llvm::Value* endV,
                               bool inclusive, llvm::Value* stepV = nullptr) {
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto tag_of = [&](llvm::Value* v) {
      return v ? extract_tag(v) : builder_.getInt8(TAG_NIL);
    };
    auto data_of = [&](llvm::Value* v) {
      return v ? extract_data(v) : builder_.getInt64(0);
    };
    auto obj = emit_call(
        module_->getOrInsertFunction(
            rt::make_range, llvm::PointerType::get(ctx_, 0), i8Ty, i64Ty,
            i8Ty, i64Ty, i8Ty, i64Ty),
        {tag_of(startV), data_of(startV), tag_of(endV), data_of(endV),
         builder_.getInt8(inclusive ? 1 : 0),
         stepV ? stepV : builder_.getInt64(1)});
    return make_object(obj);
  }

  // `let`-less destructure (parallel assignment): leaves assign to
  // existing slots instead of declaring. Set for one pattern tree by
  // compile_destructure_assign; defaults to declare for match arms.
  bool pattern_declare_ = true;

  // False while emit_pattern walks a tree for its answer only: the tests are
  // emitted, the bindings (and the retains that feed them) are not.
  // compile_destructure_assign emits both walks so a mismatch writes nothing
  // — see the interp's pattern_bind_ for the rule. Match arms, for-in
  // bindings and destructuring parameters bind into a scope that dies with a
  // failed match, so they emit the binding walk alone.
  bool pattern_bind_ = true;


  // --- Arithmetic ---
  //
  // Float-aware binary arithmetic uses a 3-way dispatch:
  //   1. If both operands are Long, take the inline i64 fast path
  //      (CreateAdd / CreateMul / CreateSDiv / CreateSRem).
  //   2. Otherwise, call a runtime helper that promotes each operand
  //      to double and runs the operation.
  // The branch predictor learns Long-only code paths immediately, so
  // scripts that stay on Long pay essentially no runtime cost.

  // If both operands are TAG_LONG, run `long_path` inline on their i64
  // payloads; otherwise invoke the runtime helper identified by
  // `rt_name`. Kept as a template so the caller's lambda is inlined
  // (no std::function heap allocation per arithmetic AST node).
  //
  // Three branches:
  //   - bothLong  → `long_path(ldata, rdata)` returning a JitValue
  //   - bothNum   → `float_path(lDouble, rDouble)` returning a JitValue
  //                 (typically `make_float(builder_.CreateFAdd(...))`)
  //   - otherwise → `rt_name` runtime call (Object special-method dispatch)
  template <class LongPath, class FloatPath>
  llvm::Value* emit_binop_dispatch(llvm::Value* lhs, llvm::Value* rhs,
                                   const char* rt_name,
                                   LongPath long_path,
                                   FloatPath float_path) {
    // The operands stay frame-owned (the `_borrow` helper contract): a
    // region's release ladder is their one releaser on the throw path, so
    // the unwind-temp window must not spill them (the ASan-confirmed
    // overlap trap).
    UnwindCovered cover(this, {lhs, rhs});
    auto fn = builder_.GetInsertBlock()->getParent();
    auto intBB = llvm::BasicBlock::Create(ctx_, "binop.int", fn);
    auto checkNumBB =
        llvm::BasicBlock::Create(ctx_, "binop.check_num", fn);
    auto floatBB = llvm::BasicBlock::Create(ctx_, "binop.float", fn);
    auto numBB = llvm::BasicBlock::Create(ctx_, "binop.num", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "binop.merge", fn);

    auto ltag = extract_tag(lhs);
    auto rtag = extract_tag(rhs);
    auto ldata = extract_data(lhs);
    auto rdata = extract_data(rhs);
    auto longTag = builder_.getInt8(TAG_LONG);
    auto floatTag = builder_.getInt8(TAG_FLOAT);
    auto lIsLong = builder_.CreateICmpEQ(ltag, longTag);
    auto rIsLong = builder_.CreateICmpEQ(rtag, longTag);
    auto bothLong = builder_.CreateAnd(lIsLong, rIsLong, "both.long");
    builder_.CreateCondBr(bothLong, intBB, checkNumBB);

    OwnedPhi merge(this, "binop.r");
    builder_.SetInsertPoint(intBB);
    merge.add_incoming(long_path(ldata, rdata));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(checkNumBB);
    auto lIsFloat = builder_.CreateICmpEQ(ltag, floatTag);
    auto rIsFloat = builder_.CreateICmpEQ(rtag, floatTag);
    auto lIsNum = builder_.CreateOr(lIsLong, lIsFloat);
    auto rIsNum = builder_.CreateOr(rIsLong, rIsFloat);
    auto bothNum = builder_.CreateAnd(lIsNum, rIsNum, "both.num");
    builder_.CreateCondBr(bothNum, floatBB, numBB);

    builder_.SetInsertPoint(floatBB);
    merge.add_incoming(float_path(num_as_double(lIsLong, ldata, "l"),
                                  num_as_double(rIsLong, rdata, "r")));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(numBB);
    // Slow path: the `_borrow` helper leaves the operands' refs alone on
    // every throw — a user `__add__` body's and a builtin TypeError's
    // (`1 + "a"`) alike.
    merge.add_incoming(emit_value_call(
        module_->getOrInsertFunction(rt_name, valueType_,
                                     builder_.getInt8Ty(),
                                     builder_.getInt64Ty(),
                                     builder_.getInt8Ty(),
                                     builder_.getInt64Ty(),
                                     builder_.getInt64Ty(),
                                     builder_.getInt64Ty()),
        {ltag, ldata, rtag, rdata,
         current_line_val(), current_column_val()}, "num.op"));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(mergeBB);
    return merge.finish(mergeBB).consume();
  }

  // Single arith step for compound-assignment lowering. `inplace=true`
  // swaps the runtime helper for the Tensor-aware in-place variant;
  // Long/Float fast paths are unchanged (those are value types, so
  // in-place doesn't apply).
  llvm::Value* emit_arith_step(llvm::Value* lhs, llvm::Value* rhs,
                               std::string_view op, bool inplace = false) {
    // Frame-owned operands (same as emit_binop_dispatch, which covers again
    // for its own callers): matmul/pow below call their helpers directly.
    UnwindCovered cover(this, {lhs, rhs});
    // One selection point for the (op, in-place) → helper-name mapping:
    // the `_borrow` helper (the lowering's operand contract — registers
    // are frame-owned, a region's release ladder owns the throw path), or
    // its Tensor-aware in-place twin. A mispaired name here compiles fine
    // and only shows as a runtime leak/double-free, so every op routes
    // through this one lambda.
    auto pick = [&](const char* plain, const char* inpl) {
      return inplace ? inpl : plain;
    };
    if (op == "@") {
      // No in-place matmul (output shape differs from lhs).
      return emit_value_call(
          module_->getOrInsertFunction(
              rt::num_matmul_borrow,
              valueType_,
              builder_.getInt8Ty(), builder_.getInt64Ty(),
              builder_.getInt8Ty(), builder_.getInt64Ty(),
              builder_.getInt64Ty(), builder_.getInt64Ty()),
          {extract_tag(lhs), extract_data(lhs),
           extract_tag(rhs), extract_data(rhs),
           current_line_val(), current_column_val()}, "cmp.matmul");
    }
    if (op == "**") {
      const char* rt_name =
          pick(rt::num_pow_borrow, rt::num_inplace_pow_borrow);
      return emit_value_call(
          module_->getOrInsertFunction(
              rt_name, valueType_,
              builder_.getInt8Ty(), builder_.getInt64Ty(),
              builder_.getInt8Ty(), builder_.getInt64Ty(),
              builder_.getInt64Ty(), builder_.getInt64Ty()),
          {extract_tag(lhs), extract_data(lhs),
           extract_tag(rhs), extract_data(rhs),
           current_line_val(), current_column_val()}, "cmp.pow");
    }
    char ope = op[0];
    const char* rt_name = nullptr;
    switch (ope) {
      case '+':
        rt_name = pick(rt::num_add_borrow, rt::num_inplace_add_borrow);
        break;
      case '-':
        rt_name = pick(rt::num_sub_borrow, rt::num_inplace_sub_borrow);
        break;
      case '*':
        rt_name = pick(rt::num_mul_borrow, rt::num_inplace_mul_borrow);
        break;
      case '/':
        rt_name = pick(rt::num_div_borrow, rt::num_inplace_div_borrow);
        break;
      case '%':  // mod has no Tensor in-place
        rt_name = rt::num_mod_borrow;
        break;
      default:
        throw std::runtime_error("invalid compound assignment operator");
    }
    return emit_binop_dispatch(
        lhs, rhs, rt_name,
        [&](llvm::Value* ld, llvm::Value* rd) {
          return emit_long_arith(ope, ld, rd);
        },
        [&](llvm::Value* lD, llvm::Value* rD) {
          return emit_float_arith(ope, lD, rD);
        });
  }

  // The numeric arms of `+ - * / %`: two Longs' payloads, and two doubles.
  // emit_arith_step's dispatch picks one by the tags; a typed op (AddL …,
  // AddF …) is one alone (Lowering).
  llvm::Value* emit_long_arith(char ope, llvm::Value* ld, llvm::Value* rd) {
    switch (ope) {
      case '+': return make_long(builder_.CreateAdd(ld, rd, "add"));
      case '-': return make_long(builder_.CreateSub(ld, rd, "sub"));
      case '*': return make_long(builder_.CreateMul(ld, rd, "mul"));
      case '/':
        emit_div_zero_guard(rd, "div");
        return make_long(emit_wrapping_sdiv(ld, rd, /*rem=*/false));
      case '%':
        emit_div_zero_guard(rd, "mod");
        return make_long(emit_wrapping_sdiv(ld, rd, /*rem=*/true));
    }
    return nullptr;
  }
  llvm::Value* emit_float_arith(char ope, llvm::Value* lD, llvm::Value* rD) {
    switch (ope) {
      case '+': return make_float(builder_.CreateFAdd(lD, rD, "fadd"));
      case '-': return make_float(builder_.CreateFSub(lD, rD, "fsub"));
      case '*': return make_float(builder_.CreateFMul(lD, rD, "fmul"));
      case '/':
        emit_div_zero_guard(rD, "fdiv");
        return make_float(builder_.CreateFDiv(lD, rD, "fdiv"));
      case '%':
        emit_div_zero_guard(rD, "fmod");
        return make_float(builder_.CreateFRem(lD, rD, "fmod"));
    }
    return nullptr;
  }

  // `to_float(x)`: the two numeric tags inline (a Float passes through, a
  // Long widens), everything else — a String to parse, anything else to
  // reject — through to_float_any, so the parse and the TypeError stay the
  // helper's own. Mirrors the executor's Op::ToFloat arm.
  llvm::Value* emit_to_float_step(llvm::Value* v) {
    auto tag = extract_tag(v);
    auto data = extract_data(v);
    auto isLong = builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_LONG));
    auto isNum = builder_.CreateOr(
        builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_FLOAT)), isLong);
    auto fn = builder_.GetInsertBlock()->getParent();
    auto numBB = llvm::BasicBlock::Create(ctx_, "tofloat.num", fn);
    auto slowBB = llvm::BasicBlock::Create(ctx_, "tofloat.slow", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "tofloat.merge", fn);
    builder_.CreateCondBr(isNum, numBB, slowBB);

    OwnedPhi merge(this, "tofloat.r");
    builder_.SetInsertPoint(numBB);
    auto widened = builder_.CreateBitCast(
        builder_.CreateSIToFP(data, builder_.getDoubleTy(), "tofloat.w"),
        builder_.getInt64Ty());
    merge.add_incoming(make_value(
        TAG_FLOAT,
        builder_.CreateSelect(isLong, widened, data, "tofloat.d")));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(slowBB);
    // The operand stays frame-owned on the throw, as emit_neg_step's does.
    UnwindCovered cover(this, {v});
    merge.add_incoming(emit_value_call(
        module_->getOrInsertFunction(
            rt::to_float_any, valueType_, builder_.getInt8Ty(),
            builder_.getInt64Ty(), builder_.getInt64Ty(),
            builder_.getInt64Ty()),
        {tag, data, current_line_val(), current_column_val()},
        "tofloat.any"));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(mergeBB);
    return merge.finish(mergeBB).consume();
  }

  // Op::NsCall — the namespace functions vm.h compiles a direct `Math.f(x)`
  // to (nsfn_specs). Where the answer is a double function of numeric
  // operands (the unary Float family, abs, atan2), a numeric tag makes the
  // helper's own call inline (a CORE-MATH function, or sqrt's intrinsic) —
  // so a known tag lets SCCP fold the dispatch away. Everything else, and
  // every other function, is the runtime's one dispatch over the same helpers
  // (culebra_runtime_ns_call), which also owns every error. That arm hands
  // the arguments over in the frame's call area (CallArea).
  llvm::Value* emit_ns_call(NsFn id, const std::vector<llvm::Value*>& args,
                            int64_t line, int64_t col) {
    auto fn = builder_.GetInsertBlock()->getParent();
    auto doubleTy = builder_.getDoubleTy();
    auto i64Ty = builder_.getInt64Ty();
    auto slowBB = llvm::BasicBlock::Create(ctx_, "ns.slow", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "ns.merge", fn);
    OwnedPhi merge(this, "ns.r");

    // One tag and payload per operand, shared by every test below.
    llvm::SmallVector<llvm::Value*, 3> tag, data;
    for (auto* v : args) {
      tag.push_back(extract_tag(v));
      data.push_back(extract_data(v));
    }
    auto is_long = [&](size_t k) {
      return builder_.CreateICmpEQ(tag[k], builder_.getInt8(TAG_LONG));
    };
    auto is_num = [&](size_t k) {
      return builder_.CreateOr(
          is_long(k),
          builder_.CreateICmpEQ(tag[k], builder_.getInt8(TAG_FLOAT)));
    };
    auto as_double = [&](size_t k) {
      return num_as_double(is_long(k), data[k], "ns");
    };
    // A CORE-MATH function (base/core_math.h), named so that LLVM knows
    // nothing of it: no libm name, no intrinsic, so nothing folds it with the
    // build machine's libm. It touches no memory and cannot throw, which
    // leaves the optimizer free to share or hoist a call as it could libm's.
    auto call_core_math = [&](const char* name,
                              llvm::ArrayRef<llvm::Value*> xs) {
      std::vector<llvm::Type*> tys(xs.size(), doubleTy);
      auto callee = module_->getOrInsertFunction(
          name, llvm::FunctionType::get(doubleTy, tys, false));
      if (auto* f = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
        f->setDoesNotThrow();
        f->setDoesNotAccessMemory();
        f->setWillReturn();
      }
      return builder_.CreateCall(callee, xs, name);
    };
    // Every arm ends by handing its result to the merge.
    auto done = [&](llvm::Value* r) {
      merge.add_incoming(r);
      builder_.CreateBr(mergeBB);
    };

    switch (id) {
      case NsFn::MathLog:
      case NsFn::MathLog2:
      case NsFn::MathExp:
      case NsFn::MathSqrt:
      case NsFn::MathSin:
      case NsFn::MathCos:
      case NsFn::MathTan:
      case NsFn::MathAsin:
      case NsFn::MathAcos:
      case NsFn::MathAtan: {
        auto numBB = llvm::BasicBlock::Create(ctx_, "ns.num", fn);
        builder_.CreateCondBr(is_num(0), numBB, slowBB);
        builder_.SetInsertPoint(numBB);
        auto d = as_double(0);
        llvm::Value* r = nullptr;
        switch (id) {
          case NsFn::MathSqrt:
            // IEEE sqrt is correctly rounded already, so the intrinsic (one
            // instruction) gives the bits CORE-MATH would.
            r = builder_.CreateUnaryIntrinsic(llvm::Intrinsic::sqrt, d);
            break;
          case NsFn::MathLog: r = call_core_math("cr_log", {d}); break;
          case NsFn::MathLog2: r = call_core_math("cr_log2", {d}); break;
          case NsFn::MathExp: r = call_core_math("cr_exp", {d}); break;
          case NsFn::MathSin: r = call_core_math("cr_sin", {d}); break;
          case NsFn::MathCos: r = call_core_math("cr_cos", {d}); break;
          case NsFn::MathTan: r = call_core_math("cr_tan", {d}); break;
          case NsFn::MathAsin: r = call_core_math("cr_asin", {d}); break;
          case NsFn::MathAcos: r = call_core_math("cr_acos", {d}); break;
          case NsFn::MathAtan: r = call_core_math("cr_atan", {d}); break;
          default: assert(false && "not a unary Float function"); break;
        }
        done(make_float(r));
        break;
      }
      case NsFn::MathAtan2: {
        auto numBB = llvm::BasicBlock::Create(ctx_, "ns.num", fn);
        builder_.CreateCondBr(builder_.CreateAnd(is_num(0), is_num(1)), numBB,
                              slowBB);
        builder_.SetInsertPoint(numBB);
        done(make_float(
            call_core_math("cr_atan2", {as_double(0), as_double(1)})));
        break;
      }
      case NsFn::MathAbs: {
        auto intBB = llvm::BasicBlock::Create(ctx_, "ns.int", fn);
        auto checkBB = llvm::BasicBlock::Create(ctx_, "ns.check", fn);
        auto floatBB = llvm::BasicBlock::Create(ctx_, "ns.float", fn);
        builder_.CreateCondBr(is_long(0), intBB, checkBB);
        builder_.SetInsertPoint(intBB);
        // Wrapping, as the helper's `x < 0 ? -x : x` is on INT64_MIN.
        auto zero = builder_.getInt64(0);
        done(make_long(builder_.CreateSelect(
            builder_.CreateICmpSLT(data[0], zero),
            builder_.CreateSub(zero, data[0]), data[0])));
        builder_.SetInsertPoint(checkBB);
        builder_.CreateCondBr(
            builder_.CreateICmpEQ(tag[0], builder_.getInt8(TAG_FLOAT)), floatBB,
            slowBB);
        builder_.SetInsertPoint(floatBB);
        done(make_float(builder_.CreateUnaryIntrinsic(
            llvm::Intrinsic::fabs, builder_.CreateBitCast(data[0], doubleTy))));
        break;
      }
      case NsFn::MathMin:
      case NsFn::MathMax: {
        // reduce_min_max's rule for two operands: both Long stays Long, any
        // Float widens both; the second wins only by a strict compare, so an
        // unordered (NaN) second keeps the first, as the helper's does.
        if (args.size() != 2) {
          builder_.CreateBr(slowBB);
          break;
        }
        bool less = id == NsFn::MathMin;
        auto intBB = llvm::BasicBlock::Create(ctx_, "ns.int", fn);
        auto checkBB = llvm::BasicBlock::Create(ctx_, "ns.check", fn);
        auto floatBB = llvm::BasicBlock::Create(ctx_, "ns.float", fn);
        builder_.CreateCondBr(builder_.CreateAnd(is_long(0), is_long(1)),
                              intBB, checkBB);
        builder_.SetInsertPoint(intBB);
        auto pickL = less ? builder_.CreateICmpSLT(data[1], data[0])
                          : builder_.CreateICmpSGT(data[1], data[0]);
        done(make_long(builder_.CreateSelect(pickL, data[1], data[0])));
        builder_.SetInsertPoint(checkBB);
        builder_.CreateCondBr(builder_.CreateAnd(is_num(0), is_num(1)),
                              floatBB, slowBB);
        builder_.SetInsertPoint(floatBB);
        auto a = as_double(0);
        auto b = as_double(1);
        auto pickF = less ? builder_.CreateFCmpOLT(b, a)
                          : builder_.CreateFCmpOGT(b, a);
        done(make_float(builder_.CreateSelect(pickF, b, a)));
        break;
      }
      case NsFn::MathClamp: {
        // math::clamp: all Long stays Long, any Float widens all three;
        // `x < lo ? lo : (x > hi ? hi : x)` in either domain.
        auto intBB = llvm::BasicBlock::Create(ctx_, "ns.int", fn);
        auto checkBB = llvm::BasicBlock::Create(ctx_, "ns.check", fn);
        auto floatBB = llvm::BasicBlock::Create(ctx_, "ns.float", fn);
        builder_.CreateCondBr(
            builder_.CreateAnd(builder_.CreateAnd(is_long(0), is_long(1)),
                               is_long(2)),
            intBB, checkBB);
        builder_.SetInsertPoint(intBB);
        done(make_long(builder_.CreateSelect(
            builder_.CreateICmpSLT(data[0], data[1]), data[1],
            builder_.CreateSelect(builder_.CreateICmpSGT(data[0], data[2]),
                                  data[2], data[0]))));
        builder_.SetInsertPoint(checkBB);
        builder_.CreateCondBr(
            builder_.CreateAnd(builder_.CreateAnd(is_num(0), is_num(1)),
                               is_num(2)),
            floatBB, slowBB);
        builder_.SetInsertPoint(floatBB);
        auto x = as_double(0);
        auto lo = as_double(1);
        auto hi = as_double(2);
        done(make_float(builder_.CreateSelect(
            builder_.CreateFCmpOLT(x, lo), lo,
            builder_.CreateSelect(builder_.CreateFCmpOGT(x, hi), hi, x))));
        break;
      }
      case NsFn::MathF32: {
        // A Float rounds through IEEE single: fptrunc's round-to-nearest is
        // the very rule scalar_bytes::round_f32 spells out by hand (up to the
        // rounding midpoint float's max, beyond it infinity, NaN unchanged).
        // A Long takes the helper.
        auto floatBB = llvm::BasicBlock::Create(ctx_, "ns.float", fn);
        builder_.CreateCondBr(
            builder_.CreateICmpEQ(tag[0], builder_.getInt8(TAG_FLOAT)), floatBB,
            slowBB);
        builder_.SetInsertPoint(floatBB);
        auto d = builder_.CreateBitCast(data[0], doubleTy);
        done(make_float(builder_.CreateFPExt(
            builder_.CreateFPTrunc(d, builder_.getFloatTy()), doubleTy)));
        break;
      }
      default:
        builder_.CreateBr(slowBB);
        break;
    }

    builder_.SetInsertPoint(slowBB);
    done(with_call_area(args, [&](llvm::Value* area) {
      // The operands stay frame-owned on the helper's throw (borrow
      // contract), as emit_to_float_step's do.
      UnwindCovered cover(this, args);
      return emit_value_call(
          module_->getOrInsertFunction(
              rt::ns_call, valueType_, builder_.getInt32Ty(),
              llvm::PointerType::get(ctx_, 0), i64Ty, i64Ty, i64Ty),
          {builder_.getInt32(static_cast<int32_t>(id)), area,
           builder_.getInt64(static_cast<int64_t>(args.size())),
           builder_.getInt64(line), builder_.getInt64(col)},
          "ns.call");
    }));

    builder_.SetInsertPoint(mergeBB);
    return merge.finish(mergeBB).consume();
  }

  // Value-level unary-minus dispatch: Long negates inline, everything else
  // goes to num_neg (the `_borrow` twin under the VM contract). One dispatch
  // definition, two consumers — compile_unary_minus and the VM lowering's
  // Neg (the emit_arith_step precedent).
  llvm::Value* emit_neg_step(llvm::Value* v) {
    auto tag = extract_tag(v);
    auto fn = builder_.GetInsertBlock()->getParent();
    auto intBB = llvm::BasicBlock::Create(ctx_, "neg.int", fn);
    auto floatBB = llvm::BasicBlock::Create(ctx_, "neg.float", fn);
    auto slowBB = llvm::BasicBlock::Create(ctx_, "neg.slow", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "neg.merge", fn);
    auto sw = builder_.CreateSwitch(tag, slowBB, 2);
    sw->addCase(builder_.getInt8(TAG_LONG), intBB);
    sw->addCase(builder_.getInt8(TAG_FLOAT), floatBB);

    OwnedPhi merge(this, "neg.r");
    builder_.SetInsertPoint(intBB);
    merge.add_incoming(emit_long_neg(v));
    builder_.CreateBr(mergeBB);

    // A known Float tag folds this arm to a bare `fneg` (the comparison and
    // binop Float arms' precedent); the helper below stays for the rest.
    builder_.SetInsertPoint(floatBB);
    merge.add_incoming(emit_float_neg(v));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(slowBB);
    // The operand stays frame-owned (borrow contract) on every throw — the
    // helper's direct type error and a user `__neg__` alike (see
    // emit_binop_dispatch).
    UnwindCovered cover(this, {v});
    merge.add_incoming(emit_value_call(
        module_->getOrInsertFunction(
            rt::num_neg_borrow, valueType_,
            builder_.getInt8Ty(), builder_.getInt64Ty(),
            builder_.getInt64Ty(), builder_.getInt64Ty()),
        {extract_tag(v), extract_data(v),
         current_line_val(), current_column_val()}, "neg.num"));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(mergeBB);
    return merge.finish(mergeBB).consume();
  }

  // emit_neg_step's two numeric arms, which NegL and NegF are alone.
  llvm::Value* emit_long_neg(llvm::Value* v) {
    return make_long(builder_.CreateNeg(extract_data(v), "neg"));
  }
  llvm::Value* emit_float_neg(llvm::Value* v) {
    return make_float(builder_.CreateFNeg(extract_double(v), "fneg"));
  }

  // `~v` — bitwise complement, Long-only (else the typed TypeError). One
  // definition, two consumers — compile_unary_bnot and the VM lowering's
  // BitNot (the emit_neg_step precedent).
  llvm::Value* emit_bnot_step(llvm::Value* v) {
    auto tag = extract_tag(v);
    auto isLong = builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_LONG));
    auto fn = builder_.GetInsertBlock()->getParent();
    auto intBB = llvm::BasicBlock::Create(ctx_, "bnot.int", fn);
    auto errBB = llvm::BasicBlock::Create(ctx_, "bnot.err", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "bnot.merge", fn);
    builder_.CreateCondBr(isLong, intBB, errBB);

    OwnedPhi merge(this, "bnot.r");
    builder_.SetInsertPoint(intBB);
    merge.add_incoming(
        make_long(builder_.CreateNot(extract_data(v), "bnot")));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(errBB);
    emit_type_error_typed("Long", tag);
    builder_.CreateUnreachable();

    builder_.SetInsertPoint(mergeBB);
    return merge.finish(mergeBB).consume();
  }

  // One bitwise / shift step (`|` `^` `&` `<<` `>>` `>>>`), Long-only — a
  // non-Long operand raises the typed TypeError, reporting the lhs first. One
  // definition, two consumers — compile_bitwise and the VM lowering's Bit*
  // ops (the emit_arith_step precedent).
  llvm::Value* emit_bitwise_step(llvm::Value* lhs, llvm::Value* rhs,
                                 std::string_view op) {
    auto longTag = builder_.getInt8(TAG_LONG);
    auto ltag = extract_tag(lhs);
    auto rtag = extract_tag(rhs);
    auto bothLong = builder_.CreateAnd(
        builder_.CreateICmpEQ(ltag, longTag),
        builder_.CreateICmpEQ(rtag, longTag), "bit.bothlong");
    auto fn = builder_.GetInsertBlock()->getParent();
    auto intBB = llvm::BasicBlock::Create(ctx_, "bit.int", fn);
    auto errBB = llvm::BasicBlock::Create(ctx_, "bit.err", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "bit.merge", fn);
    builder_.CreateCondBr(bothLong, intBB, errBB);

    builder_.SetInsertPoint(intBB);
    auto ld = extract_data(lhs);
    auto rd = extract_data(rhs);
    llvm::Value* r;
    if (op == "|") r = builder_.CreateOr(ld, rd, "bor");
    else if (op == "^") r = builder_.CreateXor(ld, rd, "bxor");
    else if (op == "&") r = builder_.CreateAnd(ld, rd, "band");
    else {
      // Mask the shift count to the low 6 bits (operand width) so a count
      // >= 64 is well-defined instead of LLVM `poison` — matching interp's
      // `rhs & 63` (hardware/Java/C# rule). `1 << 64 == 1`.
      auto sh = builder_.CreateAnd(rd, builder_.getInt64(63), "shcnt");
      if (op == "<<") r = builder_.CreateShl(ld, sh, "shl");
      else if (op == ">>>") r = builder_.CreateLShr(ld, sh, "lshr");
      else r = builder_.CreateAShr(ld, sh, "ashr");  // ">>" (signed)
    }
    OwnedPhi step(this, "bit.r");
    step.add_incoming(make_long(r));
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(errBB);
    // Report on whichever operand isn't a Long.
    auto lNotLong = builder_.CreateICmpNE(ltag, longTag);
    auto badTag = builder_.CreateSelect(lNotLong, ltag, rtag);
    emit_type_error_typed("Long", badTag);
    builder_.CreateUnreachable();

    builder_.SetInsertPoint(mergeBB);
    return step.finish(mergeBB).consume();
  }

  // --- Exponentiation ---


  // --- Comparison ---

  // Compile one comparison `lhs OPE rhs` to an i1 (boolean, pre-make_bool).
  // The same three-way dispatch as emit_binop_dispatch: both-Long is an
  // icmp, both-numeric promotes to double and is an fcmp, and everything
  // else — String, Nil, a user `__eq__`/`__lt__`/`cmp`, the type errors on
  // reference types — goes through the runtime helper, which owns those
  // semantics. The numeric arms are exactly the helper's own (_culebra_value_
  // equal / _culebra_scalar_order compare promoted doubles; an ordered fcmp is
  // false on NaN as C++'s `<` is), so a known tag lets SCCP fold the dispatch
  // away where an always-taken call could not.
  // Factored out so compile_condition can chain `a < b < c` as
  // `(a < b) && (b < c)` with each middle operand evaluated once.
  llvm::Value* emit_comparison_i1(llvm::Value* lhs, llvm::Value* rhs,
                                  const std::string& ope_str) {
    // The operands stay frame-owned (borrow contract) on every throw edge of
    // the eq/ordering helpers — direct type error, non-Bool coercion, and a
    // user `__eq__`/`__lt__` dispatch alike.
    UnwindCovered cover(this, {lhs, rhs});
    auto ltag = extract_tag(lhs);
    auto ldata = extract_data(lhs);
    auto rtag = extract_tag(rhs);
    auto rdata = extract_data(rhs);

    bool is_eq = ope_str == "==" || ope_str == "!=";
    llvm::CmpInst::Predicate ipred, fpred;
    const char* ord_rt = nullptr;
    if (is_eq) {
      ipred = llvm::CmpInst::ICMP_EQ;
      fpred = llvm::CmpInst::FCMP_OEQ;
    } else if (ope_str == "<") {
      ipred = llvm::CmpInst::ICMP_SLT;
      fpred = llvm::CmpInst::FCMP_OLT;
      ord_rt = rt::value_less_borrow;
    } else if (ope_str == "<=") {
      ipred = llvm::CmpInst::ICMP_SLE;
      fpred = llvm::CmpInst::FCMP_OLE;
      ord_rt = rt::value_leq_borrow;
    } else if (ope_str == ">") {
      ipred = llvm::CmpInst::ICMP_SGT;
      fpred = llvm::CmpInst::FCMP_OGT;
      ord_rt = rt::value_greater_borrow;
    } else if (ope_str == ">=") {
      ipred = llvm::CmpInst::ICMP_SGE;
      fpred = llvm::CmpInst::FCMP_OGE;
      ord_rt = rt::value_geq_borrow;
    } else {
      throw std::runtime_error("invalid comparison operator");
    }

    auto fn = builder_.GetInsertBlock()->getParent();
    auto intBB = llvm::BasicBlock::Create(ctx_, "cmp.int", fn);
    auto checkNumBB = llvm::BasicBlock::Create(ctx_, "cmp.check_num", fn);
    auto floatBB = llvm::BasicBlock::Create(ctx_, "cmp.float", fn);
    auto slowBB = llvm::BasicBlock::Create(ctx_, "cmp.slow", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "cmp.merge", fn);

    auto longTag = builder_.getInt8(TAG_LONG);
    auto floatTag = builder_.getInt8(TAG_FLOAT);
    auto lIsLong = builder_.CreateICmpEQ(ltag, longTag);
    auto rIsLong = builder_.CreateICmpEQ(rtag, longTag);
    auto bothLong = builder_.CreateAnd(lIsLong, rIsLong, "cmp.bothlong");
    builder_.CreateCondBr(bothLong, intBB, checkNumBB);

    builder_.SetInsertPoint(intBB);
    auto intResult = builder_.CreateICmp(ipred, ldata, rdata, "cmp.i");
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(checkNumBB);
    auto lIsFloat = builder_.CreateICmpEQ(ltag, floatTag);
    auto rIsFloat = builder_.CreateICmpEQ(rtag, floatTag);
    // The lowering of _culebra_promotion_exact: inline for the pairs a
    // promotion answers exactly, the rest to the helper the executor's own
    // arm falls to. Neither side Long selects 0, which is in the window, so
    // two Floats take the fast arm as they should.
    auto bothNum = builder_.CreateAnd(builder_.CreateOr(lIsLong, lIsFloat),
                                      builder_.CreateOr(rIsLong, rIsFloat),
                                      "cmp.bothnum");
    auto exact = builder_.getInt64(_culebra_promotion_exact_max);
    auto longData = builder_.CreateSelect(
        lIsLong, ldata,
        builder_.CreateSelect(rIsLong, rdata, builder_.getInt64(0)),
        "cmp.ldata");
    auto inRange = builder_.CreateAnd(
        builder_.CreateICmpSLE(longData, exact),
        builder_.CreateICmpSGE(longData, builder_.CreateNeg(exact)),
        "cmp.exact");
    auto fastNum = builder_.CreateAnd(bothNum, inRange, "cmp.fastnum");
    builder_.CreateCondBr(fastNum, floatBB, slowBB);

    builder_.SetInsertPoint(floatBB);
    auto floatResult = builder_.CreateFCmp(fpred, num_as_double(lIsLong, ldata, "l"),
                                           num_as_double(rIsLong, rdata, "r"),
                                           "cmp.f");
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(slowBB);
    // Not guarded on the unwind edge: the operands stay frame-owned (borrow
    // contract), so a region's release ladder is the one releaser on the
    // throw path.
    llvm::Value* slowResult;
    if (is_eq) {
      // `==`/`!=` may invoke a user `__eq__`/`eq` whose bool-coercion throws
      // a positionless error; publish the operator position so the exception
      // boundary backfills it (the ordering ops carry line/col explicitly).
      emit_set_op_pos();
      slowResult = emit_call(
          module_->getOrInsertFunction(
              rt::value_equal_borrow, builder_.getInt1Ty(),
              builder_.getInt8Ty(), builder_.getInt64Ty(),
              builder_.getInt8Ty(), builder_.getInt64Ty()),
          {ltag, ldata, rtag, rdata}, "val.eq");
    } else {
      // Separate helpers (rather than deriving <=, >, >= from <) because
      // `nil op nil` is `false` for every ordering operator — not the
      // standard total-order relationship.
      slowResult = emit_call(
          module_->getOrInsertFunction(
              ord_rt, builder_.getInt1Ty(), builder_.getInt8Ty(),
              builder_.getInt64Ty(), builder_.getInt8Ty(),
              builder_.getInt64Ty(), builder_.getInt64Ty(),
              builder_.getInt64Ty()),
          {ltag, ldata, rtag, rdata, current_line_val(),
           current_column_val()},
          "val.ord");
    }
    auto slowEndBB = builder_.GetInsertBlock();
    builder_.CreateBr(mergeBB);

    builder_.SetInsertPoint(mergeBB);
    auto phi = builder_.CreatePHI(builder_.getInt1Ty(), 3, "cmp.r");
    phi->addIncoming(intResult, intBB);
    phi->addIncoming(floatResult, floatBB);
    phi->addIncoming(slowResult, slowEndBB);
    llvm::Value* result = phi;
    if (ope_str == "!=") result = builder_.CreateNot(result, "neq");
    return result;
  }

  // A literal step needs no runtime zero check — the constant is the proof.
  static bool is_nonzero_constant(llvm::Value* v) {
    auto* c = llvm::dyn_cast<llvm::ConstantInt>(v);
    return c && !c->isZero();
  }

  // A zero step never terminates: reject it before the first iteration, as
  // range_iter does on the generic path. Reported at the range expression's
  // own position (the interpreter's `iter_expr`), not the enclosing `for`.
  // A literal non-zero step is already proven safe, so the call is skipped.
  // Shared by compile_for's counted fast path and the bytecode-VM lowering.
  void emit_range_step_check(llvm::Value* stepV, size_t line, size_t col) {
    if (!stepV || is_nonzero_constant(stepV)) return;
    emit_call(module_->getOrInsertFunction(
                  rt::range_step_check, builder_.getVoidTy(),
                  builder_.getInt64Ty(), builder_.getInt64Ty(),
                  builder_.getInt64Ty()),
              {stepV, builder_.getInt64(static_cast<int64_t>(line)),
               builder_.getInt64(static_cast<int64_t>(col))});
  }

  // Per-loop iteration state. One set of allocas per for-in statement; each
  // container kind fills the subset it needs and the shared head dispatches
  // on `kind`. Uniform state is what lets the body be emitted once.
  struct ForCursor {
    llvm::Value* kind;      // i8    — ForKind
    llvm::Value* src;       // ptr   — array storage / string bytes / a
                            //         Shared view's walk
    llvm::Value* pos;       // i64   — element index / byte offset
    llvm::Value* count;     // i64   — element count / byte length
    llvm::Value* iter;      // Value — scope slot owning the protocol iterator
                            //         (nil for the array / string cursors)
    llvm::Value* obj;       // Value — scope slot owning the derived-from value
    llvm::Value* has_next;  // ptr   — hoisted has_next closure
    llvm::Value* next;      // ptr   — hoisted next closure
    // Value — the frame slots that own the two closures above (+1 each, from
    // the open): the iterator may replace its own `next` while it is walked,
    // and the slots' ladder releases them on every exit.
    llvm::Value* owns_has_next = nullptr;
    llvm::Value* owns_next = nullptr;
    // A pending guard (make_pending_guard's contract): holds this iteration's
    // element at +1 only between the advance's store and the body binding
    // taking it over, and nil everywhere else. The advance-to-binding window
    // has throw points (the safepoint, a destructure mismatch), so `for.exc`
    // releases this slot; the nil outside the window is what makes that
    // release unconditional and exactly-once.
    llvm::Value* elem;      // Value — this iteration's element, +1 | nil
  };

  ForCursor make_for_cursor() {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto fn = builder_.GetInsertBlock()->getParent();
    llvm::IRBuilder<> entryB(&fn->getEntryBlock(),
                             fn->getEntryBlock().begin());
    auto zeroVal = llvm::ConstantAggregateZero::get(valueType_);
    ForCursor c;
    c.kind = entryB.CreateAlloca(i8Ty, nullptr, "for.kind");
    c.src = entryB.CreateAlloca(ptrTy, nullptr, "for.src");
    c.pos = entryB.CreateAlloca(i64Ty, nullptr, "for.pos");
    c.count = entryB.CreateAlloca(i64Ty, nullptr, "for.count");
    c.iter = nullptr;  // both hold a +1: compile_for points them at scope slots
    c.obj = nullptr;
    c.has_next = entryB.CreateAlloca(ptrTy, nullptr, "for.has_next.cls");
    c.next = entryB.CreateAlloca(ptrTy, nullptr, "for.next.cls");
    c.elem = entryB.CreateAlloca(valueType_, nullptr, "for.elem.slot");
    entryB.CreateStore(zeroVal, c.elem);
    return c;
  }

  // Array / Tuple / Set: a direct indexed walk, re-reading the size every
  // step so the walk ends where the live container ends (interp-symmetric;
  // see emit_for_advance_array).
  // Shared tail of the two counted cursors: an array walk and a UTF-8 scalar
  // walk differ only in what they count.
  void open_counted_cursor(const ForCursor& c, llvm::Value* ptr,
                           llvm::Value* count, ForKind kind) {
    builder_.CreateStore(ptr, c.src);
    builder_.CreateStore(count, c.count);
    builder_.CreateStore(builder_.getInt64(0), c.pos);
    builder_.CreateStore(builder_.getInt8(kind), c.kind);
  }

  void emit_for_open_array(const ForCursor& c, llvm::Value* arrPtr) {
    auto size = emit_array_size(arrPtr);
    // The array advance re-reads the size rather than reading `c.count`
    // back (the body can resize the receiver); only the string walk, whose
    // subject cannot change under it, consumes the stored count.
    open_counted_cursor(c, arrPtr, size, FOR_ARRAY);
  }

  void emit_for_advance_array(const ForCursor& c, llvm::BasicBlock* advBB,
                              llvm::BasicBlock* bodyBB,
                              llvm::BasicBlock* exitBB) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto fn = advBB->getParent();
    auto stepBB = llvm::BasicBlock::Create(ctx_, "for.next.array.step", fn);

    builder_.SetInsertPoint(advBB);
    auto idx = builder_.CreateLoad(i64Ty, c.pos, "for.i");
    // Re-read the size instead of trusting the cursor's opening count: the
    // body may shrink the receiver, and the walk has to end where the live
    // array ends (interp's rule). Tuples are immutable and the Set branch
    // walks a private materialized copy, so only Array can actually move.
    auto size = emit_array_size(builder_.CreateLoad(ptrTy, c.src));
    builder_.CreateCondBr(builder_.CreateICmpSGE(idx, size), exitBB, stepBB);

    builder_.SetInsertPoint(stepBB);
    builder_.CreateStore(builder_.CreateAdd(idx, builder_.getInt64(1)), c.pos);
    // In range by the compare above. The element is read straight out of the
    // container (a borrow); the body slot releases on scope exit, so hand it
    // a matching +1.
    auto elem = emit_load_elem(
        emit_array_slot(builder_.CreateLoad(ptrTy, c.src), idx));
    builder_.CreateStore(emit_borrow_to_owned(elem), c.elem);
    builder_.CreateBr(bodyBB);
  }

  // A Shared view: the runtime reads position `pos` off the tree, and the
  // element arrives at +1 (culebra_runtime_shared_for_next).
  void emit_for_advance_shared(const ForCursor& c, llvm::BasicBlock* advBB,
                               llvm::BasicBlock* bodyBB,
                               llvm::BasicBlock* exitBB) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto fn = advBB->getParent();
    auto stepBB = llvm::BasicBlock::Create(ctx_, "for.next.shared.step", fn);

    builder_.SetInsertPoint(advBB);
    auto idx = builder_.CreateLoad(i64Ty, c.pos, "for.s.i");
    llvm::Value* ok = nullptr;
    auto elem = with_call_out(
        [&](llvm::Value* tag, llvm::Value* data) {
          ok = emit_call(module_->getOrInsertFunction(rt::shared_for_next,
                                                      i64Ty, ptrTy, i64Ty,
                                                      ptrTy, ptrTy),
                         {builder_.CreateLoad(ptrTy, c.src), idx, tag, data},
                         "for.s.ok");
        },
        "for.s");
    builder_.CreateCondBr(
        builder_.CreateICmpNE(ok, builder_.getInt64(0), "for.s.alive"), stepBB,
        exitBB);

    builder_.SetInsertPoint(stepBB);
    builder_.CreateStore(builder_.CreateAdd(idx, builder_.getInt64(1)), c.pos);
    builder_.CreateStore(elem, c.elem);
    builder_.CreateBr(bodyBB);
  }

  // Iterator trait dispose: call `iter.dispose()` if the cursor holds an
  // iterator and it carries one (culebra_runtime_for_dispose, the executor's
  // own body). The array and string cursors leave the slot nil. Releasing the
  // iterator is not this function's job — `iterAlloca` is a frame slot, so
  // the ordinary teardown frees it on every exit. Shared by the for-in
  // protocol loop's natural-exit / break, exception, and early-`return` paths
  // (the lowering's emit_for_dispose); `swallow_dispose` is the two exits
  // where an exception or a `return` is already under way, which a throwing
  // dispose must not replace.
  void emit_iter_dispose_if_active(llvm::Value* iterAlloca, bool swallow_dispose,
                                   int64_t line, int64_t col) {
    auto i64Ty = builder_.getInt64Ty();
    auto iterFinal = builder_.CreateLoad(valueType_, iterAlloca, "for.iter");
    emit_call(module_->getOrInsertFunction(rt::for_dispose,
                                           builder_.getVoidTy(),
                                           builder_.getInt8Ty(), i64Ty, i64Ty,
                                           i64Ty, i64Ty),
              {extract_tag(iterFinal), extract_data(iterFinal),
               builder_.getInt64(swallow_dispose ? 1 : 0),
               builder_.getInt64(line), builder_.getInt64(col)});
  }

  // Iterator protocol: `c.obj.iter()` yields the iterator, then each `next()`
  // returns `{done, value}` until done. Semantics match `_get_iterator` /
  // `eval_for`'s protocol branch in the interpreter.
  //
  // Refcount flow: the caller has already parked a +1 iterable in `c.obj`
  // (range_iter / object_iter build a fresh one; the user-`iter` arm retains),
  // so every exit path frees it. `iter()` returns a fresh +1 stored in
  // `c.iter`; each method call retains its receiver before invocation (the
  // callee frame releases via its owned `self` slot).
  // `open_line` / `open_col` are the iterable expression's position — where
  // the interpreter reports a broken protocol from, so a bad iterator points
  // at the same source on every backend.
  void emit_for_open_protocol(const ForCursor& c, llvm::Value* open_line,
                              llvm::Value* open_col) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto objVal = builder_.CreateLoad(valueType_, c.obj, "for.proto.src");

    // `iter()`, read, checked and called by the executor's own body.
    Owned iter_owned = own(emit_value_call(
        module_->getOrInsertFunction(rt::for_call_iter, valueType_,
                                     builder_.getInt8Ty(), builder_.getInt64Ty(),
                                     builder_.getInt64Ty(), builder_.getInt64Ty()),
        {extract_tag(objVal), extract_data(objVal), open_line, open_col},
        "for.iter"));

    // `has_next` + `next` are fixed for an iterator's lifetime — resolve both
    // once so each step is a pair of cached closure dispatches rather than a
    // per-iteration `find_slot`. The runtime open validates the protocol and
    // writes the two slots; it is the only place that turns those property
    // values into closure pointers (see culebra_runtime_iter_protocol_open).
    //
    // Opened while the iterator is still in its Owned handle: rejecting a
    // broken one throws, and the unwind-temp window frees the handle on
    // that edge — the slot has not taken ownership yet at this point.
    auto [has_next, next] = with_call_out_pair(
        [&](llvm::Value* has_next_out, llvm::Value* next_out) {
          emit_call(module_->getOrInsertFunction(
                        rt::iter_protocol_open, builder_.getVoidTy(),
                        builder_.getInt8Ty(), builder_.getInt64Ty(),
                        builder_.getInt64Ty(), builder_.getInt64Ty(), ptrTy,
                        ptrTy),
                    {extract_tag(iter_owned.borrow()),
                     extract_data(iter_owned.borrow()), open_line, open_col,
                     has_next_out, next_out});
        },
        ptrTy, ptrTy, "for.proto");
    assert(c.owns_has_next && c.owns_next);
    for (auto [ptr, cache, slot] :
         {std::tuple{has_next, c.has_next, c.owns_has_next},
          std::tuple{next, c.next, c.owns_next}}) {
      builder_.CreateStore(ptr, cache);
      builder_.CreateStore(
          make_value(builder_.getInt8(TAG_FUNC),
                     builder_.CreatePtrToInt(ptr, builder_.getInt64Ty())),
          slot);
    }

    // The slot owns the iterator from here (every exit path releases it); the
    // raw deliberately crosses the blocks below with the slot as its per-edge
    // releaser — hence unchecked.
    llvm::Value* iter_val = iter_owned.consume_unchecked();
    builder_.CreateStore(iter_val, c.iter);
    builder_.CreateStore(builder_.getInt8(FOR_PROTO), c.kind);
  }

  void emit_for_advance_protocol(const ForCursor& c, llvm::BasicBlock* advBB,
                                 llvm::BasicBlock* bodyBB,
                                 llvm::BasicBlock* exitBB, size_t step_line,
                                 size_t step_col) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto fn = advBB->getParent();
    auto stepBB = llvm::BasicBlock::Create(ctx_, "for.next.proto.step", fn);

    builder_.SetInsertPoint(advBB);
    // A step raises positionless (a non-truthy-typed `has_next()` answer, a
    // broken protocol met mid-chain); the interpreter reports those at the
    // statement it was running, so publish the `for` node for the backfill.
    emit_call(module_->getFunction(rt::set_op_pos),
              {builder_.getInt64(static_cast<int64_t>(step_line)),
               builder_.getInt64(static_cast<int64_t>(step_col))});
    auto iterCur = builder_.CreateLoad(valueType_, c.iter, "iter.cur");
    llvm::Value* ok = nullptr;
    auto elem = with_call_out(
        [&](llvm::Value* tag, llvm::Value* data) {
          ok = emit_call(module_->getFunction(rt::iter_advance),
                         {builder_.CreateLoad(ptrTy, c.has_next),
                          builder_.CreateLoad(ptrTy, c.next),
                          extract_tag(iterCur), extract_data(iterCur), tag,
                          data},
                         "for.p.ok");
        },
        "for.p");
    builder_.CreateCondBr(
        builder_.CreateICmpNE(ok, builder_.getInt64(0), "for.p.alive"), stepBB,
        exitBB);

    builder_.SetInsertPoint(stepBB);
    // iter_advance already transferred the step value's +1.
    builder_.CreateStore(elem, c.elem);
    builder_.CreateBr(bodyBB);
  }

  // The for-in head: switch on the iterable's tag, fill `c` with the cursor
  // that walks it, and hand back the block every arm branches to. Shared by
  // compile_for and the bytecode VM's ForOpen, so a loop opens the same way
  // whichever lane compiled it — including which value drives the protocol
  // and which slot ends up owning it.
  //
  // `set_slot` and `own_slot` are the caller's frame-owned Value slots: the
  // Set arm parks its materialised member Array in the first, and the object
  // arms park what `iter()` is called on in the second, so every exit path
  // releases them.
  // `iter_line` / `iter_col` are the iterable expression's position — where
  // the interpreter reports both a non-iterable and a broken protocol.
  llvm::BasicBlock* emit_for_open_dispatch(const ForCursor& c,
                                           llvm::Value* iterable,
                                           llvm::Value* set_slot,
                                           llvm::Value* own_slot,
                                           size_t iter_line, size_t iter_col) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto fn = builder_.GetInsertBlock()->getParent();
    auto tag = extract_tag(iterable);
    auto data = extract_data(iterable);

    auto arrayBB = llvm::BasicBlock::Create(ctx_, "for.array", fn);
    auto setBB    = llvm::BasicBlock::Create(ctx_, "for.set", fn);
    auto objectBB = llvm::BasicBlock::Create(ctx_, "for.object", fn);
    auto stringBB = llvm::BasicBlock::Create(ctx_, "for.string", fn);
    auto badBB = llvm::BasicBlock::Create(ctx_, "for.bad_type", fn);
    auto headBB = llvm::BasicBlock::Create(ctx_, "for.head", fn);

    auto sw = builder_.CreateSwitch(tag, badBB, 6);
    sw->addCase(builder_.getInt8(TAG_ARRAY), arrayBB);
    sw->addCase(builder_.getInt8(TAG_TUPLE), arrayBB);
    sw->addCase(builder_.getInt8(TAG_SET), setBB);
    sw->addCase(builder_.getInt8(TAG_OBJECT), objectBB);
    sw->addCase(builder_.getInt8(TAG_STRING), stringBB);
    sw->addCase(builder_.getInt8(TAG_STRINGVIEW), stringBB);

    builder_.SetInsertPoint(badBB);
    // Attribute the not-iterable error to the iterable expression (like
    // interp's _get_iterator), not the `for` keyword — compile(iter_expr)
    // above restored current_line_/col to the loop head via PosGuard.
    if (iter_line) current_line_ = iter_line;
    if (iter_col) current_column_ = iter_col;
    emit_type_error_typed("Array, Tuple, Set, Object, or String", tag);
    builder_.CreateUnreachable();

    builder_.SetInsertPoint(arrayBB);
    emit_for_open_array(c, builder_.CreateIntToPtr(data, ptrTy));
    builder_.CreateBr(headBB);

    // Set: materialize members into a fresh Array, then walk it with the
    // array cursor.
    builder_.SetInsertPoint(setBB);
    auto setSrcPtr = builder_.CreateIntToPtr(data, ptrTy);
    auto setMembersArr = emit_call(
        module_->getOrInsertFunction(rt::set_to_array, ptrTy, ptrTy),
        {setSrcPtr}, "for.set.arr");
    store_slot(set_slot, make_array(setMembersArr));
    emit_for_open_array(c, setMembersArr);
    builder_.CreateBr(headBB);

    // Object branch picks which value drives the iterator protocol:
    //   range        → its own range_iter (a fresh +1)
    //   `iter` prop  → the object itself (Math.range, user iterators,
    //                  generators, `.code_points()`/`.graphemes()` et al.)
    //   otherwise    → the builtin key iterator (a fresh +1)
    // All three converge on one protocol setup, so the loop below is
    // emitted once no matter which arm ran. A Shared view takes none of
    // them: it is walked by position, as an Array is.
    builder_.SetInsertPoint(objectBB);
    auto objPtr = builder_.CreateIntToPtr(data, ptrTy);
    // A range value iterates start..end (errors if unbounded). It carries
    // no `iter` property, so it must be handled before the keys fallback.
    auto rangeBB = llvm::BasicBlock::Create(ctx_, "for.obj.range", fn);
    auto notRangeBB = llvm::BasicBlock::Create(ctx_, "for.obj.notrange", fn);
    auto protoOpenBB = llvm::BasicBlock::Create(ctx_, "for.obj.open", fn);
    builder_.CreateCondBr(emit_is_range(iterable), rangeBB, notRangeBB);

    builder_.SetInsertPoint(rangeBB);
    auto rangeIt = emit_call(
        module_->getOrInsertFunction(rt::range_iter, ptrTy, builder_.getInt64Ty(),
                                     builder_.getInt64Ty(), builder_.getInt64Ty()),
        {data, current_line_val(), current_column_val()});
    store_slot(own_slot, make_object(rangeIt));
    builder_.CreateBr(protoOpenBB);

    builder_.SetInsertPoint(notRangeBB);
    // The open answers null for an Object that is no view; for one that is,
    // the slot owns what the cursor reads through.
    auto sharedBB = llvm::BasicBlock::Create(ctx_, "for.obj.shared", fn);
    auto notSharedBB =
        llvm::BasicBlock::Create(ctx_, "for.obj.notshared", fn);
    auto walk = emit_call(
        module_->getOrInsertFunction(rt::shared_for_open, ptrTy, ptrTy,
                                     builder_.getInt64Ty(),
                                     builder_.getInt64Ty()),
        {objPtr, builder_.getInt64(static_cast<int64_t>(iter_line)),
         builder_.getInt64(static_cast<int64_t>(iter_col))},
        "for.shared.walk");
    builder_.CreateCondBr(builder_.CreateIsNull(walk), notSharedBB, sharedBB);

    builder_.SetInsertPoint(sharedBB);
    store_slot(own_slot, make_object(walk));
    open_counted_cursor(c, walk, builder_.getInt64(0), FOR_SHARED);
    builder_.CreateBr(headBB);

    builder_.SetInsertPoint(notSharedBB);
    auto hasIter = emit_has_iter_method(objPtr);
    auto keysBB = llvm::BasicBlock::Create(ctx_, "for.obj.keys", fn);
    auto protoBB = llvm::BasicBlock::Create(ctx_, "for.obj.proto", fn);
    builder_.CreateCondBr(hasIter, protoBB, keysBB);

    builder_.SetInsertPoint(keysBB);
    // No user-defined `iter`: drive the builtin object_iter so the same
    // mut_count fail-fast that protects `obj.iter()` also covers the
    // `for k in obj` sugar.
    auto objIter = emit_call(
        module_->getFunction(rt::object_iter),
        {objPtr, builder_.getInt64(static_cast<int64_t>(iter_line)),
         builder_.getInt64(static_cast<int64_t>(iter_col))});
    store_slot(own_slot, make_object(objIter));
    builder_.CreateBr(protoOpenBB);

    builder_.SetInsertPoint(protoBB);
    // The slot owns the value the iterator is derived from, so the borrowed
    // receiver is retained to match the fresh +1 the other two arms hand
    // over. For a self-returning iterator (a generator's iter() = this) that
    // makes two refs on one object, released once each by the two slots.
    store_slot(own_slot, emit_borrow_to_owned(make_value(TAG_OBJECT, data)));
    builder_.CreateBr(protoOpenBB);

    builder_.SetInsertPoint(protoOpenBB);
    emit_for_open_protocol(c,
                           builder_.getInt64(static_cast<int64_t>(iter_line)),
                           builder_.getInt64(static_cast<int64_t>(iter_col)));
    builder_.CreateBr(headBB);

    builder_.SetInsertPoint(stringBB);
    // For StringView, materialize via strlike_to_cstr (TAG_STRING input
    // returns the same ptr — no copy).
    auto strDataPtr = emit_call(
        module_->getFunction(rt::strlike_to_cstr), {tag, data});
    emit_for_open_string(c, strDataPtr);
    builder_.CreateBr(headBB);
    return headBB;
  }

  void emit_for_open_string(const ForCursor& c, llvm::Value* strPtr) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto len = emit_call(
        module_->getOrInsertFunction(rt::str_size, builder_.getInt64Ty(),
                                     ptrTy),
        {strPtr}, "for.slen");
    open_counted_cursor(c, strPtr, len, FOR_STRING);
  }

  void emit_for_advance_string(const ForCursor& c, llvm::BasicBlock* advBB,
                               llvm::BasicBlock* bodyBB,
                               llvm::BasicBlock* exitBB) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto fn = advBB->getParent();
    auto stepBB = llvm::BasicBlock::Create(ctx_, "for.next.string.step", fn);

    builder_.SetInsertPoint(advBB);
    auto strPtr = builder_.CreateLoad(ptrTy, c.src);
    auto off = builder_.CreateLoad(i64Ty, c.pos, "for.o");
    auto scalarLen = emit_call(
        module_->getOrInsertFunction(rt::utf8_scalar_len, i64Ty, ptrTy, i64Ty,
                                     i64Ty),
        {strPtr, off, builder_.CreateLoad(i64Ty, c.count)}, "for.slen1");
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(scalarLen, builder_.getInt64(0)), exitBB, stepBB);

    builder_.SetInsertPoint(stepBB);
    builder_.CreateStore(builder_.CreateAdd(off, scalarLen), c.pos);
    // Yield a 1-scalar StringView into the source buffer (matches interp
    // and `s.iter()`), not a copied String.
    auto scalarView = emit_call(
        module_->getOrInsertFunction(rt::str_scalar_view, ptrTy, ptrTy, i64Ty,
                                     i64Ty),
        {strPtr, off, scalarLen}, "for.sview");
    // A view into the source buffer; the body slot releases it.
    builder_.CreateStore(emit_borrow_to_owned(make_stringview(scalarView)),
                         c.elem);
    builder_.CreateBr(bodyBB);
  }

  // --- Function ---


  // Emit module-level globals describing this function's parameter
  // list, then return a constant pointer to a JitParamMeta struct. The
  // runtime resolver `culebra_runtime_call_with_kwargs` consults this
  // table via the side map keyed by `fn_ptr`. Every function gets a
  // meta global — a nullary one still needs fn.name / fn.return_type
  // for introspection (the minimal-meta arm below).
  // Takes "does this parameter have a default" as bits rather than the
  // default expressions themselves: the bitmask is all the metadata needs,
  // and asking for bits is what lets the bytecode lowering — which has no
  // AST to hand — emit the same globals.
  llvm::Constant* emit_param_meta_global(
      llvm::Function* fn,
      const std::vector<std::string>& paramNames,
      const std::vector<bool>& paramHasDefault,
      std::optional<size_t> kwargsRestIdx = std::nullopt,
      std::optional<size_t> firstKwOnlyIdx = std::nullopt,
      const std::string& fnName = {},
      const std::string& returnType = {},
      const std::vector<bool>& paramMuts = {},
      const std::vector<std::string>& paramTypes = {},
      const std::vector<std::string>& paramDeclaredTypes = {},
      long cbMin = 0, long cbMax = 0,
      const std::vector<std::string>& mutCaptures = {}) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto i8Ty = builder_.getInt8Ty();
    auto fnBase = std::string(fn->getName());

    // Nullary functions still need a meta global so fn.name and
    // fn.return_type can be read by introspection. Emit a minimal
    // meta with null param-array pointers and n_params=0; the
    // runtime helper's loops skip element access when n_params==0.
    // The `mut` bindings the body closes over — nearly always none, so the
    // array is emitted only where there is one. Shared by both arms below.
    llvm::Constant* mutCapG = llvm::ConstantPointerNull::get(ptrTy);
    if (!mutCaptures.empty()) {
      std::vector<llvm::Constant*> caps;
      caps.reserve(mutCaptures.size());
      for (const auto& nm : mutCaptures)
        caps.push_back(builder_.CreateGlobalString(
            nm, ".param.mutcap." + fnBase + "." + nm));
      auto capsArrTy = llvm::ArrayType::get(ptrTy, caps.size());
      mutCapG = new llvm::GlobalVariable(
          *module_, capsArrTy, /*isConstant=*/true,
          llvm::GlobalValue::PrivateLinkage,
          llvm::ConstantArray::get(capsArrTy, caps),
          fnBase + ".pmeta.mutcaps");
    }
    auto nMutCaps =
        llvm::ConstantInt::get(i64Ty, static_cast<int64_t>(mutCaptures.size()));

    if (paramNames.empty()) {
      auto fnNameG = builder_.CreateGlobalString(
          fnName, fnBase + ".pmeta.fn");
      auto retTyG = builder_.CreateGlobalString(
          returnType, fnBase + ".pmeta.ret");
      auto metaTy = llvm::StructType::get(ctx_,
          {ptrTy, ptrTy, i64Ty, i64Ty, i64Ty,
           ptrTy, ptrTy, ptrTy, ptrTy, ptrTy, i64Ty, i64Ty, ptrTy, i64Ty});
      auto nullPtr = llvm::ConstantPointerNull::get(ptrTy);
      auto metaInit = llvm::ConstantStruct::get(
          metaTy,
          {nullPtr, nullPtr,
           llvm::ConstantInt::get(i64Ty, 0),
           llvm::ConstantInt::get(i64Ty, -1),
           llvm::ConstantInt::get(i64Ty, -1),
           llvm::ConstantExpr::getBitCast(fnNameG, ptrTy),
           llvm::ConstantExpr::getBitCast(retTyG, ptrTy),
           nullPtr, nullPtr, nullPtr,
           llvm::ConstantInt::get(i64Ty, cbMin),
           llvm::ConstantInt::get(i64Ty, cbMax),
           mutCapG, nMutCaps});
      auto metaGlobal = new llvm::GlobalVariable(
          *module_, metaTy, /*isConstant=*/true,
          llvm::GlobalValue::PrivateLinkage, metaInit,
          fnBase + ".pmeta");
      return metaGlobal;
    }

    // Names array: one cstring per param.
    std::vector<llvm::Constant*> name_consts;
    name_consts.reserve(paramNames.size());
    for (const auto& nm : paramNames) {
      name_consts.push_back(builder_.CreateGlobalString(
          nm, ".param.name." + fnBase + "." + nm));
    }
    auto namesArrTy = llvm::ArrayType::get(ptrTy, name_consts.size());
    auto namesInit = llvm::ConstantArray::get(namesArrTy, name_consts);
    auto namesGlobal = new llvm::GlobalVariable(
        *module_, namesArrTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage, namesInit,
        fnBase + ".pmeta.names");

    // has_default bitmask: ceil(N/8) bytes, bit i = paramHasDefault[i].
    size_t n_bytes = (paramNames.size() + 7) / 8;
    std::vector<llvm::Constant*> bit_consts(n_bytes,
                                             builder_.getInt8(0));
    for (size_t i = 0; i < paramHasDefault.size(); i++) {
      if (paramHasDefault[i]) {
        auto byte_idx = i / 8;
        auto cur = llvm::cast<llvm::ConstantInt>(bit_consts[byte_idx])
                       ->getZExtValue();
        bit_consts[byte_idx] =
            builder_.getInt8(cur | (1u << (i % 8)));
      }
    }
    auto bitsArrTy = llvm::ArrayType::get(i8Ty, n_bytes);
    auto bitsInit = llvm::ConstantArray::get(bitsArrTy, bit_consts);
    auto bitsGlobal = new llvm::GlobalVariable(
        *module_, bitsArrTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage, bitsInit,
        fnBase + ".pmeta.bits");

    // Introspection-only globals (fn name, return type, param mut bits,
    // param type names). Empty strings replace nullptr so the runtime
    // can always deref these without a null check.
    auto fnNameG = builder_.CreateGlobalString(fnName, fnBase + ".pmeta.fn");
    auto retTyG = builder_.CreateGlobalString(
        returnType, fnBase + ".pmeta.ret");

    std::vector<llvm::Constant*> mut_consts(n_bytes, builder_.getInt8(0));
    for (size_t i = 0; i < paramMuts.size(); i++) {
      if (paramMuts[i]) {
        auto byte_idx = i / 8;
        auto cur = llvm::cast<llvm::ConstantInt>(mut_consts[byte_idx])
                       ->getZExtValue();
        mut_consts[byte_idx] = builder_.getInt8(cur | (1u << (i % 8)));
      }
    }
    auto mutBitsInit = llvm::ConstantArray::get(bitsArrTy, mut_consts);
    auto mutBitsGlobal = new llvm::GlobalVariable(
        *module_, bitsArrTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage, mutBitsInit,
        fnBase + ".pmeta.muts");

    std::vector<llvm::Constant*> type_consts;
    type_consts.reserve(paramNames.size());
    for (size_t i = 0; i < paramNames.size(); i++) {
      const std::string& t = i < paramTypes.size() ? paramTypes[i] : "";
      type_consts.push_back(builder_.CreateGlobalString(
          t, ".param.type." + fnBase + "." + paramNames[i]));
    }
    auto typesArrTy = llvm::ArrayType::get(ptrTy, type_consts.size());
    auto typesInit = llvm::ConstantArray::get(typesArrTy, type_consts);
    auto typesGlobal = new llvm::GlobalVariable(
        *module_, typesArrTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage, typesInit,
        fnBase + ".pmeta.types");

    // Declared (pre-neutralization) types for introspection — same
    // layout as types, falls back to the effective type when missing.
    std::vector<llvm::Constant*> declared_consts;
    declared_consts.reserve(paramNames.size());
    for (size_t i = 0; i < paramNames.size(); i++) {
      const std::string& t = i < paramDeclaredTypes.size() &&
                                 !paramDeclaredTypes[i].empty()
                                 ? paramDeclaredTypes[i]
                                 : (i < paramTypes.size() ? paramTypes[i]
                                                          : std::string());
      declared_consts.push_back(builder_.CreateGlobalString(
          t, ".param.declared." + fnBase + "." + paramNames[i]));
    }
    auto declaredArrTy = llvm::ArrayType::get(ptrTy, declared_consts.size());
    auto declaredInit = llvm::ConstantArray::get(declaredArrTy, declared_consts);
    auto declaredGlobal = new llvm::GlobalVariable(
        *module_, declaredArrTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage, declaredInit,
        fnBase + ".pmeta.declared");

    // Layout matches JitParamMeta in declaration order — append new
    // fields at the end so kwargs dispatch consumers stay unaffected.
    auto metaTy = llvm::StructType::get(ctx_,
        {ptrTy, ptrTy, i64Ty, i64Ty, i64Ty,
         ptrTy, ptrTy, ptrTy, ptrTy, ptrTy, i64Ty, i64Ty, ptrTy, i64Ty});
    auto metaInit = llvm::ConstantStruct::get(
        metaTy,
        {llvm::ConstantExpr::getBitCast(namesGlobal, ptrTy),
         llvm::ConstantExpr::getBitCast(bitsGlobal, ptrTy),
         llvm::ConstantInt::get(i64Ty,
                                static_cast<int64_t>(paramNames.size())),
         llvm::ConstantInt::get(i64Ty,
             kwargsRestIdx ? static_cast<int64_t>(*kwargsRestIdx) : -1),
         llvm::ConstantInt::get(i64Ty,
             firstKwOnlyIdx ? static_cast<int64_t>(*firstKwOnlyIdx) : -1),
         llvm::ConstantExpr::getBitCast(fnNameG, ptrTy),
         llvm::ConstantExpr::getBitCast(retTyG, ptrTy),
         llvm::ConstantExpr::getBitCast(mutBitsGlobal, ptrTy),
         llvm::ConstantExpr::getBitCast(typesGlobal, ptrTy),
         llvm::ConstantExpr::getBitCast(declaredGlobal, ptrTy),
         llvm::ConstantInt::get(i64Ty, cbMin),
         llvm::ConstantInt::get(i64Ty, cbMax),
         mutCapG, nMutCaps});
    auto metaGlobal = new llvm::GlobalVariable(
        *module_, metaTy, /*isConstant=*/true,
        llvm::GlobalValue::PrivateLinkage, metaInit,
        fnBase + ".pmeta");
    return metaGlobal;
  }


  // --- Call ---


  // `obj.name` read as a value (no call parens, no declared type): fire a
  // getter, bind a method's `self` (interp's _wrap_method_with_this), or hand
  // a field through, a fresh +1 on every arm with the receiver borrowed. An
  // own field of an Object whose shape the site's cache knows is read and
  // retained inline; everything else — a Function to bind or a getter, a
  // proto's field, a miss, a non-Object — is one call to prop_value, as
  // the executor's miss is. `.name`/`.params`/`.return_type` on a Function are
  // its own metadata (fn_introspect_get, a fresh value); on anything else
  // they are names like any other, as in the executor. The 16-byte results
  // come back through emit_value_call (the Win64 sret ABI).
  llvm::Value* emit_property_value(llvm::Value* receiver,
                                   const std::string& name) {
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto tag = extract_tag(receiver);
    auto data = extract_data(receiver);
    auto* fn = builder_.GetInsertBlock()->getParent();
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "pval.merge", fn);
    OwnedPhi merge(this, "pval.value");
    if (fn_introspection_name(name)) {
      auto introBB = llvm::BasicBlock::Create(ctx_, "pval.fn", fn);
      auto readBB = llvm::BasicBlock::Create(ctx_, "pval.read", fn);
      builder_.CreateCondBr(
          builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_FUNC)), introBB,
          readBB);
      builder_.SetInsertPoint(introBB);
      merge.add_incoming(emit_value_call(
          module_->getOrInsertFunction(rt::fn_introspect_get, valueType_,
                                       ptrTy, ptrTy),
          {builder_.CreateIntToPtr(data, ptrTy),
           get_or_create_global_str(name, ".fn.prop")},
          "fn.intro"));
      builder_.CreateBr(mergeBB);
      builder_.SetInsertPoint(readBB);
    }
    auto [icTy, icGlobal] = emit_prop_ic_global();
    auto objBB = llvm::BasicBlock::Create(ctx_, "pval.obj", fn);
    auto ownBB = llvm::BasicBlock::Create(ctx_, "pval.own", fn);
    auto plainBB = llvm::BasicBlock::Create(ctx_, "pval.plain", fn);
    auto slowBB = llvm::BasicBlock::Create(ctx_, "pval.slow", fn);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_OBJECT)), objBB,
        slowBB);
    builder_.SetInsertPoint(objBB);
    auto objPtr = builder_.CreateIntToPtr(data, ptrTy);
    auto probe = emit_ic_probe(objPtr, icTy, icGlobal);
    builder_.CreateCondBr(probe.match, ownBB, slowBB);
    builder_.SetInsertPoint(ownBB);
    auto [ownTag, ownData] = emit_prop_ic_own_slot(objPtr, probe.entry);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(ownTag, builder_.getInt8(TAG_FUNC)), slowBB,
        plainBB);
    builder_.SetInsertPoint(plainBB);
    auto field = make_value(ownTag, ownData);
    emit_value_retain(field);
    merge.add_incoming(own(field));
    builder_.CreateBr(mergeBB);
    builder_.SetInsertPoint(slowBB);
    merge.add_incoming(emit_value_call(
        module_->getOrInsertFunction(rt::prop_value, valueType_, i8Ty, i64Ty,
                                     ptrTy, ptrTy, i64Ty, i64Ty),
        {tag, data, get_or_create_global_str(name, ".key"), icGlobal,
         current_line_val(), current_column_val()},
        "pval.slow"));
    builder_.CreateBr(mergeBB);
    builder_.SetInsertPoint(mergeBB);
    return merge.finish(mergeBB).consume();
  }

  // The tag the compiler promised a declared field's read, verified on the
  // borrowed view before anything is made of it. The contract holds for an
  // instance of the declared class, so the compare is never taken; what it
  // buys is that a receiver wearing the class's name without its writes
  // cannot make the payload be read as the wrong kind of value. Inline
  // compare, cold `[[noreturn]]` reject, so the fast path is one predictable
  // branch — and the view comes back with a *constant* tag, which is the
  // whole point: the retain the read would owe, the Function arm it would
  // branch on, the release after it, and the tag tests in whatever consumes
  // it all fold away at emission.
  llvm::Value* emit_field_type_guard(llvm::Value* view, int8_t want,
                                     const std::string& key) {
    auto i64Ty = builder_.getInt64Ty();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto* fn = builder_.GetInsertBlock()->getParent();
    auto badBB = llvm::BasicBlock::Create(ctx_, "field.type.bad", fn);
    auto okBB = llvm::BasicBlock::Create(ctx_, "field.type.ok", fn);
    llvm::MDBuilder mdb(ctx_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(extract_tag(view), builder_.getInt8(want)), okBB,
        badBB, mdb.createBranchWeights(1u << 20, 1));
    builder_.SetInsertPoint(badBB);
    emit_call(
        module_->getOrInsertFunction(rt::field_type_reject,
                                     builder_.getVoidTy(),
                                     builder_.getInt8Ty(), ptrTy, i64Ty, i64Ty),
        {builder_.getInt8(want), get_or_create_global_str(key, ".vm.propname"),
         current_line_val(), current_column_val()});
    builder_.CreateUnreachable();
    builder_.SetInsertPoint(okBB);
    return make_value(static_cast<uint8_t>(want), extract_data(view));
  }

  // A read site's own inline cache; the layout mirrors JitPropIC word for
  // word. The IR reads all three (emit_property_get: the own slot, then the
  // proto hit) and the runtime helper fills them, so a slot it writes there
  // is one the IR indexes with. Every word starts at kIcCold, which matches
  // no shape (null included), so the first read always misses to the slow
  // path and can never fast-path into an OOB slots[0].
  std::pair<llvm::StructType*, llvm::GlobalVariable*> emit_prop_ic_global() {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto icTy = llvm::StructType::get(ctx_, {i64Ty, ptrTy, i64Ty});
    static_assert(offsetof(JitPropIC, owner_shape) == 8 &&
                  offsetof(JitPropIC, proto) == 16 && sizeof(JitPropIC) == 24);
    auto* cold = llvm::ConstantInt::get(i64Ty, kIcCold);
    auto* icInit = llvm::ConstantStruct::get(
        icTy, {cold, llvm::ConstantExpr::getIntToPtr(cold, ptrTy), cold});
    auto* icGlobal = new llvm::GlobalVariable(
        *module_, icTy, /*isConstant=*/false,
        llvm::GlobalValue::PrivateLinkage, icInit,
        ".prop.ic." + std::to_string(prop_ic_counter_++));
    return {icTy, icGlobal};
  }

  // A write site's own inline cache (JitPropSetIC): the same "a plain
  // `self.x = value` at this exact site always sees the same starting shape"
  // observation the read cache exploits, applied to writes. The entry starts
  // at kIcCold, which matches no shape — a freshly-allocated instance's null
  // included (JitPropIC's own convention).
  std::pair<llvm::StructType*, llvm::GlobalVariable*>
  emit_prop_set_ic_global() {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i64Ty = builder_.getInt64Ty();
    auto icTy = llvm::StructType::get(ctx_, {i64Ty, ptrTy});
    static_assert(offsetof(JitPropSetIC, result) == 8 &&
                  sizeof(JitPropSetIC) == 16);
    auto* icInit = llvm::ConstantStruct::get(
        icTy, {llvm::ConstantInt::get(i64Ty, kIcCold),
               llvm::ConstantPointerNull::get(ptrTy)});
    auto* icGlobal = new llvm::GlobalVariable(
        *module_, icTy, /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
        icInit, ".prop.set.ic." + std::to_string(prop_set_ic_counter_++));
    return {icTy, icGlobal};
  }

  // `slots[offset].value` of `holder`, borrowed, as the tag/data pair a
  // merge takes.
  std::pair<llvm::Value*, llvm::Value*> emit_object_slot(llvm::Value* holder,
                                                         llvm::Value* offset) {
    auto v = emit_load_elem(emit_object_entry_ptr(holder, offset));
    return {extract_tag(v), extract_data(v)};
  }

  // One word of an inline cache, loaded whole: other isolates running this
  // code may be priming it (see kIcCold). `unordered` is a plain load that
  // cannot tear and that the optimizer still treats as one.
  llvm::Value* emit_ic_load(llvm::Type* ty, llvm::Value* ptr,
                            const llvm::Twine& name) {
    auto* ld = builder_.CreateLoad(ty, ptr, name);
    ld->setAtomic(llvm::AtomicOrdering::Unordered);
    ld->setAlignment(llvm::Align(8));
    return ld;
  }

  // Whether cache `entry` guards on `shape` (_ic_matches).
  llvm::Value* emit_ic_matches(llvm::Value* entry, llvm::Value* shape,
                               const llvm::Twine& name) {
    auto i64Ty = builder_.getInt64Ty();
    auto diff = builder_.CreateXor(entry, builder_.CreatePtrToInt(shape, i64Ty));
    return builder_.CreateICmpEQ(
        builder_.CreateAnd(diff, llvm::ConstantInt::get(i64Ty, kIcShapeMask)),
        llvm::ConstantInt::get(i64Ty, 0), name);
  }

  // The slot a read cache's `entry` recorded (_ic_slot: no read entry carries
  // the transition bit).
  llvm::Value* emit_ic_slot(llvm::Value* entry, const llvm::Twine& name) {
    return builder_.CreateLShr(entry, kIcShapeBits, name);
  }

  // The receiver's shape, a site's cache entry (word 0 of a read or a write
  // cache), and whether that entry guards on this shape.
  struct IcProbe {
    llvm::Value* obj_shape;
    llvm::Value* entry;
    llvm::Value* match;
  };
  IcProbe emit_ic_probe(llvm::Value* objPtr, llvm::StructType* icTy,
                        llvm::GlobalVariable* ic) {
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto objShape = builder_.CreateLoad(
        ptrTy,
        builder_.CreateConstInBoundsGEP1_64(builder_.getInt8Ty(), objPtr,
                                            offsetof(JitObject, shape),
                                            "shape.fieldp"),
        "obj.shape");
    auto entry =
        emit_ic_load(builder_.getInt64Ty(),
                     builder_.CreateStructGEP(icTy, ic, 0, "ic.entry.p"),
                     "ic.entry");
    return {objShape, entry, emit_ic_matches(entry, objShape, "shape.match")};
  }

  // The own slot that entry recorded, for a receiver whose shape matched.
  std::pair<llvm::Value*, llvm::Value*> emit_prop_ic_own_slot(
      llvm::Value* objPtr, llvm::Value* entry) {
    return emit_object_slot(objPtr, emit_ic_slot(entry, "ic.off"));
  }

  // Get a property from an object (TAG_OBJECT required).
  //
  // Inlines a V8/SpiderMonkey-style monomorphic inline cache: each call
  // site owns a private IC global (JitPropIC). Fast path (no runtime
  // call): load `obj->shape`, compare it with the own entry's shape bits,
  // and on hit load `slots.data()[slot].value` directly. Slow
  // path: call `culebra_runtime_object_get_ic`, which looks up the
  // shape and refreshes the IC. Layout assumption: std::vector's first
  // member is its data pointer (true on libc++/libstdc++/MSVC STL).
  llvm::Value* emit_property_get(llvm::Value* receiver,
                                    const std::string& name,
                                    bool own_receiver = false,
                                    bool as_callee = false) {
    // Callee-cleans: with own_receiver the slow-path helper
    // (culebra_runtime_prop_get) is the sole releaser of the receiver on
    // its direct-error unwind edge —
    // exclude it from the unwind-temp window. A borrow caller's receiver
    // (own_receiver=false) keeps its own cleaner and needs no window either
    // way; covering only the owning form keeps the declaration precise.
    std::optional<UnwindCovered> cover;
    if (own_receiver) cover.emplace(this, std::initializer_list<llvm::Value*>{receiver});
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();

    auto tag = extract_tag(receiver);
    auto fn = builder_.GetInsertBlock()->getParent();

    // Function introspection: `.name` / `.params` / `.return_type` on a
    // function value follow a separate runtime path. Object IC stays
    // intact for receivers tagged TAG_OBJECT (a user-defined property
    // named `name` still resolves through the IC).
    bool fn_mode = fn_introspection_name(name);
    llvm::BasicBlock* finalMergeBB = nullptr;
    std::optional<OwnedPhi> finalMerge;
    if (fn_mode) {
      auto isFn =
          builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_FUNC), "is.fn");
      auto fnBB = llvm::BasicBlock::Create(ctx_, "prop.fn", fn);
      auto notFnBB = llvm::BasicBlock::Create(ctx_, "prop.not_fn", fn);
      finalMergeBB = llvm::BasicBlock::Create(ctx_, "prop.final", fn);
      finalMerge.emplace(this, "prop.result");
      builder_.CreateCondBr(isFn, fnBB, notFnBB);

      builder_.SetInsertPoint(fnBB);
      auto clsPtr = builder_.CreateIntToPtr(extract_data(receiver), ptrTy);
      auto keyPtr = builder_.CreateGlobalString(name, ".fn.prop");
      // Caller (compile_call_with_builtins) runs swap_owned on the
      // returned value, which retains the introspection result and releases
      // the original receiver. The Object path leaves receiver alive too —
      // mirror that contract here.
      finalMerge->add_incoming(emit_value_call(
          module_->getOrInsertFunction(rt::fn_introspect_get,
                                       valueType_, ptrTy, ptrTy),
          {clsPtr, keyPtr}, "fn.intro"));
      builder_.CreateBr(finalMergeBB);

      builder_.SetInsertPoint(notFnBB);
    }

    // Tag dispatch. Only the monomorphic object fast path (shape hit ->
    // direct slot read) is inlined; every cold case — IC miss, the
    // permissive "container reads a missing member as Nil" rule, and the
    // scalar TypeError — funnels through culebra_runtime_prop_get, so those
    // semantics live in one runtime function instead of being re-emitted as
    // IR at every read site. Keeping only the fast path inline also halves
    // the per-site block count, which is what SROA's dominance-frontier walk
    // scales with. The for-in iterator protocol only feeds TAG_OBJECT
    // receivers here, so its lookups stay on the fast path.
    auto recvData = extract_data(receiver);
    auto keyPtr = builder_.CreateGlobalString(name, ".key");

    auto [icTy, icGlobal] = emit_prop_ic_global();

    auto objBB = llvm::BasicBlock::Create(ctx_, "prop.obj", fn);
    auto fastBB = llvm::BasicBlock::Create(ctx_, "prop.fast", fn);
    auto protoBB = llvm::BasicBlock::Create(ctx_, "prop.proto", fn);
    auto protoFastBB = llvm::BasicBlock::Create(ctx_, "prop.proto.fast", fn);
    auto slowBB = llvm::BasicBlock::Create(ctx_, "prop.slow", fn);
    auto mergeBB = llvm::BasicBlock::Create(ctx_, "prop.merge", fn);

    // Non-object receivers skip straight to the cold path.
    auto isObj =
        builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_OBJECT), "is.obj");
    builder_.CreateCondBr(isObj, objBB, slowBB);

    // Object: take the fast path only when its shape matches the cache.
    builder_.SetInsertPoint(objBB);
    auto objPtr = builder_.CreateIntToPtr(recvData, ptrTy);
    auto probe = emit_ic_probe(objPtr, icTy, icGlobal);
    builder_.CreateCondBr(probe.match, fastBB, protoBB);

    builder_.SetInsertPoint(fastBB);
    auto [fastTag, fastData] = emit_prop_ic_own_slot(objPtr, probe.entry);
    builder_.CreateBr(mergeBB);
    auto fastEnd = builder_.GetInsertBlock();

    // The cached proto hit — the runtime helper's own second question,
    // asked here so a method read (`obj.f()`, data in own slots and the
    // method on the shared meta behind `proto`) costs no call either: the
    // receiver's shape is the one whose own scan missed, it has a proto (a
    // dictionary keeps its index in that word, so its flag is checked
    // first), and that proto's shape is the one the answer was cached for.
    builder_.SetInsertPoint(protoBB);
    auto icOwnerShape = emit_ic_load(
        ptrTy, builder_.CreateStructGEP(icTy, icGlobal, 1, "ic.owner.p"),
        "ic.owner");
    auto ownerMatch =
        builder_.CreateICmpEQ(probe.obj_shape, icOwnerShape, "owner.match");
    // One block, not two: the three tests fold into one condition.
    auto [hasProto, shapeHolder] = emit_proto_or_self(objPtr);
    auto protoShape = builder_.CreateLoad(
        ptrTy,
        builder_.CreateConstInBoundsGEP1_64(
            i8Ty, shapeHolder, offsetof(JitObject, shape), "proto.shape.p"),
        "proto.shape");
    auto icProto = emit_ic_load(
        i64Ty, builder_.CreateStructGEP(icTy, icGlobal, 2, "ic.proto.p"),
        "ic.proto");
    auto protoMatch = builder_.CreateAnd(
        builder_.CreateAnd(ownerMatch, hasProto),
        emit_ic_matches(icProto, protoShape, "pshape.match"), "proto.match");
    builder_.CreateCondBr(protoMatch, protoFastBB, slowBB);

    builder_.SetInsertPoint(protoFastBB);
    auto [protoTag, protoData] =
        emit_object_slot(shapeHolder, emit_ic_slot(icProto, "ic.poff"));
    builder_.CreateBr(mergeBB);
    auto protoEnd = builder_.GetInsertBlock();

    // Cold path: non-object, IC miss, or scalar error — one runtime call.
    // Returns the value in registers (no out-param allocas: those would
    // escape to the call and survive SROA, dominating the backend's
    // alloca count in property-heavy code).
    builder_.SetInsertPoint(slowBB);
    auto slowResult = emit_value_call(
        module_->getOrInsertFunction(rt::prop_get, valueType_,
                                     i8Ty, i64Ty, ptrTy, ptrTy,
                                     i64Ty, i64Ty, builder_.getInt1Ty(),
                                     builder_.getInt1Ty()),
        {tag, recvData, keyPtr, icGlobal,
         current_line_val(), current_column_val(),
         builder_.getInt1(own_receiver), builder_.getInt1(as_callee)},
        "prop.slow");
    auto slowTag = extract_tag(slowResult);
    auto slowData = extract_data(slowResult);
    builder_.CreateBr(mergeBB);
    auto slowEnd = builder_.GetInsertBlock();

    builder_.SetInsertPoint(mergeBB);
    auto tagPhi = builder_.CreatePHI(i8Ty, 3, "prop.tag");
    tagPhi->addIncoming(fastTag, fastEnd);
    tagPhi->addIncoming(protoTag, protoEnd);
    tagPhi->addIncoming(slowTag, slowEnd);
    auto dataPhi = builder_.CreatePHI(i64Ty, 3, "prop.data");
    dataPhi->addIncoming(fastData, fastEnd);
    dataPhi->addIncoming(protoData, protoEnd);
    dataPhi->addIncoming(slowData, slowEnd);

    llvm::Value* result = make_value(tagPhi, dataPhi);

    // Merge with the function-introspection branch when active.
    if (fn_mode) {
      // The fn-introspection path (fnBB) yields a fresh +1 value, so the
      // caller releases the receiver without retaining the result (see the
      // `.name`/`.params`/`.return_type` branch in the postfix loop). The
      // object path here returns a BORROWED slot value (+0), so retain it to
      // give the merged result uniform +1 ownership. Without this, an object
      // whose `params`/`name`/`return_type` field holds a heap value (e.g. a
      // server req's `params` sub-object) is returned borrowed but treated as
      // owned → premature free → heap corruption. Scalars no-op (tag-aware),
      // which is why this only surfaced for object-valued fields.
      emit_value_retain(result);
      finalMerge->add_incoming(own(result));
      builder_.CreateBr(finalMergeBB);
      builder_.SetInsertPoint(finalMergeBB);
      return finalMerge->finish(finalMergeBB).consume();
    }
    return result;
  }

  // Whether an Object has a proto (JitObject::proto(): a dictionary keeps its
  // index in that word, so its flag is checked first), and a pointer to read
  // proto fields through — the object itself when there is none, a JitObject
  // either way, so a caller tests the flag and reads without a second block.
  std::pair<llvm::Value*, llvm::Value*> emit_proto_or_self(
      llvm::Value* objPtr) {
    auto i8Ty = builder_.getInt8Ty();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto isDict = builder_.CreateICmpNE(
        builder_.CreateLoad(i8Ty,
                            builder_.CreateConstInBoundsGEP1_64(
                                i8Ty, objPtr, offsetof(JitObject, is_dict),
                                "is_dict.p"),
                            "is_dict"),
        builder_.getInt8(0));
    auto protoPtr = builder_.CreateLoad(
        ptrTy,
        builder_.CreateConstInBoundsGEP1_64(
            i8Ty, objPtr, offsetof(JitObject, proto_), "proto.p"),
        "proto");
    auto hasProto = builder_.CreateAnd(
        builder_.CreateNot(isDict),
        builder_.CreateICmpNE(protoPtr,
                              llvm::ConstantPointerNull::get(ptrTy)),
        "has.proto");
    return {hasProto, builder_.CreateSelect(hasProto, protoPtr, objPtr,
                                            "proto.or.self")};
  }

  // check_pos_count_cls at a site passing `argc` (> 0) positionals to the
  // closure at `clsPtr`, called only when it would throw: the closure has a
  // meta and its keyword-only run starts below `argc`. Unsigned, so a
  // first_kw_only_idx of -1 (no run) is never below it. A dispatcher has no
  // meta, so the helper's own dispatcher exemption is never needed here.
  void emit_pos_count_check(llvm::Value* clsPtr, int64_t argc, int64_t line,
                            int64_t col) {
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto fn = builder_.GetInsertBlock()->getParent();
    auto metaBB = llvm::BasicBlock::Create(ctx_, "kwonly.meta", fn);
    auto callBB = llvm::BasicBlock::Create(ctx_, "kwonly.call", fn);
    auto contBB = llvm::BasicBlock::Create(ctx_, "kwonly.cont", fn);
    auto meta = builder_.CreateLoad(
        ptrTy,
        builder_.CreateConstInBoundsGEP1_64(i8Ty, clsPtr,
                                            offsetof(JitClosure, meta),
                                            "cls.meta.p"),
        "cls.meta");
    builder_.CreateCondBr(
        builder_.CreateICmpNE(meta, llvm::ConstantPointerNull::get(ptrTy)),
        metaBB, contBB);
    builder_.SetInsertPoint(metaBB);
    auto cap = builder_.CreateLoad(
        i64Ty,
        builder_.CreateConstInBoundsGEP1_64(
            i8Ty, meta, offsetof(JitParamMeta, first_kw_only_idx),
            "kwonly.idx.p"),
        "kwonly.idx");
    llvm::MDBuilder mdb(ctx_);
    builder_.CreateCondBr(
        builder_.CreateICmpULT(cap, builder_.getInt64(argc), "kwonly.over"),
        callBB, contBB, mdb.createBranchWeights(1, 1u << 20));
    builder_.SetInsertPoint(callBB);
    emit_call(module_->getOrInsertFunction(rt::check_pos_count_cls,
                                           builder_.getVoidTy(), ptrTy, i64Ty,
                                           i64Ty, i64Ty),
              {clsPtr, builder_.getInt64(argc), builder_.getInt64(line),
               builder_.getInt64(col)});
    builder_.CreateBr(contBB);
    builder_.SetInsertPoint(contBB);
  }

  // Array or Tuple: the two tags backed by a JitArray.
  llvm::Value* emit_is_seq(llvm::Value* tag) {
    return builder_.CreateOr(
        builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_ARRAY)),
        builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_TUPLE)), "is_seq");
  }

  // `&arr->items[idx]` with the runtime's bounds rule inlined, so an
  // in-range subscript is a load and a compare rather than a runtime call. A
  // negative `idx` counts from the end, for a read and a store alike. A miss
  // raises the IndexError the runtime helpers raise, at the same position.
  llvm::Value* emit_array_elem_ptr(llvm::Value* arrPtr, llvm::Value* idx) {
    auto fn = builder_.GetInsertBlock()->getParent();
    auto size = emit_array_size(arrPtr);
    auto at = builder_.CreateSelect(
        builder_.CreateICmpSLT(idx, builder_.getInt64(0)),
        builder_.CreateAdd(size, idx), idx, "arr.at");
    // Unsigned, so an index still negative wraps above every size.
    auto hitBB = llvm::BasicBlock::Create(ctx_, "arr.hit", fn);
    auto missBB = llvm::BasicBlock::Create(ctx_, "arr.miss", fn);
    llvm::MDBuilder mdb(ctx_);
    builder_.CreateCondBr(builder_.CreateICmpULT(at, size, "arr.in_range"),
                          hitBB, missBB, mdb.createBranchWeights(1u << 20, 1));
    builder_.SetInsertPoint(missBB);
    emit_throw_error("IndexError", "index out of range", current_line_,
                     current_column_);
    close_block_unreachable();
    builder_.SetInsertPoint(hitBB);
    return emit_array_slot(arrPtr, at);
  }

  // `arr->size`, the live element count of an Array or Tuple.
  llvm::Value* emit_array_size(llvm::Value* arrPtr) {
    return builder_.CreateLoad(
        builder_.getInt64Ty(),
        builder_.CreateConstInBoundsGEP1_64(builder_.getInt8Ty(), arrPtr,
                                            offsetof(JitArray, size),
                                            "arr.size.p"),
        "arr.size");
  }

  // `&arr->items[at]` for an `at` the caller has already bounds-checked.
  llvm::Value* emit_array_slot(llvm::Value* arrPtr, llvm::Value* at) {
    auto i8Ty = builder_.getInt8Ty();
    auto items = builder_.CreateLoad(
        llvm::PointerType::get(ctx_, 0),
        builder_.CreateConstInBoundsGEP1_64(i8Ty, arrPtr,
                                            offsetof(JitArray, items),
                                            "arr.items.p"),
        "arr.items");
    return builder_.CreateInBoundsGEP(
        i8Ty, items,
        builder_.CreateMul(at, builder_.getInt64(sizeof(JitValue))),
        "arr.elem.p");
  }

  // `&obj->slots[offset]`, an own property's entry. Its value sits at the
  // entry's start, so emit_load_elem / emit_store_elem read and write it.
  llvm::Value* emit_object_entry_ptr(llvm::Value* objPtr,
                                     llvm::Value* offset) {
    static_assert(offsetof(JitObjectEntry, value) == 0);
    auto i8Ty = builder_.getInt8Ty();
    auto slotsData = builder_.CreateLoad(
        llvm::PointerType::get(ctx_, 0),
        builder_.CreateConstInBoundsGEP1_64(i8Ty, objPtr,
                                            offsetof(JitObject, slots),
                                            "slots.vec.p"),
        "slots.data");
    return builder_.CreateInBoundsGEP(
        i8Ty, slotsData,
        builder_.CreateMul(offset,
                           builder_.getInt64(sizeof(JitObjectEntry))),
        "entry.p");
  }

  // The borrowed value at an element address from emit_array_elem_ptr.
  llvm::Value* emit_load_elem(llvm::Value* elemPtr) {
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    auto t = builder_.CreateLoad(i8Ty, elemPtr, "elem.tag");
    auto d = builder_.CreateLoad(
        i64Ty,
        builder_.CreateConstInBoundsGEP1_64(i8Ty, elemPtr,
                                            offsetof(JitValue, data),
                                            "elem.data.p"),
        "elem.data");
    return make_value(t, d);
  }

  // Store `val` at an element address, the tag widened to JitValue's i64.
  void emit_store_elem(llvm::Value* elemPtr, llvm::Value* val) {
    auto i8Ty = builder_.getInt8Ty();
    builder_.CreateStore(
        builder_.CreateZExt(extract_tag(val), builder_.getInt64Ty()), elemPtr);
    builder_.CreateStore(
        extract_data(val),
        builder_.CreateConstInBoundsGEP1_64(i8Ty, elemPtr,
                                            offsetof(JitValue, data),
                                            "elem.data.p"));
  }

  // _jit_replace_value as IR: store `val` (its +1 absorbed) at `ptr`, then
  // release what it replaced — a drop that release runs finds `val` there.
  void emit_replace_value(llvm::Value* ptr, llvm::Value* val) {
    auto old = emit_load_elem(ptr);
    emit_store_elem(ptr, val);
    emit_value_release(old);
  }

  // i1: is `key` a range value? (culebra_runtime_is_range short-circuits
  // non-Object tags internally.)
  llvm::Value* emit_is_range(llvm::Value* key) {
    auto i8Ty = builder_.getInt8Ty();
    auto i64Ty = builder_.getInt64Ty();
    // The helper's own first test is the tag; asking it here keeps a Long
    // subscript — nearly every subscript — from paying a call to learn it is
    // not a Range.
    auto tag = extract_tag(key);
    auto isObj = builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_OBJECT),
                                       "range.is_obj");
    auto* fn = builder_.GetInsertBlock()->getParent();
    auto* fromBB = builder_.GetInsertBlock();
    auto askBB = llvm::BasicBlock::Create(ctx_, "range.ask", fn);
    auto joinBB = llvm::BasicBlock::Create(ctx_, "range.join", fn);
    builder_.CreateCondBr(isObj, askBB, joinBB);
    builder_.SetInsertPoint(askBB);
    auto r = emit_call(
        module_->getOrInsertFunction(rt::is_range, i8Ty, i8Ty, i64Ty),
        {tag, extract_data(key)});
    auto asked = builder_.CreateICmpNE(r, builder_.getInt8(0));
    auto* askEnd = builder_.GetInsertBlock();
    close_block(joinBB);
    builder_.SetInsertPoint(joinBB);
    auto* phi = builder_.CreatePHI(builder_.getInt1Ty(), 2, "is.range");
    phi->addIncoming(builder_.getFalse(), fromBB);
    phi->addIncoming(asked, askEnd);
    return phi;
  }


  // Whether `tag` names a value interp's to_object rejects outright, so a
  // member access on it fails at the property read — before any argument of
  // the call is evaluated.
  llvm::Value* emit_is_scalar_tag(llvm::Value* tag) {
    return builder_.CreateOr(
        builder_.CreateOr(
            builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_NIL)),
            builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_BOOL))),
        builder_.CreateOr(
            builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_LONG)),
            builder_.CreateICmpEQ(tag, builder_.getInt8(TAG_FLOAT))));
  }

  // The length probe behind `.size()` / `.empty()` / `.presence()`: switch on
  // the receiver tag (Tuple rides with Array), take each container's length
  // its own way, and merge them into one i64. MethGate ran first, so every
  // tag reaching here has a length: the Set arm takes the switch's default,
  // as in the executor's bmeth_size. `label` names the blocks. Returns with
  // the builder inserting at the merge block, so a caller only has to turn
  // the length into its own result.
  llvm::Value* emit_size_probe(llvm::Value* receiver, llvm::Value* tag,
                               const std::string& label) {
    auto fn = builder_.GetInsertBlock()->getParent();
    auto ptrTy = llvm::PointerType::get(ctx_, 0);
    auto block = [&](const char* name) {
      return llvm::BasicBlock::Create(ctx_, label + "." + name, fn);
    };
    auto arrBB = block("arr");
    auto objBB = block("obj");
    auto strBB = block("str");
    auto svBB = block("sv");
    auto setBB = block("set");
    auto mergeBB = block("len");  // not ".merge" — presence names its own

    auto sw = builder_.CreateSwitch(tag, setBB, 5);
    sw->addCase(builder_.getInt8(TAG_ARRAY), arrBB);
    sw->addCase(builder_.getInt8(TAG_TUPLE), arrBB);
    sw->addCase(builder_.getInt8(TAG_OBJECT), objBB);
    sw->addCase(builder_.getInt8(TAG_STRING), strBB);
    sw->addCase(builder_.getInt8(TAG_STRINGVIEW), svBB);

    // The PHI names where each arm actually leaves from, which is not where it
    // started when a helper splits the block.
    llvm::SmallVector<std::pair<llvm::Value*, llvm::BasicBlock*>, 5> arms;
    auto arm = [&](llvm::BasicBlock* bb, auto emit) {
      builder_.SetInsertPoint(bb);
      auto* size = emit(builder_.CreateIntToPtr(extract_data(receiver), ptrTy));
      arms.push_back({size, builder_.GetInsertBlock()});
      builder_.CreateBr(mergeBB);
    };

    arm(arrBB, [&](llvm::Value* p) {
      return emit_array_size(p);
    });
    arm(objBB, [&](llvm::Value* p) {
      return emit_call(module_->getFunction(rt::object_size), {p}, "osz");
    });
    arm(strBB, [&](llvm::Value* p) {
      return emit_call(module_->getFunction(rt::str_size), {p}, "ssz");
    });
    // JitStringView { ptr, len } — load len at offset 8.
    arm(svBB, [&](llvm::Value* p) -> llvm::Value* {
      auto lenPtr =
          builder_.CreateConstInBoundsGEP1_64(builder_.getInt8Ty(), p, 8);
      return builder_.CreateLoad(builder_.getInt64Ty(), lenPtr, "svsz");
    });
    arm(setBB, [&](llvm::Value* p) {
      return emit_call(module_->getOrInsertFunction(
                           rt::set_size, builder_.getInt64Ty(), ptrTy),
                       {p}, "ssz2");
    });

    builder_.SetInsertPoint(mergeBB);
    auto phi = builder_.CreatePHI(builder_.getInt64Ty(),
                                  static_cast<unsigned>(arms.size()), "sz");
    for (auto& [size, bb] : arms) phi->addIncoming(size, bb);
    return phi;
  }


  // Whether an Object receiver is a closed builtin namespace. Valid only where
  // the tag is already known to be TAG_OBJECT — it probes the pointer. A
  // namespace resolves every member name itself (as a member, or as the
  // property read's AttributeError), so both backends' UFCS gates count one as
  // having the property.
  llvm::Value* emit_object_is_namespace(llvm::Value* data,
                                        const char* name = "is.ns") {
    return builder_.CreateICmpNE(
        emit_call(module_->getFunction(rt::is_namespace), {data}, name),
        builder_.getInt8(0));
  }


  // --- Execution ---

  // Optimizes again the functions past the cut that a run calls often
  // (cut_big_functions, docs/internals/vm.md §7): a counter's request
  // compiles the snapshot into this run's LLJIT and stores the code in
  // `<f>.code`; frames in the old code finish there. (AArch64 readers rely on
  // ORC's cache flush before the release store, as JIT engines do, not `isb`.)
  class Reoptimizer {
   public:
    // CULEBRA_JIT_REOPTIMIZE: unset (or `background`), a thread of its own
    // compiles while the program goes on; `wait` compiles on the thread whose
    // call reached the count, so the next call runs the optimized code (for
    // tests and benches); `off` never compiles.
    enum class Mode { background, wait, off };
    static Mode mode() {
      static const Mode m = [] {
        const char* v = std::getenv("CULEBRA_JIT_REOPTIMIZE");
        const std::string_view s = v ? v : "";
        if (s.empty() || s == "background") return Mode::background;
        if (s == "wait") return Mode::wait;
        if (s == "off") return Mode::off;
        std::fprintf(stderr,
                     "culebra: CULEBRA_JIT_REOPTIMIZE=%s is not one of "
                     "background, wait, off; taking background\n", v);
        return Mode::background;
      }();
      return m;
    }

    // CULEBRA_JIT_REOPTIMIZE_CALLS: how many calls make a function worth it.
    static int64_t calls_before() {
      static const int64_t n = [] {
        const char* v = std::getenv("CULEBRA_JIT_REOPTIMIZE_CALLS");
        long long k = v ? std::strtoll(v, nullptr, 10) : 0;
        return k > 0 ? static_cast<int64_t>(k) : int64_t{100};
      }();
      return n;
    }

    // Arms the counters of the module `jit` has linked: from here on a
    // function's count reaching zero asks this Reoptimizer. The module holds
    // its address from here on, so it outlives `jit` (exec declares it
    // first), and stop() ends its work on `jit` before `jit` goes.
    Reoptimizer(llvm::orc::LLJIT& jit, std::vector<Reoptimizable> fns)
        : jit_(jit) {
      enlist(this);
      auto addr = [&](const std::string& name) -> void* {
        auto sym = jit.lookup(name);
        if (sym) return sym->toPtr<void*>();
        llvm::consumeError(sym.takeError());
        return nullptr;
      };
      auto* host = static_cast<Reoptimizer**>(addr(kReoptContext));
      if (!host) return;
      *host = this;
      // A function's place is its id, the one its counter passes. A counter
      // reaches zero once, so each armed function asks once.
      for (auto& f : fns) {
        auto* code = static_cast<void**>(addr(f.name + ".code"));
        auto* calls = static_cast<int64_t*>(addr(f.name + ".calls"));
        fns_.push_back({std::move(f), code});
        if (code && calls)
          std::atomic_ref<int64_t>(*calls).store(calls_before(),
                                                 std::memory_order_relaxed);
      }
    }

    ~Reoptimizer() {
      stop();
      delist(this);
    }

    // The run is ending: calls still arriving (an isolate not yet joined, a
    // thread the run does not join) do nothing, what is queued is dropped,
    // and a compile under way skips the rest of its pipeline (the backend,
    // once begun, runs to its end). Waits for a compile on another thread.
    void stop() {
      {
        std::lock_guard lock(mu_);
        closed_ = true;
      }
      ready_.notify_all();
      std::call_once(joined_, [&] {
        if (worker_.joinable()) worker_.join();
      });
    }

    // What a counter calls (kReoptRequest), with the module's context.
    static void request_from_code(Reoptimizer* self, int64_t id) noexcept {
      if (self) self->request(static_cast<size_t>(id));
    }

   private:
    struct Fn {
      Reoptimizable from;
      void** code;
    };

    void request(size_t id) noexcept {
      std::lock_guard lock(mu_);
      if (closed_ || id >= fns_.size()) return;
      // Under the lock: one compile at a time, whichever thread asks.
      if (mode() == Mode::wait) return compile(fns_[id]);
      queue_.push_back(id);
      if (!worker_.joinable()) {
        try {
          worker_ = std::thread([this] { work(); });
        } catch (const std::exception& e) {
          queue_.clear();
          return report(fns_[id], e.what());
        }
      }
      ready_.notify_one();
    }

    void work() {
      std::unique_lock lock(mu_);
      for (;;) {
        ready_.wait(lock, [&] { return closed_ || !queue_.empty(); });
        if (closed_) {
          for (const size_t id : queue_) cancelled(fns_[id]);
          return;
        }
        const size_t id = queue_.front();
        queue_.pop_front();
        lock.unlock();
        compile(fns_[id]);
        lock.lock();
      }
    }

    // Sys.exit does not unwind the run, so an exit hook stops every live
    // Reoptimizer before LLVM's statics go, holding the list so none is freed
    // under it.
    struct Live {
      std::mutex mu;
      std::vector<Reoptimizer*> all;
    };
    static Live& live() {
      static Live l;
      static const bool armed = (arm_exit_hook(stop_all), true);
      (void)armed;
      return l;
    }
    static void stop_all() {
      std::lock_guard lock(live().mu);
      for (auto* r : live().all) r->stop();
    }
    static void enlist(Reoptimizer* r) {
      auto& l = live();
      std::lock_guard lock(l.mu);
      l.all.push_back(r);
    }
    static void delist(Reoptimizer* r) {
      auto& l = live();
      std::lock_guard lock(l.mu);
      std::erase(l.all, r);
    }

    void compile(Fn& f) noexcept {
      try {
        compile_or_throw(f);
      } catch (const std::exception& e) {
        report(f, e.what());
      }
    }

    void compile_or_throw(Fn& f) {
      using namespace llvm;
      auto t0 = std::chrono::steady_clock::now();
      // The object cache's two keys, as for the program: the snapshot under
      // this binary (a hit skips the pipeline), then its optimized text.
      std::string source_key;
      if (object_cache())
        source_key = source_key_for(f.from.bitcode, f.from.opt_level, false);
      Error err = Error::success();
      if (auto objects = cached_objects(source_key); !objects.empty()) {
        err = jit_.addObjectFile(std::move(objects.front()));
      } else {
        auto ctx = std::make_unique<LLVMContext>();
        auto mod = parseBitcodeFile(
            MemoryBufferRef(f.from.bitcode, f.from.name), *ctx);
        if (!mod) return report(f, toString(mod.takeError()));
        std::string().swap(f.from.bitcode);
        optimize_module(**mod, f.from.opt_level, &closed_);
        if (closed_) return cancelled(f);
        if (auto object = keyed_object(**mod, source_key, false))
          err = jit_.addObjectFile(std::move(object));
        else
          err = jit_.addIRModule(orc::ThreadSafeModule(
              std::move(*mod), orc::ThreadSafeContext(std::move(ctx))));
      }
      if (err) return report(f, toString(std::move(err)));
      auto code = jit_.lookup(f.from.name + ".opt");
      if (!code) return report(f, toString(code.takeError()));
      std::atomic_ref<void*>(*f.code).store(code->toPtr<void*>(),
                                            std::memory_order_release);
      os_release_free_heap();
      time_phase("reopt", t0, f.from.name);
    }

    static void cancelled(const Fn& f) {
      if (time_passes())
        std::fprintf(stderr, "[jit-time] reopt    cancelled  %s\n",
                     f.from.name.c_str());
    }

    // The function goes on in the code it has.
    static void report(const Fn& f, const std::string& why) {
      std::fprintf(stderr, "culebra: --jit could not optimize %s again: %s\n",
                   f.from.name.c_str(), why.c_str());
    }

    llvm::orc::LLJIT& jit_;
    std::vector<Fn> fns_;
    std::mutex mu_;
    std::condition_variable ready_;
    std::deque<size_t> queue_;
    // Set under mu_; read by the pipeline's pass gate without it.
    std::atomic<bool> closed_ = false;
    std::thread worker_;
    std::once_flag joined_;
  };

  // A large program, or one whose top level compiles_fast, is compiled as
  // several objects side by side, each from its own copy of the module in its
  // own context (docs/internals/vm.md §7). How many depends on the program
  // alone, never on the machine, so the objects and their cache keys are the
  // same everywhere. CULEBRA_JIT_PART_SIZE, the instructions a part is given,
  // is for tests.
  static constexpr size_t kPartInstructions = 100'000;
  static constexpr size_t kMaxParts = 32;
  static size_t part_instructions() {
    static const size_t n = [] {
      const char* env = std::getenv("CULEBRA_JIT_PART_SIZE");
      size_t v = env ? std::strtoull(env, nullptr, 10) : 0;
      return v ? v : kPartInstructions;
    }();
    return n;
  }
  static size_t part_count(const llvm::Module& mod) {
    return std::min<size_t>(kMaxParts,
                            mod.getInstructionCount() / part_instructions());
  }

  // A callee this small shares its callers' part, so the attributes the
  // pipeline infers for it reach their code. It is a balance, not an inlining
  // bound (no lowered function is inlined into another): a small callee many
  // functions share joins them all, and 1,000 put 58% of Kauai in one part.
  static constexpr unsigned kJoinCalleeInstructions = 500;

  // A module split into parts: its one bitcode, which part has the body of
  // each function and the definition of each global, and how the parts'
  // objects reach each other's symbols.
  struct Parts {
    std::string bitcode;
    llvm::StringMap<size_t> owner;
    size_t count = 0;
    // Part 0 is the top level's alone, for the fast backend (compiles_fast).
    bool entry_fast = false;
    bool fast(size_t i) const { return entry_fast && i == 0; }
    ObjectLink link = ObjectLink::loaded;
  };

  // `mod` in up to `count` parts, or none when it is to be compiled whole; a
  // top level that compiles_fast has one more, which holds no other function. A
  // function and its small direct callees go into one part; the calls of
  // `entry`, the top level, are left out, which would join much of the
  // program. A global is defined in the one part that uses it, or else in
  // part 0. Only what another part uses is exported, and a linked one under
  // `<entry>.<name>`, so two modules' parts cannot collide in one image.
  static std::optional<Parts> split_into_parts(llvm::Module& mod, size_t count,
                                               ObjectLink link,
                                               llvm::StringRef entry_name) {
    using namespace llvm;
    const Function* entry = mod.getFunction(entry_name);
    const bool entry_fast = compiles_fast(entry);
    if (count < 2 && !entry_fast) return std::nullopt;
    // Counted once: getInstructionCount walks the whole function.
    DenseMap<const Function*, unsigned> size_of;
    for (auto& f : mod)
      if (!f.isDeclaration()) size_of[&f] = f.getInstructionCount();
    EquivalenceClasses<const Function*> classes;
    for (auto& f : mod) {
      if (f.isDeclaration()) continue;
      classes.insert(&f);
      if (&f == entry) continue;
      for (auto& inst : instructions(f))
        if (auto* call = dyn_cast<CallBase>(&inst))
          if (auto* callee = call->getCalledFunction();
              callee && !callee->isDeclaration() && callee != entry &&
              size_of.lookup(callee) < kJoinCalleeInstructions)
            classes.unionSets(&f, callee);
    }
    // Largest class first onto the lightest part, ties in the module's order:
    // the same program splits the same way every run.
    MapVector<const Function*, size_t> sizes;
    for (auto& f : mod)
      if (!f.isDeclaration() && !(entry_fast && &f == entry))
        sizes[classes.getLeaderValue(&f)] += size_of.lookup(&f);
    count = std::min(std::max<size_t>(count, 1), sizes.size());
    if (count < 2 && !entry_fast) return std::nullopt;
    std::vector<std::pair<const Function*, size_t>> order(sizes.begin(),
                                                          sizes.end());
    std::stable_sort(order.begin(), order.end(), [](auto& x, auto& y) {
      return x.second > y.second;
    });
    std::vector<size_t> weight(count, 0);
    DenseMap<const Function*, size_t> part_of;
    if (entry_fast) part_of[entry] = 0;  // a class of its own
    for (auto& [leader, n] : order) {
      auto i = std::min_element(weight.begin(), weight.end()) - weight.begin();
      weight[i] += n;
      part_of[leader] = entry_fast + static_cast<size_t>(i);
    }
    auto part_of_fn = [&](const Function* f) {
      return part_of.lookup(classes.getLeaderValue(f));
    };
    // The parts whose code uses `gv`, through any constant expression; false
    // when a use is not code (another global's initializer).
    auto parts_using = [&](const GlobalValue& gv, SmallSet<size_t, 4>& in) {
      SmallVector<const User*, 8> work(gv.users());
      SmallPtrSet<const User*, 8> seen;
      while (!work.empty()) {
        const User* u = work.pop_back_val();
        if (!seen.insert(u).second) continue;
        if (auto* inst = dyn_cast<Instruction>(u)) {
          in.insert(part_of_fn(inst->getFunction()));
        } else if (isa<ConstantExpr>(u) || isa<ConstantAggregate>(u)) {
          work.append(u->user_begin(), u->user_end());
        } else {
          return false;
        }
      }
      return true;
    };
    Parts parts;
    parts.count = entry_fast + count;
    parts.entry_fast = entry_fast;
    parts.link = link;
    nameUnamedGlobals(mod);
    // The top level is exported as it is: a linked one keeps its own name and
    // visibility, whether or not a part refers to it (`culebra build`'s main).
    assert(!entry || !entry->hasLocalLinkage());
    for (auto& gv : mod.global_values()) {
      assert(!gv.hasAppendingLinkage() && !gv.isThreadLocal());
      if (gv.isDeclaration() || address_means_nothing(gv)) continue;
      SmallSet<size_t, 4> in;
      bool code_alone = parts_using(gv, in);
      size_t at = 0;
      if (auto* f = dyn_cast<Function>(&gv))
        at = part_of_fn(f);
      else if (code_alone && in.size() == 1)
        at = *in.begin();
      bool used_elsewhere =
          !code_alone || any_of(in, [&](size_t p) { return p != at; });
      if (used_elsewhere && gv.hasLocalLinkage()) {
        // The `.` also keeps the name off the export lists, which match
        // `culebra_[A-Za-z0-9_]+` (cmake/exported_symbols.txt, the .def).
        if (link == ObjectLink::linked)
          gv.setName(entry_name + "." + gv.getName());
        export_local(gv, link);
      }
      parts.owner[gv.getName()] = at;
    }
    raw_string_ostream os(parts.bitcode);
    WriteBitcodeToFile(mod, os);
    os.flush();
    return parts;
  }

  // Part `i`: the bodies and definitions it owns are read, the rest of the
  // program declared.
  static llvm::Expected<std::unique_ptr<llvm::Module>> read_part(
      const Parts& parts, size_t i, llvm::LLVMContext& ctx) {
    using namespace llvm;
    auto mod = getLazyBitcodeModule(
        MemoryBufferRef(parts.bitcode, "culebra"), ctx);
    if (!mod) return mod.takeError();
    const bool coff = Triple((*mod)->getTargetTriple()).isOSBinFormatCOFF();
    for (auto& f : **mod) {
      if (f.isDeclaration()) continue;
      if (parts.owner.lookup(f.getName()) == i) {
        if (auto err = f.materialize()) return std::move(err);
      } else {
        f.deleteBody();
        refer_to_other_object(f, /*defines=*/true, coff, parts.link);
      }
    }
    if (auto err = (*mod)->materializeAll()) return std::move(err);
    for (auto& g : (*mod)->globals()) {
      // A local one is used by its own part alone, and dropped from the others
      // before their backends run (optimize_parts).
      if (g.isDeclaration() || g.hasLocalLinkage() ||
          parts.owner.lookup(g.getName()) == i)
        continue;
      // A constant's value is still there to fold from.
      if (g.isConstant()) {
        g.setLinkage(GlobalValue::AvailableExternallyLinkage);
      } else {
        g.setInitializer(nullptr);
        g.setLinkage(GlobalValue::ExternalLinkage);
      }
      refer_to_other_object(g, /*defines=*/true, coff, parts.link);
    }
    return mod;
  }

  // What the pipeline does for a part at -O1 and up: the other parts' locals
  // go, rather than into every part's object.
  static void drop_unused_globals(llvm::Module& mod) {
    using namespace llvm;
    PassBuilder PB;
    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    GlobalDCEPass().run(mod, MAM);
  }

  // Reads each part, optimizes it and hands it to `emit(i, module)`, which
  // returns an error or nothing, on as many threads as the machine has cores
  // for. Returns the first error. Free the module the parts were split from
  // first: its memory goes back to the OS here.
  template <class Emit>
  static std::string optimize_parts(const Parts& parts, int opt_level,
                                    Emit&& emit) {
    using namespace llvm;
    std::vector<std::string> errors(parts.count);
    auto one = [&](size_t i) {
      LLVMContext ctx;
      auto mod = read_part(parts, i, ctx);
      if (!mod) {
        errors[i] = toString(mod.takeError());
        return;
      }
      if (opt_level > 0)
        optimize_module(**mod, opt_level);
      else
        drop_unused_globals(**mod);
      errors[i] = emit(i, **mod);
    };
    // LLVM's pass timers are one per process, so a timed run takes turns.
    if (time_passes()) TimePassesIsEnabled = true;
    const size_t threads =
        time_passes()
            ? 1
            : std::min<size_t>(
                  parts.count,
                  heavyweight_hardware_concurrency().compute_thread_count());
    // Each thread allocates from an arena of its own, so the pages free in
    // another only add to the peak. Released once per `threads` parts: after
    // every one, the thread's next would fault the same pages in again.
    os_release_free_heap();
    std::atomic<size_t> next = 0, finished = 0;
    auto work = [&] {
      for (size_t i; (i = next++) < parts.count;) {
        one(i);
        if (++finished % threads == 0) os_release_free_heap();
      }
    };
    {
      // This thread is one of them; each has its 16 MB of stack.
      std::vector<SizedThread> others;
      for (size_t t = 1; t < threads; ++t) others.emplace_back(work);
      work();
      for (auto& t : others) t.join();
    }
    for (auto& e : errors)
      if (!e.empty()) return e;
    return {};
  }

  // Optimizes and compiles each part for the host, and keeps them in the
  // object cache as `cached_objects` and `cached_snapshots` read them.
  static std::vector<std::unique_ptr<llvm::MemoryBuffer>> compile_parts(
      const Parts& parts, int opt_level, const std::string& source_key,
      const std::vector<Reoptimizable>& snapshots,
      std::chrono::steady_clock::time_point& phase_t) {
    using namespace llvm;
    std::optional<orc::JITTargetMachineBuilder> target;
    create_jit_instance(/*fast_codegen=*/false, &target);
    assert(target);
    auto* cache = object_cache();
    struct Part {
      std::unique_ptr<MemoryBuffer> object;
      std::string key;
      bool compiled = false;
    };
    std::vector<Part> done(parts.count);
    auto error = optimize_parts(
        parts, opt_level, [&](size_t i, Module& mod) -> std::string {
          Part& out = done[i];
          const bool fast = parts.fast(i);
          if (cache) {
            out.key = object_key_for(mod, fast);
            out.object = cache->object(out.key);
            if (out.object) return {};
          }
          auto builder = *target;
          if (fast) apply_fast_codegen(builder);
          auto tm = builder.createTargetMachine();
          if (!tm) return toString(tm.takeError());
          auto object = orc::SimpleCompiler(**tm)(mod);
          if (!object) return toString(object.takeError());
          out.object = std::move(*object);
          out.compiled = true;
          return {};
        });
    if (!error.empty())
      report_fatal_error(StringRef(error), /*gen_crash_diag=*/false);
    std::vector<std::unique_ptr<MemoryBuffer>> objects;
    std::vector<std::string> keys;
    bool compiled = false;
    for (auto& p : done) {
      compiled |= p.compiled;
      if (cache) {
        if (p.compiled) cache->store(p.key, p.object->getBuffer());
        keys.push_back(p.key);
      }
      objects.push_back(std::move(p.object));
    }
    if (cache) {
      if (compiled) cache->trim_if_due();
      keep_snapshots(program_key(keys), snapshots);
      cache->remember(source_key, keys);
    }
    time_phase(compiled ? "optimize" : "cached", phase_t);
    return objects;
  }

  // `objects` are the program's, from an earlier run (cached_objects,
  // keyed_object) or compiled in parts: given any, they are linked and the
  // module is dropped unread.
  static void exec(std::unique_ptr<llvm::LLVMContext> ctx,
                   std::unique_ptr<llvm::Module> mod,
                   bool fast_codegen = false,
                   std::vector<std::unique_ptr<llvm::MemoryBuffer>>
                       objects = {},
                   std::vector<Reoptimizable> reoptimizable = {}) {
    using namespace llvm;
    auto phase_t = std::chrono::steady_clock::now();
    // Before `jit`: the code holds its address for as long as `jit` maps it.
    std::optional<Reoptimizer> reoptimizer;
    auto jit = create_jit_instance(fast_codegen);
    // Its work on `jit` ends before `jit` goes, once the guard below has
    // joined the isolates that could still ask it for some.
    struct StopReoptimizer {
      std::optional<Reoptimizer>& r;
      ~StopReoptimizer() {
        if (r) r->stop();
      }
    } stop_reoptimizer{reoptimizer};
    // Declared after `jit`, so on any exit path it runs before `jit` tears
    // down: every isolate's compiled body is the same JitClosure::fn_ptr in
    // this LLJIT, and one still running when the code is freed returns into
    // unmapped memory.
    ScriptTeardownGuard script_teardown_guard;
    if (!objects.empty()) {
      mod.reset();
      ctx.reset();
      for (auto& object : objects)
        cantFail(jit->addObjectFile(std::move(object)));
    } else {
      orc::ThreadSafeContext tsctx(std::move(ctx));
      // The backend's passes run under ORC's legacy pass manager, which reads
      // this global at construction; the report prints once codegen is done.
      if (time_passes()) TimePassesIsEnabled = true;
      cantFail(jit->addIRModule(
          orc::ThreadSafeModule(std::move(mod), std::move(tsctx))));
    }

    auto mainFn =
        cantFail(jit->lookup("__culebra_main")).toPtr<void (*)()>();
    if (time_passes()) reportAndResetTimings();
    time_phase("codegen", phase_t);
    if (!reoptimizable.empty() && Reoptimizer::mode() != Reoptimizer::Mode::off)
      reoptimizer.emplace(*jit, std::move(reoptimizable));
    // The compile's memory is freed by now, but glibc returns only the top of
    // its heap by itself: without this a long run goes on holding it (some
    // 570 MB for a 3D game).
    os_release_free_heap();
    // GAP5 detector fixture (debug/tests only): CULEBRA_GC_TEST_LEAK=1 mints
    // one orphaned +1 array before the program body runs, so the teardown
    // audit has a leak to fire on. Run it under CULEBRA_GC_NEVER=1, or a
    // mid-run collect may sweep the orphan first.
    if (std::getenv("CULEBRA_GC_TEST_LEAK")) {
      (void)culebra_runtime_array_new();
    }
    // Force a collect while the LLJIT (and therefore every closure's
    // `fn_ptr`) is still alive — on BOTH success and throw paths. Without
    // this, leaked residue holding a `drop` survives until the heap is torn
    // down at process exit; by then the JIT module is gone and the drop
    // closure's native code is dangling, which segfaults. RAII guard covers
    // the throw-rethrow branch too (the catch below converts the
    // CulebraException to std::runtime_error, which unwinds before any plain
    // trailing statement would run).
    //
    // Drops are SUPPRESSED across this teardown collect: program exit is the
    // same point §16 leaks top-level bindings without firing `drop`, and an
    // orphan cycle surviving to exit is morally a top-level leftover (the
    // interp has no teardown collect, so it never finalizes these either —
    // cleanup is `with`/`defer`/explicit, not exit-time). Suppressing here
    // keeps the two backends symmetric at exit. The collect still SWEEPS, so
    // the residue's memory is reclaimed before module teardown (only the
    // finalize pass is skipped) — the dangling-native-code segfault above
    // cannot occur because no drop fires.
    struct CollectGuard {
      ~CollectGuard() {
        // GAP5: the top-level body has returned, so the mutator is quiescent
        // (no expression in flight) yet the module/namespace roots are still
        // wired — the one sound point to audit for inflated-RC leaks and abort
        // at their birth site (no-op unless CULEBRA_GC_LEAK_ABORT=1). Do it
        // BEFORE the reclaiming collect, while the leaked residue is still live.
        _gc_heap().assert_quiescent();
        _gc_heap().maybe_audit_leaks(_jit_thread.depth);
        bool saved = _jit_drop_suppressed();
        _jit_drop_suppressed() = true;
        _gc_heap().collect();  // reclaim leaked residue before module teardown
        _jit_drop_suppressed() = saved;
      }
    } collect_guard;
    culebra_runtime_run_telling_uncaught([&] {
      try {
        mainFn();
        time_phase("run", phase_t);
      } catch (const CulebraException& e) {
        // Format first, then consume the carrier's reference (the payload's
        // final +1 — releasing first would free it under the formatter).
        auto s = format_uncaught_throw(e);
        culebra_runtime_consume_throw(e);
        // Run (best-effort) any top-level defers the uncaught throw
        // skipped, so the global defer stack is drained between runs.
        try {
          culebra_runtime_defer_run_to(0);
        } catch (...) {}
        throw std::runtime_error(std::move(s));
      } catch (const culebra::Interrupted&) {
        culebra_runtime_release_passed_error();
        throw;
      } catch (culebra::CulebraError& e) {
        culebra_runtime_release_passed_error();
        // Run (best-effort) any top-level defers the uncaught error skipped, so
        // the global defer stack is drained — mirrors the CulebraException path
        // above and the interpreter's flush_top_defers (e.g. a top-level `defer`
        // still fires on an uncaught Ctrl+C / runtime error).
        try { culebra_runtime_defer_run_to(0); } catch (...) {}
        // Uncaught runtime error (kind/message). Backfill a positionless one
        // from the published op position before it reaches main.cc's formatter;
        // aot_bootstrap does the same.
        _jit_backfill_op_pos(e);
        throw;
      }
    });
  }
};

}  // namespace culebra

#endif  // CULEBRA_JIT_ENABLED
