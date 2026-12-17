#pragma once

// An error's trace through compiled code: the line table the lowering writes
// (vm::Lowering::TraceDebugInfo), which the JIT reads back out of the objects
// it links and `culebra build` out of the program's (trace_dwarf in
// jit/jit.h). What a trace needs of it is written here alone. LLVM only, no
// runtime.

#include <string>
#include <string_view>

#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/Module.h"

namespace culebra::trace_dwarf {

// What the line table says beyond positions, in names a source can't make.
// The file of code that runs in no frame of the trace (a prologue's checks):
// a path never holds this byte.
inline constexpr std::string_view kHiddenFile = "\x01";
// A file's name, its separators spelled with bytes no path holds: the
// backend splits a name at them into a directory and a file, which the
// reader joins again in the host's own style, and a trace prints the path as
// display_path spelled it.
inline constexpr std::string_view kPathBytes = "/\\:";
inline std::string file_name(std::string_view path) {
  std::string out(path);
  for (char& ch : out)
    if (auto k = kPathBytes.find(ch); k != std::string_view::npos)
      ch = static_cast<char>(2 + k);
  return out;
}
inline std::string path_of(std::string_view name) {
  std::string out(name);
  for (char& ch : out)
    if (ch >= 2 && static_cast<size_t>(ch - 2) < kPathBytes.size())
      ch = kPathBytes[static_cast<size_t>(ch - 2)];
  return out;
}

// A function's name, tagged '+' for a `defer` body (Call::continues) and '.'
// for any other; a module's top level is "." alone. Untagged: no function of
// a trace's.
inline std::string function_name(std::string_view name, bool continues) {
  std::string out(1, continues ? '+' : '.');
  out.append(name);
  return out;
}

// --- Writing: what the backend has to keep ----------------------------------

// The compile unit of a traced module's line table. DebugInfoForProfiling
// makes every function keep its subprogram, which names it in the trace:
// without it a line-tables-only unit writes the subprogram of a function with
// no inlined call on Mach-O alone (DwarfDebug::endFunctionImpl), and on ELF
// and COFF each such frame read as library code.
inline llvm::DICompileUnit* compile_unit(llvm::DIBuilder& di,
                                         llvm::DIFile* file) {
  return di.createCompileUnit(llvm::dwarf::DW_LANG_C, file, "culebra",
                              /*isOptimized=*/true, "", 0, "",
                              llvm::DICompileUnit::LineTablesOnly,
                              /*DWOId=*/0, /*SplitDebugInlining=*/true,
                              /*DebugInfoForProfiling=*/true);
}

// The subprogram of one function of user code (function_name's tags).
inline llvm::DISubprogram* function(llvm::DIBuilder& di, llvm::DIFile* file,
                                    std::string_view name, bool continues,
                                    llvm::DISubroutineType* type) {
  return di.createFunction(
      file, function_name(name, continues), "", file, 0, type, 0,
      llvm::DINode::FlagZero,
      llvm::DISubprogram::SPFlagDefinition | llvm::DISubprogram::SPFlagOptimized);
}

// After the module's last function: what makes its metadata a line table.
inline void finish_module(llvm::DIBuilder& di, llvm::Module& m) {
  di.finalize();
  m.addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                  llvm::DEBUG_METADATA_VERSION);
  // DWARF on every target, COFF's included: it is what the trace reads.
  m.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
}

}  // namespace culebra::trace_dwarf
