#pragma once

// An error's trace through code the JIT compiled: the line table the lowering
// writes (vm::Lowering::TraceDebugInfo), read back out of the object the
// backend made of it, the way a debugger's backtrace reads a binary. Nothing
// of it runs while the code does. The JIT keeps each object it links, with
// where each piece of its code was placed, and reads the line table when an
// error is first raised through that code (LinkedObject; LinkPlugin under
// JITLink, LoadListener under RuntimeDyld). `culebra build --error-trace` reads
// the program's at build time into the table the binary carries (trace_table in
// jit.h), since a binary keeps no line table of its own.
//
// A return address is mapped to the object's own address of its instruction,
// and the line table names the function and the position there. No symbol
// takes part: a linker may drop the symbol of a function whose code it keeps
// (JITLink prunes an ELF local function, called through its section), and a
// format may type its symbols as it likes. The one requirement on the object
// is that each function of user code has its subprogram (compile_unit).
//
// LLVM only, no runtime: tests/jit_trace_dwarf_test.cc compiles this header
// alone and checks both halves on every object format the JIT emits.

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/ExecutionEngine/JITEventListener.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Object/SymbolSize.h"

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

// --- Reading -----------------------------------------------------------------

// One call an instruction runs in. `library`: code with no line table of
// user code, which a trace leaves out.
struct Call {
  bool library = true;
  std::string file, function;  // the path as display_path spelled it
  int64_t line = 0, col = 0;
  bool continues = false;  // a `defer` body, counted as its function
};

// The calls the instruction at `at` runs in, innermost first, onto `out`:
// more than one where the compiler inlined calls, one library call in code
// with no line table, none in code that runs before its function counts as a
// call (kHiddenFile).
inline void calls_at(llvm::DWARFContext& dw, llvm::object::SectionedAddress at,
                     std::vector<Call>& out) {
  using namespace llvm;
  const DIInliningInfo info = dw.getInliningInfoForAddress(
      at, DILineInfoSpecifier(DILineInfoSpecifier::FileLineInfoKind::RawValue,
                              DINameKind::ShortName));
  if (info.getNumberOfFrames() == 0) {
    out.push_back({});
    return;
  }
  for (uint32_t i = 0; i < info.getNumberOfFrames(); ++i) {
    const DILineInfo& f = info.getFrame(i);
    if (f.FileName == kHiddenFile) continue;
    const std::string_view name = f.FunctionName;
    if (name.empty() || (name[0] != '.' && name[0] != '+')) {
      out.push_back({});
      continue;
    }
    out.push_back({false, path_of(f.FileName), std::string(name.substr(1)),
                   static_cast<int64_t>(f.Line), static_cast<int64_t>(f.Column),
                   name[0] == '+'});
  }
}

// Where the reader has a section of code: at an address no other byte of
// the object has. An object's own addresses don't do: every section of a
// relocatable ELF or COFF object starts at 0, and the DWARF reader finds a
// function by its address alone, so a second code section (a section per
// function, COMDAT) read as the first's functions. There the reader has each
// code section at its offset in the object. A Mach-O object's sections have
// addresses of their own, and its DWARF holds them as they are: LLVM applies
// none of its relocations.
inline uint64_t section_address(const llvm::object::ObjectFile& obj,
                                const llvm::object::SectionRef& sec) {
  if (obj.isMachO()) return sec.getAddress();
  auto data = llvm::expectedToOptional(sec.getContents());
  if (!data || data->empty()) return 0;
  return static_cast<uint64_t>(data->data() - obj.getData().data());
}

// The reader's view of an ELF or COFF object: its code sections where
// section_address has them; any other section, the DWARF's own included,
// where it is.
class CodeAtOffsets final : public llvm::LoadedObjectInfo {
 public:
  explicit CodeAtOffsets(const llvm::object::ObjectFile& obj) : obj_(obj) {}
  uint64_t getSectionLoadAddress(
      const llvm::object::SectionRef& sec) const override {
    return sec.isText() ? section_address(obj_, sec) : 0;  // 0: where it is
  }
  std::unique_ptr<llvm::LoadedObjectInfo> clone() const override {
    return std::make_unique<CodeAtOffsets>(*this);
  }

 private:
  const llvm::object::ObjectFile& obj_;
};

// An object's DWARF, read once, its code where section_address has it; and,
// for `culebra build`, which reads the program's object as the compiler wrote
// it, where its symbols are, in the same terms.
struct ObjectLines {
  std::unique_ptr<llvm::object::ObjectFile> obj;
  std::unique_ptr<CodeAtOffsets> at;
  std::unique_ptr<llvm::DWARFContext> dw;
  struct Sym {
    uint64_t addr, section, size;  // addr: where section_address has it
  };
  std::unordered_map<std::string, Sym> syms;  // by name, as the object spells it

  static std::unique_ptr<ObjectLines> read(llvm::MemoryBufferRef buf,
                                           bool with_symbols = false) {
    using namespace llvm;
    auto obj = expectedToOptional(object::ObjectFile::createObjectFile(buf));
    if (!obj) return nullptr;
    auto out = std::make_unique<ObjectLines>();
    out->obj = std::move(*obj);
    out->at = std::make_unique<CodeAtOffsets>(*out->obj);
    if (with_symbols)
      for (const auto& [sym, size] : object::computeSymbolSizes(*out->obj)) {
        auto name = expectedToOptional(sym.getName());
        auto addr = expectedToOptional(sym.getAddress());
        auto sec = expectedToOptional(sym.getSection());
        if (name && addr && sec && *sec != out->obj->section_end())
          out->syms.try_emplace(
              name->str(),
              Sym{*addr - (*sec)->getAddress() +
                      section_address(*out->obj, **sec),
                  (*sec)->getIndex(), size});
      }
    auto quiet = [](Error e) { consumeError(std::move(e)); };
    out->dw = DWARFContext::create(
        *out->obj, DWARFContext::ProcessDebugRelocations::Process,
        out->obj->isMachO() ? nullptr : out->at.get(), "", quiet, quiet);
    return out;
  }
};

// Does the object carry a line table? Only the lowering's objects with user
// code do.
inline bool has_line_table(llvm::MemoryBufferRef buf) {
  auto obj =
      llvm::expectedToOptional(llvm::object::ObjectFile::createObjectFile(buf));
  if (!obj) return false;
  for (const auto& sec : (*obj)->sections()) {
    auto name = llvm::expectedToOptional(sec.getName());
    if (name && name->contains("debug_line")) return true;
  }
  return false;
}

// One object the JIT linked: its bytes as compiled, and where each piece of
// its code was placed. Not thread-safe: its reader serializes the calls.
class LinkedObject {
 public:
  // [start, end) in memory holds the object's code from `address` on (where
  // section_address has it),
  // in section `section` (its index in the object).
  struct Placed {
    uint64_t start, end, address, section;
  };

  LinkedObject(std::unique_ptr<llvm::MemoryBuffer> buf,
               std::vector<Placed> placed)
      : buf_(std::move(buf)), placed_(std::move(placed)) {
    std::sort(placed_.begin(), placed_.end(),
              [](const Placed& a, const Placed& b) { return a.start < b.start; });
  }
  const std::vector<Placed>& placed() const { return placed_; }

  // The calls the instruction at `pc` runs in (trace_dwarf::calls_at); one
  // library call for an address outside the object's code.
  void calls_at(uint64_t pc, std::vector<Call>& out) {
    auto it = std::upper_bound(
        placed_.begin(), placed_.end(), pc,
        [](uint64_t p, const Placed& r) { return p < r.start; });
    if (it == placed_.begin() || pc >= (--it)->end) {
      out.push_back({});
      return;
    }
    if (!read_) {
      read_ = true;
      lines_ = ObjectLines::read(buf_->getMemBufferRef());
    }
    if (!lines_) {
      out.push_back({});
      return;
    }
    trace_dwarf::calls_at(*lines_->dw,
                          {it->address + (pc - it->start), it->section},
                          out);
  }

 private:
  std::unique_ptr<llvm::MemoryBuffer> buf_;
  std::vector<Placed> placed_;  // sorted by start, disjoint
  bool read_ = false;
  std::unique_ptr<ObjectLines> lines_;
};

// Who reads the objects the JIT places: told of each one once its code is in
// memory, and again before that memory goes.
struct Sink {
  virtual ~Sink() = default;
  virtual void placed(LinkedObject& code) = 0;
  virtual void removed(LinkedObject& code) = 0;
};

// JITLink's side. Before allocation a block's bytes are still the object's
// own, so where they lie in the object names the one section they came from
// and their address there; after fixup the block has its address in memory:
// the pair is all a return address needs. Neither names nor symbols take
// part: sections may share a name (COMDAT, `.text` with unique ids), and
// every block of code is kept, named by a symbol or not.
class LinkPlugin final : public llvm::orc::LinkGraphLinkingLayer::Plugin {
 public:
  explicit LinkPlugin(Sink& sink) : sink_(sink) {}

  void notifyMaterializing(llvm::orc::MaterializationResponsibility& mr,
                           llvm::jitlink::LinkGraph&,
                           llvm::jitlink::JITLinkContext&,
                           llvm::MemoryBufferRef obj) override {
    if (!has_line_table(obj)) return;
    auto parsed =
        llvm::expectedToOptional(llvm::object::ObjectFile::createObjectFile(obj));
    if (!parsed) return;
    Pending p;
    p.bytes = obj.getBuffer();
    for (const auto& sec : (*parsed)->sections()) {
      auto data = llvm::expectedToOptional(sec.getContents());
      if (!sec.isText() || !data || data->empty()) continue;
      p.code.push_back({static_cast<uint64_t>(data->data() - p.bytes.data()),
                        data->size(), section_address(**parsed, sec),
                        sec.getIndex()});
    }
    p.buf = llvm::MemoryBuffer::getMemBufferCopy(obj.getBuffer(),
                                                 obj.getBufferIdentifier());
    std::lock_guard lock(mu_);
    pending_[&mr] = std::move(p);
  }

  void modifyPassConfig(llvm::orc::MaterializationResponsibility& mr,
                        llvm::jitlink::LinkGraph&,
                        llvm::jitlink::PassConfiguration& config) override {
    config.PrePrunePasses.push_back(
        [this, &mr](llvm::jitlink::LinkGraph& g) -> llvm::Error {
          std::lock_guard lock(mu_);
          auto it = pending_.find(&mr);
          if (it == pending_.end()) return llvm::Error::success();
          auto& p = it->second;
          for (auto* b : g.blocks()) {
            if (!(static_cast<unsigned>(b->getSection().getMemProt()) &
                  static_cast<unsigned>(llvm::orc::MemProt::Exec)) ||
                b->isZeroFill())
              continue;
            if (auto o = p.origin_of(*b))
              p.origin[b] = *o;
            else
              p.untraceable = true;
          }
          return llvm::Error::success();
        });
    config.PostFixupPasses.push_back(
        [this, &mr](llvm::jitlink::LinkGraph& g) -> llvm::Error {
          std::lock_guard lock(mu_);
          auto it = pending_.find(&mr);
          if (it == pending_.end()) return llvm::Error::success();
          auto& p = it->second;
          for (auto* b : g.blocks()) {
            auto o = p.origin.find(b);
            if (o == p.origin.end() || b->getSize() == 0) continue;
            const uint64_t at = b->getAddress().getValue();
            p.placed.push_back(
                {at, at + b->getSize(), o->second.address, o->second.section});
          }
          return llvm::Error::success();
        });
  }

  llvm::Error notifyEmitted(
      llvm::orc::MaterializationResponsibility& mr) override {
    Pending p;
    {
      std::lock_guard lock(mu_);
      auto it = pending_.find(&mr);
      if (it == pending_.end()) return llvm::Error::success();
      p = std::move(it->second);
      pending_.erase(it);
    }
    // A block of code whose bytes are not those of one of the object's code
    // sections breaks what the mapping stands on: rather than read a wrong
    // line, the object's frames read as library code.
    assert(!p.untraceable && "a JIT block of code from outside its object");
    if (p.untraceable || p.placed.empty()) return llvm::Error::success();
    auto code = std::make_unique<LinkedObject>(std::move(p.buf),
                                               std::move(p.placed));
    return mr.withResourceKeyDo([&](llvm::orc::ResourceKey k) {
      sink_.placed(*code);
      std::lock_guard lock(mu_);
      live_[k].push_back(std::move(code));
    });
  }

  llvm::Error notifyFailed(
      llvm::orc::MaterializationResponsibility& mr) override {
    std::lock_guard lock(mu_);
    pending_.erase(&mr);
    return llvm::Error::success();
  }

  llvm::Error notifyRemovingResources(llvm::orc::JITDylib&,
                                      llvm::orc::ResourceKey k) override {
    std::vector<std::unique_ptr<LinkedObject>> gone;
    {
      std::lock_guard lock(mu_);
      auto it = live_.find(k);
      if (it == live_.end()) return llvm::Error::success();
      gone = std::move(it->second);
      live_.erase(it);
    }
    for (const auto& code : gone) sink_.removed(*code);
    return llvm::Error::success();
  }

  void notifyTransferringResources(llvm::orc::JITDylib&,
                                   llvm::orc::ResourceKey dst,
                                   llvm::orc::ResourceKey src) override {
    std::lock_guard lock(mu_);
    auto it = live_.find(src);
    if (it == live_.end()) return;
    auto& to = live_[dst];
    for (auto& code : it->second) to.push_back(std::move(code));
    live_.erase(src);
  }

 private:
  struct Origin {
    uint64_t address, section;
  };
  struct CodeSection {
    uint64_t offset, size;  // its bytes, in the object
    uint64_t address, index;
  };
  struct Pending {
    llvm::StringRef bytes;  // the object as the layer holds it while linking
    std::vector<CodeSection> code;
    std::unique_ptr<llvm::MemoryBuffer> buf;  // a copy, kept for reading
    std::unordered_map<const llvm::jitlink::Block*, Origin> origin;
    bool untraceable = false;
    std::vector<LinkedObject::Placed> placed;

    // Where in the object a block's bytes came from: the one code section
    // that holds them all, and where section_address has them.
    std::optional<Origin> origin_of(const llvm::jitlink::Block& b) const {
      const auto content = b.getContent();
      const auto at = reinterpret_cast<uintptr_t>(content.data());
      const auto lo = reinterpret_cast<uintptr_t>(bytes.data());
      if (at < lo || at + content.size() > lo + bytes.size())
        return std::nullopt;
      const uint64_t off = at - lo;
      for (const auto& c : code)
        if (off >= c.offset && off + content.size() <= c.offset + c.size)
          return Origin{c.address + (off - c.offset), c.index};
      return std::nullopt;
    }
  };
  Sink& sink_;
  std::mutex mu_;
  std::map<llvm::orc::MaterializationResponsibility*, Pending> pending_;
  std::map<llvm::orc::ResourceKey, std::vector<std::unique_ptr<LinkedObject>>>
      live_;
};

// RuntimeDyld's side (Windows): the layer's event listener sees each object
// with its sections where they were loaded, so each text section is one
// placed piece.
class LoadListener final : public llvm::JITEventListener {
 public:
  explicit LoadListener(Sink& sink) : sink_(sink) {}

  void notifyObjectLoaded(ObjectKey key, const llvm::object::ObjectFile& obj,
                          const llvm::RuntimeDyld::LoadedObjectInfo& info)
      override {
    if (!has_line_table(obj.getMemoryBufferRef())) return;
    std::vector<LinkedObject::Placed> placed;
    for (const auto& sec : obj.sections()) {
      if (!sec.isText() || sec.getSize() == 0) continue;
      const uint64_t at = info.getSectionLoadAddress(sec);
      if (at == 0) continue;
      placed.push_back(
          {at, at + sec.getSize(), section_address(obj, sec), sec.getIndex()});
    }
    if (placed.empty()) return;
    auto code = std::make_unique<LinkedObject>(
        llvm::MemoryBuffer::getMemBufferCopy(obj.getData()), std::move(placed));
    sink_.placed(*code);
    std::lock_guard lock(mu_);
    live_[key] = std::move(code);
  }

  void notifyFreeingObject(ObjectKey key) override {
    std::unique_ptr<LinkedObject> gone;
    {
      std::lock_guard lock(mu_);
      auto it = live_.find(key);
      if (it == live_.end()) return;
      gone = std::move(it->second);
      live_.erase(it);
    }
    sink_.removed(*gone);
  }

 private:
  Sink& sink_;
  std::mutex mu_;
  std::map<ObjectKey, std::unique_ptr<LinkedObject>> live_;
};

}  // namespace culebra::trace_dwarf
