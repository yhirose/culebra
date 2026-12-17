// An error's trace through JIT code (jit/trace_dwarf.h) on every object
// format the JIT emits, from any host: the format the host runs is not the
// one a trace may break on. Both regressions this guards were invisible on
// macOS, where Mach-O keeps what ELF and COFF drop:
//
// 1. Each function of user code has its subprogram and its line rows. A
//    line-tables-only unit wrote the subprogram of a function with no
//    inlined call on Mach-O alone, so every such frame on ELF and COFF read
//    as library code (trace_dwarf::compile_unit).
// 2. A return address maps to its function with no symbol's help. JITLink
//    prunes an ELF local function's symbol (its callers reach it through the
//    section) while keeping its code, so a mapping through symbols lost it.
//
// For each format, a module the way the lowering writes one (a top level, a
// local and a global function, one inlined) is compiled for the host's
// architecture, its line table read back, and the object linked for real
// (JITLink for Mach-O and ELF, RuntimeDyld for COFF, as the JIT does) but
// never run. Each function's calls are then read at the address the linker
// gave it, as an error's trace reads them.
//
// Checks are explicit rather than `assert`: every lane builds Release.

#include "jit/trace_dwarf.h"

#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/SectionMemoryManager.h>
#if __has_include(<llvm/ExecutionEngine/Orc/SelfExecutorProcessControl.h>)
#include <llvm/ExecutionEngine/Orc/SelfExecutorProcessControl.h>
#else
#include <llvm/ExecutionEngine/Orc/ExecutorProcessControl.h>
#endif
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <cstdio>
#include <map>

using namespace llvm;
namespace td = culebra::trace_dwarf;

static int failures = 0;
static void check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

// What the program says where, as `t.cul` would.
static constexpr unsigned kLocalLine = 3, kGlobalLine = 7, kInlinedLine = 11;
static constexpr unsigned kCallLocal = 20, kCallGlobal = 21, kCallInlined = 22;
static const char* kFile = "dir/t.cul";

// The module: `entry` (the top level) calls `local` (internal), `global`
// and `inlined` (inlined into it). No call leaves the object: nothing runs,
// and a far one is more than RuntimeDyld's COFF relocations reach.
static std::unique_ptr<Module> traced_module(LLVMContext& ctx,
                                             const TargetMachine& tm) {
  auto m = std::make_unique<Module>("t", ctx);
  m->setTargetTriple(tm.getTargetTriple());
  m->setDataLayout(tm.createDataLayout());
  DIBuilder di(*m);
  auto* hidden = di.createFile(td::file_name(td::kHiddenFile), "");
  auto* file = di.createFile(td::file_name(kFile), "");
  td::compile_unit(di, hidden);
  auto* sig = di.createSubroutineType(di.getOrCreateTypeArray({}));

  auto* i64 = Type::getInt64Ty(ctx);
  auto* fty = FunctionType::get(i64, {i64}, false);
  auto define = [&](const char* name, GlobalValue::LinkageTypes linkage,
                    const char* traced, unsigned line,
                    std::initializer_list<std::pair<Function*, unsigned>> calls) {
    auto* f = Function::Create(fty, linkage, name, *m);
    auto* sp = td::function(di, file, traced, false, sig);
    f->setSubprogram(sp);
    IRBuilder<> b(BasicBlock::Create(ctx, "entry", f));
    Value* x = f->getArg(0);
    for (auto [callee, at] : calls) {
      b.SetCurrentDebugLocation(DILocation::get(ctx, at, 1, sp));
      x = b.CreateCall(callee, {x});
    }
    b.SetCurrentDebugLocation(DILocation::get(ctx, line, 5, sp));
    b.CreateRet(b.CreateMul(x, b.getInt64(line * 2 + 1)));
    return f;
  };
  auto* local = define("local", GlobalValue::InternalLinkage, "local",
                       kLocalLine, {});
  auto* global = define("global", GlobalValue::ExternalLinkage, "global",
                        kGlobalLine, {});
  // Its line a call, which no folding merges into its caller's code.
  auto* inlined = define("inlined", GlobalValue::InternalLinkage, "inlined",
                         kInlinedLine + 1, {{global, kInlinedLine}});
  define("entry", GlobalValue::ExternalLinkage, "",
         30, {{local, kCallLocal}, {global, kCallGlobal}, {inlined, kCallInlined}});
  for (auto* u : SmallVector<User*>(inlined->users())) {
    InlineFunctionInfo info;
    check(InlineFunction(*cast<CallBase>(u), info).isSuccess(), "inline");
  }
  inlined->eraseFromParent();
  td::finish_module(di, *m);
  check(!verifyModule(*m, &errs()), "the module verifies");
  return m;
}

static SmallVector<char, 0> compile(Module& m, TargetMachine& tm) {
  SmallVector<char, 0> out;
  raw_svector_ostream os(out);
  legacy::PassManager pm;
  if (tm.addPassesToEmitFile(pm, os, nullptr, CodeGenFileType::ObjectFile)) {
    check(false, "the target emits objects");
    return out;
  }
  pm.run(m);
  return out;
}

// Memory for RuntimeDyld that registers no unwind tables: nothing linked
// here runs, and an x86-64 COFF object's tables (.pdata) handed to a Linux
// unwinder, as SectionMemoryManager does, are not the DWARF it reads and
// crash it. The JIT itself gives COFF its own (WinSEHMemoryManager).
struct NoUnwindTables final : SectionMemoryManager {
  void registerEHFrames(uint8_t*, uint64_t, size_t) override {}
  void deregisterEHFrames() override {}
};

// What a trace reads at a return address `pc`: the innermost call's function
// and line, then the next one's.
static std::string read_at(td::LinkedObject& code, uint64_t pc) {
  std::vector<td::Call> calls;
  code.calls_at(pc, calls);
  std::string out;
  for (const auto& c : calls)
    out += c.library ? std::string("<library> ")
                     : (c.function.empty() ? "<top>" : c.function) + "@" +
                           std::to_string(c.line) + " ";
  return out;
}

struct Capture final : td::Sink {
  std::vector<td::LinkedObject*> live;
  void placed(td::LinkedObject& code) override { live.push_back(&code); }
  void removed(td::LinkedObject& code) override { std::erase(live, &code); }
};

// The object's own address of each row a function's line table holds, by
// line, read with the object's symbols (the test's own map; the trace has
// none).
struct Rows {
  uint64_t section = 0;
  std::map<unsigned, uint64_t> by_line;  // the first row of each line
  bool found = false;
};
static Rows rows_of(td::ObjectLines& lines, const std::string& symbol) {
  Rows r;
  auto it = lines.syms.find(symbol);
  if (it == lines.syms.end()) return r;
  r.found = true;
  r.section = it->second.section;
  for (const auto& [addr, info] : lines.dw->getLineInfoForAddressRange(
           {it->second.addr, it->second.section}, it->second.size))
    r.by_line.try_emplace(info.Line, addr);
  return r;
}

// Where an object address landed in memory, by the pieces the linker
// reported placing.
static uint64_t placed_at(const td::LinkedObject& code, uint64_t section,
                          uint64_t address) {
  for (const auto& p : code.placed())
    if (p.section == section && address >= p.address &&
        address < p.address + (p.end - p.start))
      return p.start + (address - p.address);
  return 0;
}

// `sections`: a section per function (on ELF all named `.text`, as COMDAT
// and unique ids make them), which only their index tells apart. `link`: on the
// host's own architecture, which this process can link for.
static void run_format(const Triple& triple, bool sections, bool link) {
  const std::string name =
      triple.str() + (sections ? " (a section per function)" : "");
  std::string err;
  const Target* target = TargetRegistry::lookupTarget(triple, err);
  if (!target) {
    check(false, name + ": no target (" + err + ")");
    return;
  }
  TargetOptions options;
  options.FunctionSections = sections;
  options.UniqueSectionNames = !sections;
  std::unique_ptr<TargetMachine> tm(target->createTargetMachine(
      triple, "generic", "", options, Reloc::PIC_, std::nullopt,
      CodeGenOptLevel::Default));
  LLVMContext ctx;
  auto m = traced_module(ctx, *tm);
  auto object = compile(*m, *tm);
  MemoryBufferRef ref(StringRef(object.data(), object.size()), name);

  // 1. Every function of user code: its subprogram and its rows.
  auto lines = td::ObjectLines::read(ref, /*with_symbols=*/true);
  check(lines != nullptr, name + ": the object reads");
  if (!lines) return;
  if (sections && !triple.isOSBinFormatMachO()) {
    // What makes the case: code sections the object's own addresses don't
    // tell apart.
    std::map<uint64_t, int> at;
    int most = 0;
    for (const auto& sec : lines->obj->sections())
      if (sec.isText()) most = std::max(most, ++at[sec.getAddress()]);
    check(most >= 3, name + ": the functions' sections share an address");
  }
  const std::string prefix = triple.isOSBinFormatMachO() ? "_" : "";
  struct Expect {
    const char* symbol;
    const char* function;
    unsigned line;
  };
  const Expect expects[] = {{"local", "local", kLocalLine},
                            {"global", "global", kGlobalLine},
                            {"entry", "", kCallLocal}};
  std::map<std::string, Rows> rows;
  for (const auto& e : expects) {
    auto r = rows_of(*lines, prefix + e.symbol);
    check(r.found && !r.by_line.empty(),
          name + ": " + e.symbol + " has line rows");
    std::vector<td::Call> calls;
    if (r.by_line.count(e.line))
      td::calls_at(*lines->dw, {r.by_line[e.line], r.section}, calls);
    check(!calls.empty() && !calls[0].library && calls[0].function == e.function,
          name + ": the line table names " + e.symbol + "'s function");
    rows[e.symbol] = std::move(r);
  }

  if (!link) return;
  // 2. Linked as the JIT links this format, each function read at its
  // address in memory.
  auto epc = cantFail(orc::SelfExecutorProcessControl::Create());
  orc::ExecutionSession es(std::move(epc));
  auto& jd = es.createBareJITDylib("main");
  orc::MangleAndInterner mangle(es, tm->createDataLayout());
  Capture sink;
  std::unique_ptr<orc::ObjectLayer> layer;
  std::shared_ptr<td::LoadListener> listener;
  if (triple.isOSBinFormatCOFF()) {
    auto rt = std::make_unique<orc::RTDyldObjectLinkingLayer>(
        es, [](const MemoryBuffer&) {
          return std::make_unique<NoUnwindTables>();
        });
    listener = std::make_shared<td::LoadListener>(sink);
    rt->registerJITEventListener(*listener);
    layer = std::move(rt);
  } else {
    auto jl = std::make_unique<orc::ObjectLinkingLayer>(
        es, cantFail(jitlink::InProcessMemoryManager::Create()));
    jl->addPlugin(std::make_shared<td::LinkPlugin>(sink));
    layer = std::move(jl);
  }
  cantFail(layer->add(jd, MemoryBuffer::getMemBufferCopy(ref.getBuffer(), name)));
  auto entry = es.lookup({&jd}, mangle("entry"));
  auto global = es.lookup({&jd}, mangle("global"));
  check(entry && global, name + ": the object links");
  if (!entry || !global) {
    consumeError(entry.takeError());
    consumeError(global.takeError());
    cantFail(es.endSession());
    return;
  }
  check(sink.live.size() == 1, name + ": the linker reports the object");
  if (sink.live.size() == 1) {
    auto& code = *sink.live[0];
    // The mapping agrees with the linker where a symbol still says.
    check(placed_at(code, rows["entry"].section,
                    lines->syms.at(prefix + "entry").addr) ==
              entry->getAddress().getValue(),
          name + ": entry is where the linker put it");
    check(placed_at(code, rows["global"].section,
                    lines->syms.at(prefix + "global").addr) ==
              global->getAddress().getValue(),
          name + ": global is where the linker put it");
    // Each call, read at its address in memory, as a raise would.
    auto at = [&](const char* fn, unsigned line) {
      auto& r = rows[fn];
      return r.by_line.count(line) ? placed_at(code, r.section, r.by_line[line])
                                   : 0;
    };
    const std::string local = read_at(code, at("local", kLocalLine));
    check(local == "local@3 ", name + ": local reads as itself: " + local);
    const std::string global_s = read_at(code, at("global", kGlobalLine));
    check(global_s == "global@7 ", name + ": global reads as itself: " + global_s);
    const std::string top = read_at(code, at("entry", kCallLocal));
    check(top == "<top>@20 ", name + ": the top level reads as itself: " + top);
    const std::string inl = read_at(code, at("entry", kInlinedLine));
    check(inl == "inlined@11 <top>@22 ",
          name + ": the inlined call reads under its call: " + inl);
    check(read_at(code, 0) == "<library> ",
          name + ": an address outside the object is library code");
  }
  cantFail(es.endSession());
}

int main() {
  // Every backend the JIT has: all of them where `culebra build` links them
  // all, the host's alone elsewhere (ensure_all_targets_init).
#ifdef CULEBRA_LLVM_ALL_TARGETS
  InitializeAllTargetInfos();
  InitializeAllTargets();
  InitializeAllTargetMCs();
  InitializeAllAsmPrinters();
#else
  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
#endif
  // Each architecture the JIT runs on, in each format it emits: the code it
  // links on macOS, Linux and Windows. The line table is checked wherever a
  // backend is here; linking and reading, on the host's own architecture.
  const Triple::ArchType host = Triple(sys::getProcessTriple()).getArch();
  for (const Triple::ArchType arch : {Triple::aarch64, Triple::x86_64}) {
    const std::string a = Triple::getArchTypeName(arch).str();
    std::string err;
    if (!TargetRegistry::lookupTarget(Triple(a + "-unknown-linux-gnu"), err))
      continue;
    for (const char* os :
         {"apple-macosx11.0.0", "unknown-linux-gnu", "w64-windows-gnu"})
      for (bool sections : {false, true})
        run_format(Triple(a + "-" + os), sections, arch == host);
  }
  if (failures) {
    std::fprintf(stderr, "jit_trace_dwarf_test: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("jit_trace_dwarf_test OK\n");
  return 0;
}
