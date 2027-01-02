#pragma once

// The bytecode's second consumer: LLVM IR. `--jit` and `culebra build` (AOT)
// compile the very chunks vm.h's executor would have run, so this is the one
// part of the VM that needs LLVM — and the only reason the compiled lanes
// still split on CULEBRA_JIT_ENABLED (docs/internals/vm.md §9).

#ifdef CULEBRA_JIT_ENABLED

#include <base/read_rest.h>
#include <jit/jit.h>
#include <aot/scan.h>  // aot_collect_names — which namespaces to link
#include <jit/baked_address.h>  // the object file's no-live-address rule
#include <stdlib/preamble.h>    // resolve_baked_preamble — which not to lower
#include <stdlib/vfs.h>         // AssetEntry — the baked assets' table rows
#include <vm/vm.h>
#include <llvm/IR/ValueMap.h>  // BlockStats (CULEBRA_JIT_BLOCK_STATS)
#include <llvm/IR/DIBuilder.h>  // TraceDebugInfo

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace culebra::vm {

// Bytecode -> LLVM IR, reusing the JIT object as the codegen context and the
// existing exec() scaffold (ORC, isolate-join and teardown-collect guards,
// uncaught-error conversion). This is the Phase 3 shape: jit.h consuming
// bytecode instead of the AST. Where the executor above calls a runtime
// helper, the lowering calls the JIT's own emitter for the same construct
// (emit_arith_step, emit_comparison_i1, value_to_bool) — one dispatch
// definition, two consumers.

struct Lowering {
  // One chunk's parameter metadata, as globals of the module being built —
  // JIT::emit_param_meta_global, fed from the chunk instead of from
  // a function literal's AST. Called from the MakeClosure site that first
  // needs it and cached by the caller: the globals are constant and the
  // registration idempotent, so every site naming a chunk registers the same
  // one. It has to be a site rather than a prepass because
  // IRBuilder::CreateGlobalString takes the module from the insertion block,
  // which only a chunk being lowered has.
  static llvm::Constant* param_meta_global(JIT& j, const Chunk& c,
                                           llvm::Function* fn) {
    std::vector<bool> has_default, muts;
    for (size_t k = 0; k < c.param_names.size(); k++) {
      has_default.push_back(k < c.param_has_default.size() &&
                            c.param_has_default[k] != 0);
      muts.push_back(k < c.param_mut.size() && c.param_mut[k] != 0);
    }
    auto idx = [](int32_t v) {
      return v >= 0 ? std::optional<size_t>(static_cast<size_t>(v))
                    : std::nullopt;
    };
    return j.emit_param_meta_global(
        fn, c.param_names, has_default, idx(c.kwargs_rest_idx),
        idx(c.first_kw_only_idx), c.multifn_name, c.return_type, muts,
        c.param_types, c.param_declared_types, c.cb_min, c.cb_max,
        c.mut_capture_names);
  }

  // The JitFn ABI signature (rt_value.inc.h), spelled once for both the chunk
  // function creation and the indirect call site.
  static llvm::FunctionType* jit_fn_type(llvm::IRBuilder<>& b,
                                         llvm::Type* ptrTy) {
    return llvm::FunctionType::get(
        b.getVoidTy(),
        {ptrTy, ptrTy, b.getInt8Ty(), b.getInt64Ty(), b.getInt64Ty(), ptrTy},
        false);
  }

  // `fast_codegen` is `--jit-faststart`, which skips the IR pipeline and takes
  // the backend's fast paths. The module carries one fixed name whatever the
  // program: its text is what the object cache's keys are made of.
  static void run_program(const VmProgram& p, bool emit_llvm, int opt_level,
                          bool fast_codegen = false,
                          std::span<const BakedPreamble* const> baked = {}) {
    using namespace llvm;
    JIT::ensure_native_target_init();
    auto ctx = std::make_unique<LLVMContext>();
    auto mod = std::make_unique<Module>("culebra", *ctx);
    JIT::apply_target(*mod, Triple(sys::getDefaultTargetTriple()));
    IRBuilder<> builder(*ctx);
    JIT jit(ctx.get(), mod.get(), builder);
    auto phase_t = std::chrono::steady_clock::now();
    auto* mainFn =
        lower_program(jit, p, opt_level > 0, "__culebra_main", baked);
    JIT::time_phase("lower", phase_t);
    // The object cache's two keys (JIT::FileObjectCache), in the order they
    // can answer: the source key before the IR pipeline, which a hit skips
    // along with the backend, and the object key after it, which skips the
    // backend alone. --emit-llvm prints the pipeline's output and asks neither.
    // The snapshots of the functions past the cut come from the run whose
    // objects are linked: a source-key hit reads that run's.
    std::vector<std::unique_ptr<MemoryBuffer>> objects;
    std::string source_key;
    if (!emit_llvm && JIT::object_cache()) {
      SmallVector<char, 0> bitcode;
      // The module alone: WriteBitcodeToFile would add a linker's symbol table.
      BitcodeWriter writer(bitcode);
      writer.writeModule(*mod);
      writer.writeStrtab();
      source_key = JIT::source_key_for({bitcode.data(), bitcode.size()},
                                       opt_level, fast_codegen);
      objects = JIT::cached_objects(source_key);
      JIT::time_phase("key", phase_t);
    }
    std::vector<JIT::Reoptimizable> reoptimizable;
    if (!objects.empty()) {
      reoptimizable = JIT::cached_snapshots(source_key);
      JIT::time_phase("cached", phase_t);
    } else {
      std::optional<JIT::Parts> parts;
      if (opt_level > 0) {
        JIT::cut_big_top_level(*mainFn);
        // Here alone: the baked preamble and `culebra build` pay their
        // compile once, at build, and run many times.
        reoptimizable = JIT::cut_big_functions(*mod, opt_level);
        JIT::time_phase("cut", phase_t);
        // A large program, or one whose top level compiles_fast, is compiled in
        // parts, each optimized on its own.
        if (!emit_llvm)
          parts = JIT::split_into_parts(*mod, JIT::part_count(*mod),
                                        JIT::ObjectLink::loaded,
                                        mainFn->getName());
      }
      if (parts) {
        mod.reset();
        ctx.reset();
        JIT::time_phase("split", phase_t);
        objects = JIT::compile_parts(*parts, opt_level, source_key,
                                     reoptimizable, phase_t);
      } else {
        if (opt_level > 0) JIT::optimize_module(*mod, opt_level);
        JIT::time_phase("optimize", phase_t);
        if (!emit_llvm) {
          auto object = JIT::keyed_object(*mod, source_key, fast_codegen);
          JIT::keep_snapshots(mod->getModuleIdentifier(), reoptimizable);
          if (object) {
            objects.push_back(std::move(object));
            JIT::time_phase("cached", phase_t);
          }
        }
      }
    }
    if (emit_llvm) {
      mod->print(outs(), nullptr);
    } else {
      JIT::exec(std::move(ctx), std::move(mod), fast_codegen,
                std::move(objects), std::move(reoptimizable));
    }
  }

  // The one address a lowering can reach is the compiling process's own: a
  // string constant's bytes live in the chunk's `str_arena`, and everything
  // else a value points at (a Shape, a heap object) exists only once the
  // built binary runs, which is why those are resolved lazily instead. So the
  // program's own string constants are the whole set an object file must not
  // carry — a string constant is re-emitted as module .rodata
  // (JIT::emit_str_literal) and referenced from there instead.
  //
  // The rule and its walk are in jit/baked_address.h; this is where a program
  // says which addresses it holds. `found` reports the offending value.
  static bool bakes_a_compile_time_address(const VmProgram& p,
                                           const llvm::Module& mod,
                                           uint64_t& found) {
    std::unordered_set<uint64_t> live;
    for (const auto& c : p.chunks)
      for (const auto& k : c.consts)
        if (k.tag == TAG_STRING) live.insert(static_cast<uint64_t>(k.data));
    return module_bakes_address(mod, live, found);
  }

  // Write `mod` to `out_path` as an object file. The tail both object
  // emitters share; `who` names the failing command in a diagnostic.
  static int emit_object_file(const VmProgram& p, llvm::TargetMachine& tm,
                              llvm::Module& mod, const std::string& out_path,
                              const char* who) {
    using namespace llvm;
    uint64_t addr = 0;
    if (bakes_a_compile_time_address(p, mod, addr)) {
      std::fprintf(stderr,
                   "%s: internal error: this process's own address %#llx "
                   "reached the object file — a string constant has to be "
                   "re-emitted into the module (JIT::emit_str_literal)\n",
                   who, static_cast<unsigned long long>(addr));
      return 1;
    }
    return write_object_file(tm, mod, out_path, who);
  }

  // Codegen `mod` into an object file at `out_path`: the tail of every object
  // `culebra build` writes.
  static int write_object_file(llvm::TargetMachine& tm, llvm::Module& mod,
                               const std::string& out_path, const char* who) {
    using namespace llvm;
    std::error_code EC;
    raw_fd_ostream OS(out_path, EC, sys::fs::OF_None);
    if (EC) {
      std::fprintf(stderr, "%s: cannot open %s: %s\n", who, out_path.c_str(),
                   EC.message().c_str());
      return 1;
    }
    legacy::PassManager pm;
    if (tm.addPassesToEmitFile(pm, OS, nullptr, CodeGenFileType::ObjectFile)) {
      std::fprintf(stderr, "%s: target does not support object emission\n",
                   who);
      return 1;
    }
    pm.run(mod);
    OS.flush();
    // A full disk (a large asset object in a small /tmp) is an error to
    // report, not one for the stream to abort the process on as it closes.
    if (OS.has_error()) {
      std::fprintf(stderr, "%s: cannot write %s: %s\n", who, out_path.c_str(),
                   OS.error().message().c_str());
      OS.clear_error();
      return 1;
    }
    return 0;
  }

  // The functions the optimizer left in object `n` of the program, each by its
  // address in the binary, in the array TraceTable::addrs names, and by its
  // name in the object, which are returned. Taken after the pipeline, which an
  // address taken would hold back from a function.
  static std::vector<std::string> emit_trace_fns(llvm::Module& mod, size_t n) {
    using namespace llvm;
    auto* ptrTy = PointerType::get(mod.getContext(), 0);
    std::vector<Constant*> fns;
    std::vector<std::string> names;
    const char prefix = mod.getDataLayout().getGlobalPrefix();
    for (Function& f : mod) {
      if (f.isDeclaration()) continue;
      fns.push_back(&f);
      names.push_back((prefix ? std::string(1, prefix) : std::string()) +
                      f.getName().str());
    }
    fns.push_back(ConstantPointerNull::get(ptrTy));
    auto* arrTy = ArrayType::get(ptrTy, fns.size());
    auto* g = new GlobalVariable(mod, arrTy, true, GlobalValue::ExternalLinkage,
                                 ConstantArray::get(arrTy, fns),
                                 trace_fns_name(n));
    g->setVisibility(GlobalValue::HiddenVisibility);
    return names;
  }
  static std::string trace_fns_name(size_t n) {
    return std::format("__culebra_trace_fns.{}", n);
  }

  // Optimizes the parts of a program side by side and writes each to its path.
  // Free the module they were split from first (JIT::optimize_parts). `traced`,
  // when given, receives each object as the trace's table reads it.
  static int emit_part_objects(
      const VmProgram& p, const JIT::Parts& parts, int opt_level, bool pic,
      const std::vector<std::string>& out_paths, const char* who,
      std::vector<trace_dwarf::ProgramObject>* traced = nullptr) {
    if (traced) traced->resize(parts.count);
    auto error = JIT::optimize_parts(
        parts, opt_level, [&](size_t i, llvm::Module& part) -> std::string {
          if (traced) (*traced)[i] = {out_paths[i], emit_trace_fns(part, i)};
          std::string e;
          auto tm = JIT::apply_target(part, part.getTargetTriple(), &e, pic,
                                      parts.fast(i)
                                          ? llvm::CodeGenOptLevel::None
                                          : llvm::CodeGenOptLevel::Default);
          if (!tm) return e;
          if (emit_object_file(p, *tm, part, out_paths[i], who) != 0)
            return "cannot write " + out_paths[i];
          return {};
        });
    if (error.empty()) return 0;
    std::fprintf(stderr, "%s: %s\n", who, error.c_str());
    return 1;
  }

  // A stdlib preamble module as an object of its own (culebra_preamble_cc):
  // the lowering of its program with the top level under `entry` — one name
  // per module, so every module's object links into one binary — and no C
  // main or namespace list. Position-independent, since the driver links it
  // too. Symmetry is by construction: the same Compiler and lowering the
  // spliced source would go through at start-up. More than one path compiles
  // the module in that many parts side by side (JIT::split_into_parts), an
  // object each, all linked into the image that carries the module.
  static int build_preamble_object(const VmProgram& p,
                                   const std::vector<std::string>& out_paths,
                                   int opt_level, const std::string& entry) {
    using namespace llvm;
    static constexpr const char* kWho = "culebra build-preamble";
    JIT::ensure_native_target_init();
    const Triple triple(sys::getDefaultTargetTriple());
    auto ctx = std::make_unique<LLVMContext>();
    auto mod = std::make_unique<Module>(entry, *ctx);
    std::string err;
    auto tm = JIT::apply_target(*mod, triple, &err, /*pic=*/true);
    if (!tm) {
      std::fprintf(stderr, "%s: %s\n", kWho, err.c_str());
      return 1;
    }
    IRBuilder<> builder(*ctx);
    JIT jit(ctx.get(), mod.get(), builder);
    lower_program(jit, p, opt_level > 0, entry.c_str());
    if (out_paths.size() == 1) {
      if (opt_level > 0) JIT::optimize_module(*mod, opt_level);
      return emit_object_file(p, *tm, *mod, out_paths[0], kWho);
    }
    auto parts = JIT::split_into_parts(*mod, out_paths.size(),
                                       JIT::ObjectLink::linked, entry);
    if (!parts || parts->count != out_paths.size()) {
      std::fprintf(stderr, "%s: %s splits into %zu parts at most, not %zu\n",
                   kWho, entry.c_str(), parts ? parts->count : size_t{1},
                   out_paths.size());
      return 1;
    }
    mod.reset();
    ctx.reset();
    return emit_part_objects(p, *parts, opt_level, /*pic=*/true, out_paths,
                             kWho);
  }

  // AOT: the same lowering, to a TargetMachine object file instead of ORC,
  // plus the C `int main(int, char**)` that hands `__culebra_main` to
  // `culebra_aot_bootstrap` (libculebra_rt.a), and the stdlib namespace list
  // the archive's ns_groups() reads, from `names` (aot_collect_names). The
  // `baked` entries are plain calls in __culebra_main (lower_program), so
  // each is an undefined symbol the link resolves from the archive — one
  // member per named module, none for the rest. An empty `target_triple`
  // means the host. Returns 0 on success.
  // JIT::build_object's tail, over bytecode. `trace_path`, when given, is
  // where the table an error's trace reads the program by goes: an object of
  // its own (build_trace_object), linked beside the program's. Without it the
  // object has no line table and the binary's errors name no calls.
  // `objects`, when given, lets a large program, or one whose top level
  // compiles_fast, be written as several objects (JIT::split_into_parts) and
  // receives the path of each: `out_path`, then `<out_path>.<n>.o`.
  // --emit-llvm prints one whole module.
  static int build_object(const VmProgram& p, const std::string& out_path,
                          int opt_level, bool emit_llvm,
                          const std::string& target_triple,
                          const AotNames& names,
                          std::span<const BakedPreamble* const> baked = {},
                          const std::string& trace_path = {},
                          std::vector<std::string>* objects = nullptr) {
    using namespace llvm;
    if (objects) *objects = {out_path};
    if (target_triple.empty()) {
      JIT::ensure_native_target_init();
    } else {
      JIT::ensure_all_targets_init();
    }
    auto ctx = std::make_unique<LLVMContext>();
    auto mod = std::make_unique<Module>("culebra", *ctx);
    std::string err;
    auto tm = JIT::apply_target(
        *mod,
        Triple(target_triple.empty() ? sys::getDefaultTargetTriple()
                                     : target_triple),
        &err);
    if (!tm) {
      std::fprintf(stderr, "culebra build: %s\n", err.c_str());
      return 1;
    }

    IRBuilder<> builder(*ctx);
    JIT jit(ctx.get(), mod.get(), builder);
    auto* mainFn = lower_program(jit, p, opt_level > 0, "__culebra_main", baked,
                                 /*trace_lines=*/!trace_path.empty());
    if (opt_level > 0) JIT::cut_big_top_level(*mainFn);

    auto i32 = builder.getInt32Ty();
    auto ptrTy = PointerType::get(*ctx, 0);
    auto bootstrapFn = Function::Create(
        FunctionType::get(i32, {i32, ptrTy, ptrTy}, false),
        GlobalValue::ExternalLinkage, "culebra_aot_bootstrap", mod.get());
    auto cMain = Function::Create(
        FunctionType::get(i32, {i32, ptrTy}, false),
        GlobalValue::ExternalLinkage, "main", mod.get());
    builder.SetInsertPoint(BasicBlock::Create(*ctx, "entry", cMain));
    auto argIt = cMain->arg_begin();
    llvm::Value* argcArg = &*argIt++;
    llvm::Value* argvArg = &*argIt;
    builder.CreateRet(
        builder.CreateCall(bootstrapFn, {argcArg, argvArg, mainFn}));
    verifyFunction(*cMain);

    // An index the archive reads back: `name[]` holding `elems` and
    // `name_count` (it declares both, bindings.h).
    auto emit_index = [&](const char* name, const char* count, Type* elemTy,
                          const std::vector<Constant*>& elems) {
      auto arrTy = ArrayType::get(elemTy, elems.size());
      new GlobalVariable(*mod, arrTy, true, GlobalValue::ExternalLinkage,
                         ConstantArray::get(arrTy, elems), name);
      auto i64 = builder.getInt64Ty();
      new GlobalVariable(*mod, i64, true, GlobalValue::ExternalLinkage,
                         ConstantInt::get(i64, elems.size()), count);
    };
    // culebra_aot_ns_groups: one NsGroupRef {ns, group} per stdlib namespace.
    // A named namespace's group is an external reference — the one thing that
    // keeps its rows, signatures and adapters through the link's
    // dead-stripping — and an unnamed one's is null, which the archive
    // reports as a scan miss if the program reaches it anyway.
    {
      static_assert(sizeof(NsGroupRef) == 2 * sizeof(void*));
      auto refTy = StructType::get(*ctx, {ptrTy, ptrTy});
      std::vector<Constant*> refs;
      for (const auto& g : kNsGroups) {
        Constant* group = ConstantPointerNull::get(ptrTy);
        if (aot_named(names, g.ns)) {
          group = mod->getOrInsertGlobal(ns_group_symbol(g.ns),
                                         builder.getInt8Ty());
        }
        refs.push_back(ConstantStruct::get(
            refTy, {builder.CreateGlobalString(g.ns, ".ns"), group}));
      }
      emit_index("culebra_aot_ns_groups", "culebra_aot_ns_group_count", refTy,
                 refs);
    }
    // culebra_aot_builtin_fns: the bare builtins the program names, each an
    // external reference to its row (builtin_fn_symbol), the one thing that
    // keeps that row and its adapter through the link.
    {
      std::vector<Constant*> rows;
      for (const auto* m : kBuiltinFns)
        if (aot_named(names, m->name))
          rows.push_back(mod->getOrInsertGlobal(builtin_fn_symbol(m->name),
                                                builder.getInt8Ty()));
      emit_index("culebra_aot_builtin_fns", "culebra_aot_builtin_fn_count",
                 ptrTy, rows);
    }

    const bool trace = !trace_path.empty();
    std::vector<trace_dwarf::ProgramObject> traced;
    if (objects && !emit_llvm) {
      if (auto parts = JIT::split_into_parts(*mod, JIT::part_count(*mod),
                                             JIT::ObjectLink::linked,
                                             mainFn->getName())) {
        for (size_t i = 1; i < parts->count; ++i)
          objects->push_back(std::format("{}.{}.o", out_path, i));
        mod.reset();
        ctx.reset();
        if (int rc = emit_part_objects(p, *parts, opt_level, /*pic=*/false,
                                       *objects, "culebra build",
                                       trace ? &traced : nullptr))
          return rc;
        return trace ? build_trace_object(traced, target_triple, trace_path) : 0;
      }
    }

    if (opt_level > 0) JIT::optimize_module(*mod, opt_level);
    if (trace) traced = {{out_path, emit_trace_fns(*mod, 0)}};
    if (emit_llvm) mod->print(outs(), nullptr);

    if (int rc = emit_object_file(p, *tm, *mod, out_path, "culebra build"))
      return rc;
    return trace ? build_trace_object(traced, target_triple, trace_path) : 0;
  }

  // AOT: the table an error's trace reads the program by (TraceTable), as an
  // object of its own, read off the program's objects once they are written
  // (trace_dwarf::trace_table): a binary keeps no line table to read at run
  // time. A constructor hands it to culebra_runtime_register_trace_table
  // before main, as build_assets_object's does its tables.
  static int build_trace_object(
      const std::vector<trace_dwarf::ProgramObject>& program,
      const std::string& target_triple, const std::string& out_path) {
    using namespace llvm;
    static constexpr const char* kWho = "culebra build";
    trace_dwarf::TraceTableData data;
    if (auto bad = trace_dwarf::trace_table(program, data); !bad.empty()) {
      std::fprintf(stderr, "%s: cannot read the line table of %s\n", kWho,
                   bad.c_str());
      return 1;
    }
    LLVMContext ctx;
    Module mod("culebra.trace", ctx);
    std::string err;
    auto tm = JIT::apply_target(
        mod,
        Triple(target_triple.empty() ? sys::getDefaultTargetTriple()
                                     : target_triple),
        &err);
    if (!tm) {
      std::fprintf(stderr, "%s: %s\n", kWho, err.c_str());
      return 1;
    }
    tm->Options.UseInitArray = true;  // as build_assets_object's
    auto* ptrTy = PointerType::get(ctx, 0);
    auto constant = [&](Constant* init, const char* name) {
      return new GlobalVariable(mod, init->getType(), true,
                                GlobalValue::PrivateLinkage, init, name);
    };
    // An array of one of TraceTable's records, each all uint32_t.
    auto words = [&]<class T>(const std::vector<T>& v, const char* name) {
      std::vector<uint32_t> w(v.size() * (sizeof(T) / sizeof(uint32_t)));
      std::memcpy(w.data(), v.data(), w.size() * sizeof(uint32_t));
      return constant(ConstantDataArray::get(ctx, ArrayRef<uint32_t>(w)), name);
    };
    auto bytes = [&](StringRef v, const char* name) {
      return constant(ConstantDataArray::getRaw(v, v.size(), Type::getInt8Ty(ctx)),
                      name);
    };
    auto* i32Ty = Type::getInt32Ty(ctx);
    std::vector<Constant*> addrs;
    for (size_t n = 0; n < program.size(); ++n)
      addrs.push_back(mod.getOrInsertGlobal(trace_fns_name(n), ptrTy));
    // TraceTable's fields, in its order.
    static_assert(sizeof(TraceTable) == 7 * sizeof(void*) + 2 * sizeof(uint32_t));
    auto* table = constant(
        ConstantStruct::getAnon(
            ctx,
            {constant(ConstantArray::get(ArrayType::get(ptrTy, addrs.size()),
                                         addrs),
                      ".trace.addrs"),
             words(data.fns, ".trace.fns"), words(data.blocks, ".trace.blocks"),
             bytes(StringRef(data.rows.data(), data.rows.size()), ".trace.rows"),
             words(data.calls, ".trace.calls"), words(data.names, ".trace.names"),
             bytes(data.strings, ".trace.strings"),
             ConstantInt::get(i32Ty, data.fns.size() - 1),
             ConstantInt::get(i32Ty, data.names.size())}),
        ".trace.table");
    auto* registerFn = Function::Create(
        FunctionType::get(Type::getVoidTy(ctx), {ptrTy}, false),
        GlobalValue::ExternalLinkage, "culebra_runtime_register_trace_table",
        mod);
    auto* ctor = Function::Create(
        FunctionType::get(Type::getVoidTy(ctx), false),
        GlobalValue::InternalLinkage, "culebra.trace.register", mod);
    IRBuilder<> b(BasicBlock::Create(ctx, "entry", ctor));
    b.CreateCall(registerFn, {table});
    b.CreateRetVoid();
    verifyFunction(*ctor);
    appendToGlobalCtors(mod, ctor, 65535);
    return write_object_file(*tm, mod, out_path, kWho);
  }

  // One directory a program bakes in: the name `Dir.embedded` is passed (as
  // the entry script sees it) and its files, each by its path under the
  // directory and its path on disk.
  struct AssetDir {
    std::string name;
    std::vector<std::pair<std::string, std::filesystem::path>> files;
  };

  // AOT: the baked assets as an object of their own, for the program's target
  // (an empty `target_triple` is the host). Each file's bytes are a constant
  // with a NUL after them, each directory a table laid out as AssetEntry and
  // sorted by path (EmbeddedDir looks it up by halves), and a constructor hands
  // every table to culebra_runtime_register_asset_table before main. LLVM
  // writes it as it writes the program, so a build needs no C++ compiler or
  // culebra headers for its assets, and a cross build gets the target's object.
  // Files of the same bytes share one constant. The bytes are held twice while
  // the object is written (the constants, and the object's sections), so the
  // build's memory is some twice the assets'.
  static int build_assets_object(std::vector<AssetDir> dirs,
                                 const std::string& out_path,
                                 const std::string& target_triple) {
    using namespace llvm;
    static constexpr const char* kWho = "culebra build";
    if (target_triple.empty()) {
      JIT::ensure_native_target_init();
    } else {
      JIT::ensure_all_targets_init();
    }
    LLVMContext ctx;
    Module mod("culebra.assets", ctx);
    std::string err;
    auto tm = JIT::apply_target(
        mod,
        Triple(target_triple.empty() ? sys::getDefaultTargetTriple()
                                     : target_triple),
        &err);
    if (!tm) {
      std::fprintf(stderr, "%s: %s\n", kWho, err.c_str());
      return 1;
    }
    // The constructor in .init_array on ELF, not in .ctors, which LLVM's own
    // default is and which ld.lld does not run (GNU ld moves it over).
    tm->Options.UseInitArray = true;
    auto* i8 = Type::getInt8Ty(ctx);
    auto* ptrTy = PointerType::get(ctx, 0);
    auto* sizeTy = mod.getDataLayout().getIntPtrType(ctx);
    static_assert(sizeof(AssetEntry) == 3 * sizeof(void*));
    auto* entryTy = StructType::get(ctx, {ptrTy, ptrTy, sizeTy});
    // Not unnamed_addr: a NUL-ended text file would go to a section the linker
    // merges strings in, a search over every byte of every asset.
    auto bytes_global = [&](Constant* init, const char* name) {
      auto* g = new GlobalVariable(mod, init->getType(), true,
                                   GlobalValue::PrivateLinkage, init, name);
      g->setAlignment(Align(1));
      return g;
    };
    std::unordered_map<Constant*, GlobalVariable*> shared;  // same bytes
    std::vector<std::pair<Constant*, size_t>> tables;  // table, count
    std::vector<Constant*> names;
    for (auto& dir : dirs) {
      std::sort(dir.files.begin(), dir.files.end());
      std::vector<Constant*> rows;
      std::uintmax_t total = 0;
      for (const auto& [rel, path] : dir.files) {
        std::ifstream f(path, std::ios::binary);
        const char* why = f ? nullptr : "open failed";
        std::string bytes;
        if (!why) {
          if (!read_rest(f, bytes)) why = "read failed";
        }
        if (why) {
          std::fprintf(stderr,
                       "%s: Dir.embedded(\"%s\"): can't read '%s': %s\n", kWho,
                       dir.name.c_str(), path.string().c_str(), why);
          return 1;
        }
        const size_t len = bytes.size();
        total += len;
        bytes.push_back('\0');
        auto* init = ConstantDataArray::getRaw(bytes, bytes.size(), i8);
        bytes = std::string();
        auto [it, fresh] = shared.try_emplace(init, nullptr);
        if (fresh) {
        // Large data (x86-64 ELF's .lrodata, past .data and .bss; other
        // targets ignore it): a gigabyte of assets would otherwise lie
        // between the program's code and its data, beyond the 2 GB a
        // small-code-model reference reaches.
        it->second = bytes_global(init, ".asset");
        it->second->setCodeModel(CodeModel::Large);
      }
        rows.push_back(ConstantStruct::get(
            entryTy,
            {bytes_global(ConstantDataArray::getString(ctx, rel), ".asset.path"),
             it->second, ConstantInt::get(sizeTy, len)}));
      }
      auto* tableTy = ArrayType::get(entryTy, rows.size());
      tables.emplace_back(
          new GlobalVariable(mod, tableTy, true, GlobalValue::PrivateLinkage,
                             ConstantArray::get(tableTy, rows), ".asset.table"),
          rows.size());
      names.push_back(
          bytes_global(ConstantDataArray::getString(ctx, dir.name), ".asset.dir"));
      std::fprintf(stderr, "%s: embedded %zu file(s) (%ju bytes) from '%s'\n",
                   kWho, rows.size(), total, dir.name.c_str());
    }
    auto* registerFn = Function::Create(
        FunctionType::get(Type::getVoidTy(ctx), {ptrTy, ptrTy, sizeTy}, false),
        GlobalValue::ExternalLinkage, "culebra_runtime_register_asset_table",
        mod);
    auto* ctor = Function::Create(
        FunctionType::get(Type::getVoidTy(ctx), false),
        GlobalValue::InternalLinkage, "culebra.assets.register", mod);
    IRBuilder<> b(BasicBlock::Create(ctx, "entry", ctor));
    for (size_t i = 0; i < tables.size(); i++)
      b.CreateCall(registerFn, {names[i], tables[i].first,
                                ConstantInt::get(sizeTy, tables[i].second)});
    b.CreateRetVoid();
    verifyFunction(*ctor);
    appendToGlobalCtors(mod, ctor, 65535);
    return write_object_file(*tm, mod, out_path, kWho);
  }

  // The line table an error's trace reads compiled code by, through each
  // return address on the machine stack (trace_dwarf, jit/jit.h): what the
  // executor reads off its frames' pcs (Exec::trace_runs), kept by the
  // compiler instead of by the code. A chunk of user code is a function with
  // a DISubprogram (trace_dwarf::function_name), each of its instructions at
  // its position (chunk_pos_at), in the scope trace_scope_step gives it: the
  // function itself where its frame is counted, its module's file for a top
  // level, and trace_dwarf::kHiddenFile where it runs in no frame of the
  // trace. Inlining keeps a callee's scope under the call's location, which
  // is how a call the optimizer folded away still shows. Library code has no
  // subprogram, so no line table, and no module without user code gets a
  // compile unit. Costs the compile; the code it describes is the same.
  class TraceDebugInfo {
   public:
    // `on`: false writes no line table (an object whose trace no one reads).
    TraceDebugInfo(JIT& j, const VmProgram& p, bool on)
        : j_(j), p_(p), on_(on) {}

    // Lowering chunk `i` into `fn` starts here.
    void begin(llvm::Function* fn, size_t i) {
      using namespace llvm;
      const Chunk& c = p_.chunks[i];
      scopes_.clear();
      own_ = nullptr;
      bool traced = on_ && !c.trace_file.empty();
      if (on_ && i == 0)
        traced = std::ranges::any_of(c.code, [](const Insn& in) {
          return in.op == Op::ModuleEnter && in.a >= 0;
        });
      if (!traced) {
        j_.builder_.SetCurrentDebugLocation(DebugLoc());
        return;
      }
      if (!di_) {
        di_ = std::make_unique<DIBuilder>(*j_.module_);
        trace_dwarf::compile_unit(*di_, file(trace_dwarf::kHiddenFile));
        fn_type_ = di_->createSubroutineType(di_->getOrCreateTypeArray({}));
      }
      auto* own_file =
          file(i == 0 ? trace_dwarf::kHiddenFile : std::string_view(c.trace_file));
      auto* sp = trace_dwarf::function(
          *di_, own_file, i == 0 ? "" : c.trace_function, c.trace_continues,
          fn_type_);
      fn->setSubprogram(sp);
      auto* hidden = di_->createLexicalBlockFile(sp, file(trace_dwarf::kHiddenFile));
      std::unordered_map<int32_t, DIScope*> modules;
      TraceScope s;
      scopes_.reserve(c.code.size());
      for (const Insn& in : c.code) {
        DIScope* scope = hidden;
        if (i != 0) {
          if (s.counted) scope = own_ = sp;
        } else if (const char* path = trace_scope_module(c, s)) {
          auto& m = modules[s.module];
          if (!m) m = di_->createLexicalBlockFile(sp, file(path));
          scope = own_ = m;
        }
        scopes_.push_back(scope);
        trace_scope_step(s, in);
      }
      if (!own_) own_ = hidden;
      j_.builder_.SetCurrentDebugLocation(DILocation::get(
          j_.ctx_, kNoLine, 0, scopes_.empty() ? own_ : scopes_[0]));
    }

    // The instructions lowered from here on are instruction `pc`'s.
    void at(size_t pc, int64_t line, int64_t col) {
      if (scopes_.empty()) return;
      j_.builder_.SetCurrentDebugLocation(llvm::DILocation::get(
          j_.ctx_, line > 0 ? static_cast<unsigned>(line) : kNoLine,
          static_cast<unsigned>(col), scopes_[pc]));
    }

    // The unwind pads, lowered after every instruction: the frame's own,
    // at no position.
    void pads() {
      if (own_)
        j_.builder_.SetCurrentDebugLocation(
            llvm::DILocation::get(j_.ctx_, kNoLine, 0, own_));
    }

    void end() {
      j_.builder_.SetCurrentDebugLocation(llvm::DebugLoc());
      scopes_.clear();
      own_ = nullptr;
    }

    // After the last chunk: what makes the module's metadata a line table.
    void finish() {
      if (!di_) return;
      trace_dwarf::finish_module(*di_, *j_.module_);
    }

   private:
    // No position: a line a trace shows as none (is_user_line). Not 0, which
    // the backend writes no row for after another 0, so the code would read
    // as the row before it, another scope's.
    static constexpr unsigned kNoLine = culebra::kLibraryLineBit;

    llvm::DIFile* file(std::string_view name) {
      auto& f = files_[std::string(name)];
      if (!f) f = di_->createFile(trace_dwarf::file_name(name), "");
      return f;
    }

    JIT& j_;
    const VmProgram& p_;
    bool on_;
    std::unique_ptr<llvm::DIBuilder> di_;
    llvm::DISubroutineType* fn_type_ = nullptr;
    std::unordered_map<std::string, llvm::DIFile*> files_;
    std::vector<llvm::DIScope*> scopes_;  // by pc, the chunk's lowering
    llvm::DIScope* own_ = nullptr;
  };

  // Lower the whole program into `j`'s module and return its top-level
  // function, named `entry`. Shared by everything a lowered program can
  // become: code in this process (run_program), a program object
  // (build_object), and one baked stdlib module (build_preamble_object,
  // which is why the name is a parameter). `baked` names the stdlib modules
  // resolve_baked_preamble took out of the program: the entry opens with a
  // call to each one's `culebra_preamble_<Name>`, where the spliced
  // registrations used to be, and the lane's link supplies the symbol —
  // the JIT from the driver's table (JIT::define_baked_preambles), the
  // built binary from libculebra_rt.a. `optimized`: the IR pipeline runs
  // next, the one thing that makes an arith run's Float copy worth its IR.
  static llvm::Function* lower_program(
      JIT& j, const VmProgram& p, bool optimized,
      const char* entry = "__culebra_main",
      std::span<const BakedPreamble* const> baked = {},
      bool trace_lines = true) {
    using namespace llvm;
    j.declare_runtime_functions();

    // One LLVM function per chunk: the top level keeps the __culebra_main
    // entry shape; function chunks get the JitFn ABI, so MakeClosure hands
    // their address to closure_new exactly like a JIT-compiled function.
    auto ptrTy = PointerType::get(j.ctx_, 0);
    auto jitFnTy = jit_fn_type(j.builder_, ptrTy);
    std::vector<Function*> fns(p.chunks.size());
    fns[0] = Function::Create(FunctionType::get(j.builder_.getVoidTy(), false),
                              Function::ExternalLinkage, entry, j.module_);
    for (size_t i = 1; i < p.chunks.size(); ++i) {
      fns[i] = Function::Create(jitFnTy, Function::InternalLinkage,
                                std::format("__vm_fn_{}", i), j.module_);
    }
    // Filled on first use, per chunk (see param_meta_global).
    std::vector<llvm::Constant*> metas(p.chunks.size(), nullptr);
    TraceDebugInfo di(j, p, trace_lines);
    // A generator chunk is two functions. The JitFn its closure names is a
    // ramp into the runtime (culebra_runtime_gen_ramp), which runs the body's
    // prologue and then makes the frame; the body is the chunk, its registers
    // in that frame, entered again at each resume.
    for (size_t i = 0; i < p.chunks.size(); ++i) {
      const Chunk& ch = p.chunks[i];
      if (!ch.is_generator) {
        lower_chunk(j, p, i, fns, metas, di, optimized);
        // A generator's body is entered again at each resume, so it keeps
        // the code it started with.
        if (i > 0)
          fns[i]->setMetadata(JIT::kReoptimizable,
                              llvm::MDNode::get(j.ctx_, {}));
        continue;
      }
      auto& b = j.builder_;
      auto i64Ty = b.getInt64Ty();
      auto params = jitFnTy->params().vec();
      params.push_back(ptrTy);
      auto* body = Function::Create(
          FunctionType::get(b.getVoidTy(), params, false),
          Function::InternalLinkage, std::format("__vm_gen_{}", i), j.module_);
      int64_t n_scratch =
          lower_chunk(j, p, i, fns, metas, di, optimized, body);
      b.SetInsertPoint(BasicBlock::Create(j.ctx_, "entry", fns[i]));
      std::vector<llvm::Value*> args;
      for (auto& a : fns[i]->args()) args.push_back(&a);
      // What the frame owns at each suspension point, for the collector:
      // the chunk is not there to ask at run time.
      auto* tableInit = llvm::ConstantDataArray::get(
          j.ctx_,
          llvm::ArrayRef<int32_t>(ch.gen_owned.data(), ch.gen_owned.size()));
      auto* tableGV = new llvm::GlobalVariable(
          *j.module_, tableInit->getType(), /*isConstant=*/true,
          llvm::GlobalValue::PrivateLinkage, tableInit,
          std::format("__vm_gen_owned_{}", i));
      args.insert(args.end(),
                  {body, b.getInt64(ch.num_slots), b.getInt64(ch.owned_depths),
                   b.getInt64(n_scratch), b.getInt64(chunk_gen_kind(ch)),
                   tableGV});
      auto rampParams = jitFnTy->params().vec();
      rampParams.insert(rampParams.end(),
                        {ptrTy, i64Ty, i64Ty, i64Ty, i64Ty, ptrTy});
      b.CreateCall(j.module_->getOrInsertFunction(
                       rt::gen_ramp,
                       FunctionType::get(b.getVoidTy(), rampParams, false)),
                   args);
      b.CreateRetVoid();
      std::string err;
      raw_string_ostream os(err);
      if (verifyFunction(*body, &os))
        throw std::runtime_error("vm: lowered IR failed verification: " + err);
    }
    di.finish();
    if (!baked.empty()) {
      auto& entryBB = fns[0]->getEntryBlock();
      IRBuilder<> b(&entryBB, entryBB.begin());
      for (const auto* bp : baked)
        b.CreateCall(j.module_->getOrInsertFunction(
            baked_preamble_symbol(bp->name), b.getVoidTy()));
    }
    for (auto* fn : fns) {
      // Report and stop: verifyFunction's one-argument form returns the
      // verdict and prints nothing, so ignoring it let malformed IR (an
      // i1 result compared against an i8 zero, from a runtime helper whose
      // declared return type the arm mis-read) reach the optimizer and run.
      std::string err;
      raw_string_ostream os(err);
      if (verifyFunction(*fn, &os))
        throw std::runtime_error("vm: lowered IR failed verification: " + err);
    }
    j.report_call_area_checks();
    return fns[0];
  }

  // CULEBRA_JIT_BLOCK_STATS=<n>: for each lowered function of at least n
  // blocks, which part of the lowering made its blocks (docs/internals/vm.md
  // §7). A block belongs to the bytecode instruction whose lowering created
  // it, or to the prologue, the jump targets or the unwind pads; the second
  // table counts blocks and their instructions by the emitter's block name.
  class BlockStats {
   public:
    static size_t min_blocks() {
      static const size_t n = [] {
        const char* v = std::getenv("CULEBRA_JIT_BLOCK_STATS");
        if (!v) return size_t{0};
        long k = std::strtol(v, nullptr, 10);
        return k > 0 ? static_cast<size_t>(k) : size_t{1};
      }();
      return n;
    }

    explicit BlockStats(llvm::Function* fn) : fn_(fn) {}

    // The blocks created from here on belong to `what`.
    void at(const char* what) {
      claim();
      owner_now_ = what;
      ++lowered_[what];
    }

    void finish(const std::string& title) {
      claim();
      size_t blocks = fn_->size();
      if (blocks < min_blocks()) return;
      struct Row {
        size_t blocks = 0, insts = 0;
        std::map<std::string, size_t> names;
      };
      std::map<std::string, Row> by_owner, by_name;
      size_t insts = 0;
      for (auto& bb : *fn_) {
        std::string name = name_of(bb);
        auto it = owner_.find(&bb);
        auto& o = by_owner[it != owner_.end() ? it->second : "?"];
        ++o.blocks;
        ++o.names[name];
        auto& n = by_name[name];
        ++n.blocks;
        n.insts += bb.size();
        insts += bb.size();
      }
      auto pct = [&](size_t k) { return 100.0 * k / blocks; };
      // A table's rows, the largest count first.
      auto by_count = []<class V>(const std::map<std::string, V>& m,
                                  auto count) {
        std::vector<std::pair<std::string, V>> v(m.begin(), m.end());
        std::ranges::stable_sort(v, std::greater{}, [&](const auto& e) {
          return std::invoke(count, e.second);
        });
        return v;
      };
      std::string out = std::format(
          "[jit-blocks] {}: {} blocks, {} instructions\n"
          "[jit-blocks]   blocks       %   count  lowered from      "
          "block names\n",
          title, blocks, insts);
      for (const auto& [owner, r] : by_count(by_owner, &Row::blocks)) {
        auto names = by_count(r.names, std::identity{});
        std::string list;
        const size_t shown = std::min<size_t>(names.size(), 4);
        for (size_t k = 0; k < shown; ++k)
          list += std::format("{}{} {}", k ? ", " : "", names[k].first,
                              names[k].second);
        if (names.size() > shown) list += ", ...";
        // How many of that instruction were lowered; a part of the lowering
        // that is not an instruction has none.
        auto n = lowered_.find(owner);
        std::string count = owner.starts_with('[') || n == lowered_.end()
                                ? "-"
                                : std::to_string(n->second);
        out += std::format("[jit-blocks]   {:6} {:6.1f}%  {:>6}  {:<16}  {}\n",
                           r.blocks, pct(r.blocks), count, owner, list);
      }
      out += "[jit-blocks]   blocks       %  instrs  block name\n";
      for (const auto& [name, r] : by_count(by_name, &Row::blocks))
        out += std::format("[jit-blocks]   {:6} {:6.1f}%  {:6}  {}\n",
                           r.blocks, pct(r.blocks), r.insts, name);
      std::fputs(out.c_str(), stderr);
    }

   private:
    // Blocks are created at the end of the function, so the new ones are
    // the run after the last one claimed. A ValueMap drops the entry of a
    // block that is erased (an unreached pad), so a later block the
    // allocator puts at its address is not taken for a claimed one.
    void claim() {
      for (auto it = fn_->end(); it != fn_->begin();)
        if (!owner_.insert({&*--it, owner_now_}).second) break;
    }

    // The emitter's name without its trailing number: LLVM's suffix for a
    // repeated name (`rc.cont123`) or the emitter's own index (`L42`,
    // `vm.scope.7`).
    static std::string name_of(const llvm::BasicBlock& bb) {
      llvm::StringRef s = bb.getName().rtrim("0123456789");
      s.consume_back(".");
      return s.empty() ? "(unnamed)" : s.str();
    }

    llvm::Function* fn_;
    const char* owner_now_ = "[prologue]";
    llvm::ValueMap<llvm::BasicBlock*, const char*> owner_;
    std::map<std::string, size_t> lowered_;
  };

  // A stretch of arithmetic the lowering emits twice: as it is, and again
  // behind a guard that every input holds a Float, where the pipeline folds
  // each operator's tag tests away. One per-instruction emission for both,
  // so they cannot disagree (docs/internals/vm.md §7). Only an optimized
  // lowering makes the copy; a function whose blocks without it are past the
  // cut drops it (JIT::drop_float_copies).
  struct ArithRun {
    size_t start, end;            // [start, end): no jump target past start
    std::vector<int32_t> inputs;  // slots read as operands before any write
  };

  // Maximal stretches of the ops below holding two or more operators. A Move
  // or Take inside carries an input's value to another slot, so a read of the
  // copy is a read of the input. A typed op (AddF …) fits without counting:
  // it has no tag test for a copy to fold. Generator chunks are left alone:
  // their slots live in the suspended frame, not in allocas the pipeline
  // promotes.
  static std::vector<ArithRun> arith_runs(
      const Chunk& c, const std::map<int32_t, llvm::BasicBlock*>& leaders) {
    auto is_operator = [](Op op) {
      return op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::Div ||
             op == Op::Mod || op == Op::Neg;
    };
    auto fits = [&](const Insn& in) {
      if (is_operator(in.op) || untyped_arith(in.op) != in.op) return true;
      switch (in.op) {
        case Op::Move:
        case Op::MoveRetain:
        case Op::Take:
        case Op::Release:
        case Op::ReleaseMany: return true;
        case Op::LoadConst: {
          auto t = c.consts[in.b].tag;
          return t == TAG_LONG || t == TAG_FLOAT || t == TAG_BOOL ||
                 t == TAG_NIL;
        }
        default: return false;
      }
    };
    std::vector<ArithRun> runs;
    const size_t n = c.code.size();
    for (size_t pc = 0; pc < n;) {
      if (!is_operator(c.code[pc].op)) { ++pc; continue; }
      size_t end = pc + 1;
      while (end < n && fits(c.code[end]) &&
             !leaders.count(static_cast<int32_t>(end)))
        ++end;
      // What each slot holds at this point of the run: an input's value
      // (the input's slot), or something the run made (-1).
      std::map<int32_t, int32_t> holds;
      std::vector<int32_t> inputs;
      size_t operators = 0;
      auto origin = [&](int32_t s) {
        auto it = holds.find(s);
        return it == holds.end() ? s : it->second;
      };
      auto read = [&](int32_t s) {
        int32_t o = origin(s);
        if (o >= 0 && std::find(inputs.begin(), inputs.end(), o) == inputs.end())
          inputs.push_back(o);
      };
      for (size_t i = pc; i < end; ++i) {
        const Insn& in = c.code[i];
        if (is_operator(in.op)) {
          ++operators;
          rc_detail::rc_reads(c, in, read, [] {});
        }
        if (in.op == Op::Move || in.op == Op::MoveRetain || in.op == Op::Take) {
          holds[in.a] = origin(in.b);
          if (in.op == Op::Take) holds[in.b] = -1;
        } else if (in.op == Op::ReleaseMany) {
          for (int32_t s : chunk_release_run(c, in)) holds[s] = -1;
        } else {
          holds[rc_detail::rc_single_write(in)] = -1;
        }
      }
      if (operators >= 2 && end < n && !inputs.empty())
        runs.push_back({pc, end, std::move(inputs)});
      pc = end;
    }
    return runs;
  }

  // `gen_body` is a generator chunk's body function (lower_program): the
  // chunk is lowered into it rather than into the JitFn. Returns how many
  // words of native scratch its frame needs.
  static int64_t lower_chunk(JIT& j, const VmProgram& p, size_t chunk_idx,
                             const std::vector<llvm::Function*>& fns,
                             std::vector<llvm::Constant*>& metas,
                             TraceDebugInfo& di, bool optimized,
                             llvm::Function* gen_body = nullptr) {
    using namespace llvm;
    const Chunk& c = p.chunks[chunk_idx];
    auto* fn = gen_body ? gen_body : fns[chunk_idx];
    const bool gen = gen_body != nullptr;
    auto& b = j.builder_;
    auto i64Ty = b.getInt64Ty();
    auto ptrTy = llvm::PointerType::get(j.ctx_, 0);
    // Every chunk carries a cleanup pad per lexical scope (they release the
    // scope's slots on the way out), so it always needs a personality.
    if (!c.cleanups.empty()) fn->setPersonalityFn(j.get_personality_fn());
    b.SetInsertPoint(BasicBlock::Create(j.ctx_, "entry", fn));
    di.begin(fn, chunk_idx);
    struct EndTrace {
      TraceDebugInfo& di;
      ~EndTrace() { di.end(); }
    } end_trace{di};
    std::optional<BlockStats> stats;
    if (BlockStats::min_blocks()) stats.emplace(fn);
    // Per-LLVM-function JIT state: one chunk is one function, and a cleanup
    // pad's exception slot must be an alloca in THIS function's entry block.
    j.exc_slot_ = nullptr;
    // So is the call area every call's arguments and result cross
    // (JIT::CallArea).
    j.call_area_ = {};
    // The unwind-temp pool is entry-block allocas too, so it belongs to one
    // function as much as the exception slot does — the shared emitters (the
    // for-in head's calls among them) spill through it.
    j.unwind_temp_slots_.clear();
    j.unwind_covered_.clear();
    // Same reason: the thread state pointer and the owned stack's hot
    // pointer read through it are cached as SSA values the entry block
    // produces (thread_state_ptr / owned_hot_ptr), so they cannot cross a
    // chunk.
    j.current_thread_state_ = nullptr;
    j.current_owned_hot_ = nullptr;
    // A generator body's frame (JitGenRegs), read by offset: its registers
    // and owned marks are the frame's own memory (the ramp's, until
    // GenStart), not allocas, so nothing is copied at a suspension.
    llvm::Value* genArg = gen ? fn->getArg(6) : nullptr;
    auto gen_field = [&](size_t off) {
      return b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), genArg, off);
    };
    llvm::Value* genRegs = nullptr;
    llvm::Value* genScratch = nullptr;
    int64_t n_scratch = 0;
    llvm::Value* markArr = nullptr;
    if (gen) {
      genRegs = b.CreateLoad(ptrTy, gen_field(offsetof(JitGenRegs, regs)),
                             "gen.regs");
      genScratch = b.CreateLoad(
          ptrTy, gen_field(offsetof(JitGenRegs, scratch)), "gen.scratch");
      markArr = b.CreateLoad(ptrTy, gen_field(offsetof(JitGenRegs, marks)),
                             "gen.marks");
    } else if (c.owned_depths > 0) {
      // The frame's mark array, the executor's `marks` — entry-block, so a
      // loop body's scope entry does not grow the stack every turn.
      markArr = b.CreateAlloca(i64Ty, b.getInt64(c.owned_depths), "owned.marks");
    }
    auto owned_mark_ptr = [&](int32_t d) {
      return b.CreateConstInBoundsGEP1_64(i64Ty, markArr, d, "owned.mark.p");
    };
    auto load_owned_mark = [&](int32_t d) {
      return b.CreateLoad(i64Ty, owned_mark_ptr(d), "owned.mark");
    };

    // Frame-ABI arguments (function chunks only; see JitFn in rt_value.inc.h).
    llvm::Value* retPtr = nullptr;
    llvm::Value* clsArg = nullptr;
    llvm::Value* selfTag = nullptr;
    llvm::Value* selfData = nullptr;
    llvm::Value* nArgs = nullptr;
    llvm::Value* argsPtr = nullptr;
    if (chunk_idx != 0) {
      retPtr = fn->getArg(0);
      clsArg = fn->getArg(1);
      selfTag = fn->getArg(2);
      selfData = fn->getArg(3);
      nArgs = fn->getArg(4);
      argsPtr = fn->getArg(5);
    }

    // One Value alloca per slot, nil-initialized — mem2reg turns these into
    // SSA. (llvm::Value spelled out: the enclosing namespace's culebra::Value
    // wins over the using-directive.)
    std::vector<llvm::Value*> slots(c.num_slots);
    for (int32_t s = 0; s < c.num_slots; ++s) {
      // A field-init slot's name carries its class declaration's address,
      // and a value's name is part of the module's text, which the object
      // cache keys on: that slot goes by its kind.
      const std::string label =
          culebra::is_field_init_slot_name(c.slot_names[s]) ? "finit"
                                                            : c.slot_names[s];
      if (gen) {  // memory of the frame's or the ramp's, nil at first
        slots[s] = b.CreateConstInBoundsGEP1_64(j.valueType_, genRegs, s,
                                                label);
        continue;
      }
      slots[s] = b.CreateAlloca(j.valueType_, nullptr, label);
      b.CreateStore(j.make_nil(), slots[s]);
    }
    // A generator body is entered at its prologue once and at a resume point
    // every time after: the cases are added as the walk meets them.
    llvm::SwitchInst* genSwitch = nullptr;
    if (gen) {
      auto* freshBB = BasicBlock::Create(j.ctx_, "gen.fresh", fn);
      genSwitch = b.CreateSwitch(
          b.CreateLoad(i64Ty, gen_field(offsetof(JitGenRegs, state)),
                       "gen.state"),
          freshBB);
      b.SetInsertPoint(freshBB);
    }
    auto load_slot = [&](int32_t s) {
      return b.CreateLoad(j.valueType_, slots[s]);
    };
    // The value inside a cell whose pointer is already loaded — CellGet's
    // read, without its retain (a borrowed callee's, see Op::Call).
    auto load_cell_value = [&](llvm::Value* cellSlotVal) {
      auto cellPtr = b.CreateIntToPtr(j.extract_data(cellSlotVal), ptrTy);
      return b.CreateLoad(
          j.valueType_, b.CreateStructGEP(j.cellType_, cellPtr, 1, "cell.vp"),
          "cell.val");
    };
    // One for-in cursor per statement, keyed by its slot run's base. The
    // Values live in the run (so the ladders free them); the bookkeeping the
    // walk needs in native types lives in entry-block scratch, invisible to
    // the ladders because none of it is refcounted.
    std::map<int32_t, JIT::ForCursor> for_cursors;
    auto for_cursor = [&](int32_t base) -> JIT::ForCursor& {
      auto it = for_cursors.find(base);
      if (it != for_cursors.end()) return it->second;
      auto cur = j.make_for_cursor();
      if (gen) {
        // The walk's native fields outlive a suspension: the frame's scratch.
        IRBuilder<> eb(fn->getEntryBlock().getTerminator());
        llvm::Value** const fields[] = {&cur.kind,  &cur.src,      &cur.pos,
                                        &cur.count, &cur.has_next, &cur.next};
        static_assert(std::size(fields) == kJitForScratch);
        assert(fields[kJitForScratchSrc] == &cur.src);
        for (llvm::Value** f : fields)
          *f = eb.CreateConstInBoundsGEP1_64(i64Ty, genScratch, n_scratch++,
                                             "gen.for");
      }
      cur.obj = slots[base + kForSrc];
      cur.iter = slots[base + kForIter];
      cur.elem = slots[base + kForElem];
      cur.owns_has_next = slots[base + kForHasNext];
      cur.owns_next = slots[base + kForNext];
      return for_cursors.emplace(base, cur).first->second;
    };
    // ForDispose, and the same sequence the cleanup pads run at the rung that
    // frees a loop's iterator. Guarded on the run's own latch, so the two
    // ladders a `break` walks cannot close the iterator twice.
    auto emit_for_dispose = [&](int32_t base, bool swallow, int64_t line,
                                int64_t col) {
      auto doBB = BasicBlock::Create(j.ctx_, "vm.for.dispose", fn);
      auto doneBB = BasicBlock::Create(j.ctx_, "vm.for.disposed", fn);
      b.CreateCondBr(b.CreateICmpNE(
                         j.extract_data(load_slot(base + kForDisposed)),
                         b.getInt64(0)),
                     doneBB, doBB);
      b.SetInsertPoint(doBB);
      b.CreateStore(j.make_long(b.getInt64(1)), slots[base + kForDisposed]);
      j.emit_iter_dispose_if_active(slots[base + kForIter], swallow, line,
                                    col);
      b.CreateBr(doneBB);
      b.SetInsertPoint(doneBB);
    };
    // A const-table string as a plain C string global (the runtime entries
    // that take `const char*` rather than a culebra String value).
    auto vm_str_const = [&](int32_t k, const char* name) {
      return j.get_or_create_global_str(
          std::string(
              _str_sv(reinterpret_cast<const char*>(c.consts[k].data))),
          name);
    };

    // The property writes' shared receiver gate: fall through only for an
    // Object receiver, otherwise the member write's reject, naming the key of
    // prop site `site`, from a terminated block.
    auto require_object_recv = [&](llvm::Value* tag, int32_t site,
                                   const char* pfx) {
      auto okBB = BasicBlock::Create(j.ctx_, std::string(pfx) + ".ok", fn);
      auto errBB = BasicBlock::Create(j.ctx_, std::string(pfx) + ".err", fn);
      b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_OBJECT)), okBB, errBB);
      b.SetInsertPoint(errBB);
      j.emit_member_set_reject(_str_sv(c.prop_sites[site].key), tag);
      b.CreateUnreachable();
      b.SetInsertPoint(okBB);
    };

    // Where the overflow arguments begin, filled by the prologue and read
    // by ArgsRest (the two are far apart in the instruction stream).
    llvm::Value* argsFromSlot = nullptr;
    // Function-chunk prologue, mirroring both the JIT prologue and
    // Exec::run_frame: arity guard (ArityError at the published call site),
    // param binding, overflow-arg release, the `fn` handle, and the
    // recursion guard after binding.
    if (chunk_idx != 0) {
      if (c.required > 0 && !c.forwards_args) {
        auto tooFew =
            b.CreateICmpSLT(nArgs, b.getInt64(c.required), "too.few");
        auto errBB = BasicBlock::Create(j.ctx_, "arity.err", fn);
        auto okBB = BasicBlock::Create(j.ctx_, "arity.ok", fn);
        b.CreateCondBr(tooFew, errBB, okBB);
        b.SetInsertPoint(errBB);
        std::vector<Constant*> nameptrs;
        for (const auto& n : c.param_names)
          nameptrs.push_back(j.get_or_create_global_str(n, ".paramname"));
        auto* namesG = j.build_str_ptr_array(nameptrs, ".paramnames");
        // The receiver's +1 would strand on this edge (the frame's ladder
        // covers nothing yet) — the JIT's arity error releases it here too.
        j.emit_value_release(j.make_value(selfTag, selfData));
        // The prologue's own fallback position is unused: set_call_site
        // always ran on the caller side, and arity_missing prefers it.
        b.CreateCall(j.module_->getOrInsertFunction(
                         rt::arity_missing, b.getVoidTy(), ptrTy, i64Ty,
                         i64Ty, i64Ty),
                     {namesG, nArgs, b.getInt64(0), b.getInt64(0)});
        b.CreateUnreachable();
        b.SetInsertPoint(okBB);
      }
      // Where the caller's values stop being bindings — see the executor's
      // own run_frame for why the rest slot's marker decides it. The same
      // answer bounds the overflow, which ArgsRest reads back from the slot.
      IRBuilder<> ebArgs(&fn->getEntryBlock(), fn->getEntryBlock().begin());
      argsFromSlot = ebArgs.CreateAlloca(i64Ty, nullptr, "args.from");
      llvm::Value* fromArgs = b.getInt64(c.arity);
      if (c.kwargs_rest_idx >= 0) {
        int64_t regular_end = c.first_kw_only_idx >= 0 ? c.first_kw_only_idx
                                                       : c.kwargs_rest_idx;
        auto* preBB = b.GetInsertBlock();
        auto probeBB = BasicBlock::Create(j.ctx_, "kwrest.probe", fn);
        auto joinBB = BasicBlock::Create(j.ctx_, "kwrest.join", fn);
        b.CreateCondBr(b.CreateICmpSGT(nArgs, b.getInt64(c.kwargs_rest_idx)),
                       probeBB, joinBB);
        b.SetInsertPoint(probeBB);
        auto* rp = b.CreateConstGEP1_64(
            j.valueType_, argsPtr, static_cast<uint64_t>(c.kwargs_rest_idx));
        auto* marked = b.CreateICmpEQ(
            j.extract_tag(b.CreateLoad(j.valueType_, rp)),
            b.getInt8(TAG_KWREST), "kwrest.marked");
        b.CreateBr(joinBB);
        b.SetInsertPoint(joinBB);
        auto* phi = b.CreatePHI(b.getInt1Ty(), 2, "kwrest.resolved");
        phi->addIncoming(b.getInt1(false), preBB);
        phi->addIncoming(marked, probeBB);
        fromArgs = b.CreateSelect(phi, b.getInt64(c.arity),
                                  b.getInt64(regular_end), "args.from");
      }
      b.CreateStore(fromArgs, argsFromSlot);
      // Required slots are there by the guard above; a defaulted one may not
      // be, so its slot takes the TAG_UNFILLED sentinel its JumpIfFilled
      // tests (reading past the caller's slab is the thing to avoid).
      for (int32_t i = 0; !c.forwards_args && i < c.arity; ++i) {
        if (i < c.required && c.kwargs_rest_idx < 0) {
          auto* src = b.CreateConstGEP1_64(j.valueType_, argsPtr,
                                           static_cast<uint64_t>(i));
          b.CreateStore(b.CreateLoad(j.valueType_, src), slots[i]);
          continue;
        }
        auto has = b.CreateAnd(
            b.CreateICmpSGT(nArgs, b.getInt64(i), "arg.has"),
            b.CreateICmpSGT(fromArgs, b.getInt64(i), "arg.binds"));
        auto takeBB = BasicBlock::Create(j.ctx_, "arg.take", fn);
        auto unfBB = BasicBlock::Create(j.ctx_, "arg.unfilled", fn);
        auto contBB = BasicBlock::Create(j.ctx_, "arg.cont", fn);
        b.CreateCondBr(has, takeBB, unfBB);
        b.SetInsertPoint(takeBB);
        auto* src = b.CreateConstGEP1_64(j.valueType_, argsPtr,
                                         static_cast<uint64_t>(i));
        b.CreateStore(b.CreateLoad(j.valueType_, src), slots[i]);
        b.CreateBr(contBB);
        b.SetInsertPoint(unfBB);
        b.CreateStore(j.make_value(b.getInt8(TAG_UNFILLED), b.getInt64(0)),
                      slots[i]);
        b.CreateBr(contBB);
        b.SetInsertPoint(contBB);
      }
      // Release overflow args: for (iv = fromArgs; iv < nArgs; iv++). A
      // chunk that reads them keeps their `+1`s for the Array its ArgsRest
      // instruction builds.
      if (!c.forwards_args && !c.keeps_args) {
        auto* fromBB = b.GetInsertBlock();
        auto hdrBB = BasicBlock::Create(j.ctx_, "extras.hdr", fn);
        auto bodyBB = BasicBlock::Create(j.ctx_, "extras.body", fn);
        auto doneBB = BasicBlock::Create(j.ctx_, "extras.done", fn);
        b.CreateBr(hdrBB);
        b.SetInsertPoint(hdrBB);
        auto* iv = b.CreatePHI(i64Ty, 2, "iv");
        iv->addIncoming(fromArgs, fromBB);
        b.CreateCondBr(b.CreateICmpSLT(iv, nArgs), bodyBB, doneBB);
        b.SetInsertPoint(bodyBB);
        auto* src = b.CreateGEP(j.valueType_, argsPtr, iv);
        j.emit_value_release(b.CreateLoad(j.valueType_, src));
        auto* next = b.CreateAdd(iv, b.getInt64(1));
        iv->addIncoming(next, b.GetInsertBlock());
        b.CreateBr(hdrBB);
        b.SetInsertPoint(doneBB);
      }
      // The receiver, mirroring Exec::run_frame: a receiver frame's slot
      // takes the +1 (its teardown releases it), a SelfMerge frame keeps the
      // raw pair so the sentinel stays visible, and every other frame drops
      // it — the JIT ctor thunk's release of the class object it was called
      // on.
      if (c.self_slot >= 0) {
        auto selfVal = j.make_value(selfTag, selfData);
        if (!c.self_raw) {
          auto absent = b.CreateICmpEQ(selfTag, b.getInt8(TAG_NO_SELF),
                                       "self.absent");
          selfVal = b.CreateSelect(absent, j.make_nil(), selfVal, "self");
        }
        b.CreateStore(selfVal, slots[c.self_slot]);
      } else {
        j.emit_value_release(j.make_value(selfTag, selfData));
      }
      if (c.fn_slot >= 0) {
        auto fnVal = j.make_func(clsArg);
        b.CreateStore(fnVal, slots[c.fn_slot]);
        j.emit_value_retain(fnVal);
      }
    }
    // Region handlers (and the frame pad below) restore the recursion count
    // to the frame's own level (Exec::run_frame's frame_depth, the JIT's
    // try.rec snapshot — the depth is constant within a frame). A function
    // chunk's RecEnter instruction fills it once the parameters bind; the
    // "never entered" sentinel keeps every restore a no-op until then, so a
    // throw out of a default expression leaves the count alone.
    llvm::Value* depthSlot = nullptr;
    if (!c.cleanups.empty()) {
      IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
      depthSlot = eb.CreateAlloca(i64Ty, nullptr, "eh.depth");
      llvm::Value* depth0 = b.getInt64(-1);
      if (chunk_idx == 0)
        depth0 = b.CreateCall(
            j.module_->getOrInsertFunction(rt::recursion_depth, i64Ty), {},
            "rec.depth");
      b.CreateStore(depth0, depthSlot);
    }

    // Pass 1: every jump target opens a basic block. A conditional jump's
    // fall-through (and the insn after a terminator — dead code a
    // break/continue/return can leave) opens one too, so pass 2 never emits
    // into a terminated block.
    if (stats) stats->at("[jump targets]");
    std::map<int32_t, BasicBlock*> blocks;
    auto mark = [&](int32_t t) {
      if (t < static_cast<int32_t>(c.code.size()) && !blocks.count(t))
        blocks[t] = BasicBlock::Create(j.ctx_, std::format("L{}", t), fn);
    };
    for (size_t i = 0; i < c.code.size(); ++i) {
      const auto& in = c.code[i];
      const int32_t next = static_cast<int32_t>(i) + 1;
      switch (op_effect(in.op).flow) {
        case OpFlow::Jump:
          mark(in.a);
          mark(next);
          break;
        case OpFlow::Branch:
          mark(in.b);
          mark(next);
          break;
        case OpFlow::Enter:
          mark(in.b);
          break;
        // A terminator (lowered to a return, or a noreturn call and
        // unreachable) and a suspension both leave the function.
        case OpFlow::Exit:
        case OpFlow::Suspend:
          mark(next);
          break;
        case OpFlow::Fall:
          break;
      }
    }

    // One landingpad per lexical scope, chained outward: it runs that scope's
    // pending defers, releases its own bindings, and hands the throw to its
    // encloser — the JIT's per-region cleanup pads, and the twin of
    // Exec::unwind. A try scope's pad classifies the exception after its
    // cleanup and enters the catch (its handler pc opens a block for the
    // binding). Setting current_lpad_ per instruction turns every may-throw
    // helper call into an invoke — emit_call's standard behavior, no
    // lowering-specific plumbing.
    for (const auto& cu : c.cleanups)
      if (cu.handler != Chunk::kNoHandler)
        mark(static_cast<int32_t>(cu.handler));
    if (stats) stats->at("[unwind]");
    // Each scope's landing, where its own range unwinds to, and its body,
    // where that landing and the scopes nested in it go on (JIT::CleanupPad).
    std::vector<BasicBlock*> pads(c.cleanups.size());
    std::vector<BasicBlock*> bodies(c.cleanups.size());
    for (size_t k = 0; k < c.cleanups.size(); ++k) {
      pads[k] = BasicBlock::Create(j.ctx_, std::format("vm.scope.{}", k), fn);
      bodies[k] =
          BasicBlock::Create(j.ctx_, std::format("vm.scope.{}.body", k), fn);
    }
    // The call site, with this call's per-argument positions when it has
    // any; the packed array is rodata (every position is a compile-time
    // constant). The executor's publish_call_site is the same decision.
    auto publish_site = [&](int64_t line, int64_t col,
                            const std::vector<int64_t>* argpos) {
      if (argpos) {
        std::vector<Constant*> packed;
        size_t n = std::min(argpos->size(),
                            static_cast<size_t>(_JIT_ARGPOS_MAX));
        packed.reserve(n);
        for (size_t k = 0; k < n; ++k) packed.push_back(b.getInt64((*argpos)[k]));
        auto* arrTy = llvm::ArrayType::get(i64Ty, n);
        auto* posG = new llvm::GlobalVariable(
            *j.module_, arrTy, /*isConstant=*/true,
            llvm::GlobalValue::PrivateLinkage,
            llvm::ConstantArray::get(arrTy, packed), ".vm.argpos");
        b.CreateCall(
            j.module_->getOrInsertFunction(rt::set_call_positions_at,
                                           b.getVoidTy(), ptrTy, i64Ty,
                                           i64Ty, i64Ty, ptrTy),
            {j.thread_state_ptr(), b.getInt64(line), b.getInt64(col),
             b.getInt64(static_cast<int64_t>(n)), posG});
      } else {
        b.CreateCall(
            j.module_->getOrInsertFunction(rt::set_call_site_at, b.getVoidTy(),
                                           ptrTy, i64Ty, i64Ty),
            {j.thread_state_ptr(), b.getInt64(line), b.getInt64(col)});
      }
    };
    // The values of an argument run of slots, as a call's window takes them.
    auto slot_values = [&](int32_t argBase, int32_t argc) {
      std::vector<llvm::Value*> vals;
      for (int32_t k = 0; k < argc; ++k) vals.push_back(load_slot(argBase + k));
      return vals;
    };
    // The tail every hand-off shares: the frame's call area filled from the
    // argument slots, the pre-call nil of the slots the callee consumes, and
    // the ABI call, in one window of the call area. Those slots go nil BEFORE
    // the call — the area keeps the values alive for the callee and a
    // region's release ladder cannot double-release them on the unwind edge.
    // The receiver pair is already loaded, since it is read from a slot this
    // nils. Returns the call's result value.
    auto emit_abi_call = [&](llvm::FunctionCallee callee, llvm::Value* clsPtr,
                             llvm::Value* selfTagV, llvm::Value* selfDataV,
                             int32_t selfSlot, int32_t argBase,
                             int32_t argc) -> llvm::Value* {
      return j.with_call_area(slot_values(argBase, argc), [&](llvm::Value* area) {
        for (int32_t k = 0; k < argc; ++k)
          b.CreateStore(j.make_nil(), slots[argBase + k]);
        if (selfSlot >= 0) b.CreateStore(j.make_nil(), slots[selfSlot]);
        j.emit_call(callee, {j.open_call_result(), clsPtr, selfTagV, selfDataV,
                             b.getInt64(argc), area});
        return j.take_call_result();
      });
    };
    // The JitFn hand-off, shared by Call / CallM and BMeth's user-method arm:
    // the TAG_FUNC gate and the tail above. `selfSlot < 0` is a plain call
    // (TAG_NO_SELF rides the receiver pair). Returns the call's result value.
    // `member` is the name a method call read its callee by, which a missing
    // one is told with (Chunk::call_names).
    auto emit_invoke = [&](llvm::Value* calleeV, int32_t selfSlot,
                           int32_t argBase, int32_t argc, int64_t line,
                           int64_t col,
                           const std::vector<int64_t>* argpos = nullptr,
                           Chunk::CallTarget tgt = {},
                           const char* member = nullptr) -> llvm::Value* {
      publish_site(line, col, argpos);
      // Both resolved shapes end here: a direct call to the named chunk's
      // own function, with the receiver pair the ABI wants.
      auto emit_direct = [&](int32_t chunk, llvm::Value* clsPtr) {
        auto selfV = selfSlot >= 0 ? load_slot(selfSlot) : nullptr;
        return emit_abi_call(
            fns[static_cast<size_t>(chunk)], clsPtr,
            selfV ? j.extract_tag(selfV) : b.getInt8(TAG_NO_SELF),
            selfV ? j.extract_data(selfV) : b.getInt64(0), selfSlot, argBase,
            argc);
      };
      // A callee the compiler named (Chunk::call_targets): its code is this
      // module's own function, so the Function gate and the two probes have
      // no work to do and the ABI call is direct — which is what lets the
      // inliner see through it. The closure still rides the register: only
      // the code is static, its captures are the caller's.
      llvm::Value* fastResult = nullptr;
      llvm::BasicBlock* fastEndBB = nullptr;
      llvm::BasicBlock* mergeBB = nullptr;
      if (tgt.chunk >= 0) {
        auto clsPtr = b.CreateIntToPtr(j.extract_data(calleeV), ptrTy);
        // Statically resolvable too: the cap is the callee chunk's, the
        // count is this site's. Only the throwing case emits anything, and
        // it emits the very call the dynamic arm would have made. (A Mono
        // site needs none: it is recorded only for counts the overload
        // accepts, which stop at the keyword-only run.)
        auto emit_cap_check = [&] {
          int32_t cap =
              p.chunks[static_cast<size_t>(tgt.chunk)].first_kw_only_idx;
          if (cap >= 0 && argc > cap)
            j.emit_call(j.module_->getOrInsertFunction(
                            rt::check_pos_count_cls, b.getVoidTy(), ptrTy,
                            i64Ty, i64Ty, i64Ty),
                        {clsPtr, b.getInt64(argc), b.getInt64(line),
                         b.getInt64(col)});
        };
        // The one run-time question the site's shape owes, or null where it
        // owes none. Both shapes that have one emit the same diamond: the
        // direct call on the taken side, and on the other the arm the site
        // would have taken all along.
        llvm::Value* holds = nullptr;
        llvm::BasicBlock* dynBB = nullptr;
        auto open_diamond = [&] {
          dynBB = BasicBlock::Create(j.ctx_, "call.dyn", fn);
          mergeBB = BasicBlock::Create(j.ctx_, "call.join", fn);
        };
        switch (tgt.reach) {
          case Chunk::Reach::Direct:
            break;
          case Chunk::Reach::Mono:
          case Chunk::Reach::MonoGated: {
            // The code is static, but the closure the frame reads is the
            // dispatcher's monomorphic body, three loads away in its second
            // capture cell. A null payload means the shortcut is gone.
            auto dispatcherPtr = clsPtr;
            auto caps = b.CreateLoad(
                ptrTy, b.CreateStructGEP(j.closureType_, clsPtr, 3),
                "mono.caps");
            auto cellPtr = b.CreateLoad(
                ptrTy,
                b.CreateInBoundsGEP(ptrTy, caps,
                                    {b.getInt64(kMultifnMonoCapture)}),
                "mono.cell");
            auto valPtr =
                b.CreateStructGEP(j.cellType_, cellPtr, 1, "mono.vp");
            auto body = b.CreateLoad(
                i64Ty, b.CreateStructGEP(j.valueType_, valPtr, 1),
                "mono.body");
            holds = b.CreateICmpNE(body, b.getInt64(0));
            clsPtr = b.CreateIntToPtr(body, ptrTy);
            open_diamond();
            if (tgt.reach == Chunk::Reach::MonoGated) {
              // An annotated overload: these arguments must pass its gate.
              auto gateBB = BasicBlock::Create(j.ctx_, "call.gate", fn);
              b.CreateCondBr(holds, gateBB, dynBB);
              b.SetInsertPoint(gateBB);
              // The gate reads the arguments in a window of its own: the
              // body's call fills the area again from the same slots, which
              // only that call sets to nil.
              holds = j.with_call_area(
                  slot_values(argBase, argc), [&](llvm::Value* area) {
                    return j.emit_call(
                        j.module_->getOrInsertFunction(rt::mono_admits,
                                                       b.getInt1Ty(), ptrTy,
                                                       i64Ty, ptrTy),
                        {dispatcherPtr, b.getInt64(argc), area},
                        "mono.admits");
                  });
            }
            break;
          }
          case Chunk::Reach::Guarded: {
            // The resolution rests on the callee being that chunk's closure,
            // which a member reading its own class name off a foreign
            // receiver would not be. One pointer compare against the
            // function the target names — but only once the callee is known
            // to BE a closure: a non-Function has no `fn_ptr` to read, and
            // dereferencing its payload would fault where the executor's
            // call_target_holds simply answers no. Same question, same
            // order, on both lanes; the miss lands in the dynamic arm, whose
            // TAG_FUNC test raises the TypeError it always did.
            open_diamond();
            auto guardBB = BasicBlock::Create(j.ctx_, "call.guard", fn);
            b.CreateCondBr(
                b.CreateICmpEQ(j.extract_tag(calleeV), b.getInt8(TAG_FUNC)),
                guardBB, dynBB);
            b.SetInsertPoint(guardBB);
            holds = b.CreateICmpEQ(
                b.CreateLoad(ptrTy,
                             b.CreateStructGEP(j.closureType_, clsPtr, 1),
                             "cls.fn"),
                fns[static_cast<size_t>(tgt.chunk)]);
            break;
          }
        }
        if (!holds) {
          emit_cap_check();
          return emit_direct(tgt.chunk, clsPtr);
        }
        auto fastBB = BasicBlock::Create(j.ctx_, "call.resolved", fn);
        b.CreateCondBr(holds, fastBB, dynBB);
        b.SetInsertPoint(fastBB);
        if (!Chunk::via_dispatcher(tgt.reach)) emit_cap_check();
        fastResult = emit_direct(tgt.chunk, clsPtr);
        fastEndBB = b.GetInsertBlock();
        b.CreateBr(mergeBB);
        b.SetInsertPoint(dynBB);
      }
      auto tag = j.extract_tag(calleeV);
      auto* fromBB = b.GetInsertBlock();
      auto probeBB = BasicBlock::Create(j.ctx_, "call.probe", fn);
      auto errBB = BasicBlock::Create(j.ctx_, "call.err", fn);
      auto okBB = BasicBlock::Create(j.ctx_, "call.ok", fn);
      auto overloadBB = BasicBlock::Create(j.ctx_, "call.overload", fn);
      auto ctorBB = BasicBlock::Create(j.ctx_, "call.tryctor", fn);
      b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_FUNC)), okBB, probeBB);
      // The two cold-path probes, in the JIT's order: a callable instance
      // (`obj(args)` with a `__call__` method, own or a trait default)
      // becomes a method call on itself, and `C(args)` builds an instance
      // through the class object's borrowed `new` — the is_class gate keeps
      // a plain dict with a "new" key inert, so its TypeError is unchanged.
      // The `__call__` comes back at +1 with the keyword-only guard already
      // passed, and is called through call_held, which owns that count for
      // the call: its own slot or a trait's table may let it go meanwhile.
      auto* callee0 = calleeV;
      b.SetInsertPoint(probeBB);
      auto callM = j.emit_value_call(
          j.module_->getOrInsertFunction(rt::class_call_method_checked,
                                         j.valueType_, b.getInt8Ty(), i64Ty,
                                         i64Ty, i64Ty, i64Ty),
          {tag, j.extract_data(callee0), b.getInt64(argc), b.getInt64(line),
           b.getInt64(col)},
          "call.method");
      b.CreateCondBr(
          b.CreateICmpEQ(j.extract_tag(callM), b.getInt8(TAG_FUNC)),
          overloadBB, ctorBB);
      // The instance becomes the receiver (call.mint below, once the
      // keyword-only guard has passed).
      b.SetInsertPoint(overloadBB);
      auto* overloadEndBB = b.GetInsertBlock();
      b.CreateBr(okBB);

      b.SetInsertPoint(ctorBB);
      auto ctorV = j.emit_value_call(
          j.module_->getOrInsertFunction(rt::class_new_method, j.valueType_,
                                         b.getInt8Ty(), i64Ty),
          {tag, j.extract_data(callee0)}, "ctor.method");
      auto ctorOkBB = BasicBlock::Create(j.ctx_, "call.ctor", fn);
      b.CreateCondBr(
          b.CreateICmpEQ(j.extract_tag(ctorV), b.getInt8(TAG_FUNC)), ctorOkBB,
          errBB);
      // The class object becomes the constructor's receiver (the instance
      // keeps a +1 on it, JitObject::cls), exactly as the `__call__` arm
      // hands over the instance.
      b.SetInsertPoint(ctorOkBB);
      auto* ctorEndBB = b.GetInsertBlock();
      b.CreateBr(okBB);
      b.SetInsertPoint(errBB);
      if (member && selfSlot >= 0) {
        j.emit_method_not_callable(b.getInt64(line), b.getInt64(col), tag,
                                   member, load_slot(selfSlot));
      } else {
        j.emit_call(j.module_->getOrInsertFunction(rt::type_error_typed,
                                                   b.getVoidTy(), i64Ty, i64Ty,
                                                   ptrTy, b.getInt8Ty()),
                    {b.getInt64(line), b.getInt64(col),
                     b.CreateGlobalString("Function"), tag});
      }
      j.close_block_unreachable();
      b.SetInsertPoint(okBB);
      auto* calleePhi = b.CreatePHI(j.valueType_, 3, "call.callee");
      calleePhi->addIncoming(callee0, fromBB);
      calleePhi->addIncoming(callM, overloadEndBB);
      calleePhi->addIncoming(ctorV, ctorEndBB);
      calleeV = calleePhi;
      // True on the two probe arms, where the receiver is the value that
      // was called — the callable instance, or the class object — rather
      // than this instruction's own.
      auto* ovPhi = b.CreatePHI(b.getInt1Ty(), 3, "call.overload");
      ovPhi->addIncoming(b.getInt1(false), fromBB);
      ovPhi->addIncoming(b.getInt1(true), overloadEndBB);
      ovPhi->addIncoming(b.getInt1(true), ctorEndBB);
      // The `__call__` arm alone holds its callee at +1.
      auto* heldPhi = b.CreatePHI(b.getInt1Ty(), 3, "call.held");
      heldPhi->addIncoming(b.getInt1(false), fromBB);
      heldPhi->addIncoming(b.getInt1(true), overloadEndBB);
      heldPhi->addIncoming(b.getInt1(false), ctorEndBB);
      auto clsPtr = b.CreateIntToPtr(j.extract_data(calleeV), ptrTy);
      auto fnFieldPtr = b.CreateStructGEP(j.closureType_, clsPtr, 1, "fn.ptr");
      auto fnPtr = b.CreateSelect(
          heldPhi,
          j.module_->getOrInsertFunction(rt::call_held, jit_fn_type(b, ptrTy))
              .getCallee(),
          b.CreateLoad(ptrTy, fnFieldPtr, "fn"), "fn.entry");
      // A keyword-only parameter cannot be filled positionally, and the
      // callee is only known here — the JIT's own guard, at the same point
      // in its call. check_pos_count_cls throws only for a closure whose
      // meta puts the keyword-only run within this site's count, so that is
      // tested here and the call made only then; no count reaches past a
      // run that does not exist, nor any run at all when there is none. The
      // held arm passed it in the probe, before it took its count.
      if (argc > 0) {
        auto checkBB = BasicBlock::Create(j.ctx_, "call.kwonly", fn);
        auto checkedBB = BasicBlock::Create(j.ctx_, "call.kwonly.ok", fn);
        b.CreateCondBr(heldPhi, checkedBB, checkBB);
        b.SetInsertPoint(checkBB);
        j.emit_pos_count_check(clsPtr, argc, line, col);
        b.CreateBr(checkedBB);
        b.SetInsertPoint(checkedBB);
      }
      // On the probe arms the called value becomes the receiver: mint the +1
      // its frame consumes, and release and nil the receiver this call
      // started with — nothing else takes it now, and a slot left holding
      // it would be released again by the frame's ladder. After the guard,
      // so its throw strands no minted +1 (the executor's dynamic_callee).
      auto mintBB = BasicBlock::Create(j.ctx_, "call.mint", fn);
      auto dynBB2 = BasicBlock::Create(j.ctx_, "call.dyn", fn);
      b.CreateCondBr(ovPhi, mintBB, dynBB2);
      b.SetInsertPoint(mintBB);
      j.emit_value_retain(callee0);
      if (selfSlot >= 0) {
        j.emit_value_release(load_slot(selfSlot));
        b.CreateStore(j.make_nil(), slots[selfSlot]);
      }
      b.CreateBr(dynBB2);
      b.SetInsertPoint(dynBB2);
      auto selfV = selfSlot >= 0 ? load_slot(selfSlot) : nullptr;
      auto dynResult = emit_abi_call(
          llvm::FunctionCallee(jit_fn_type(b, ptrTy), fnPtr), clsPtr,
          b.CreateSelect(ovPhi, j.extract_tag(callee0),
                         selfV ? j.extract_tag(selfV)
                               : b.getInt8(TAG_NO_SELF)),
          b.CreateSelect(ovPhi, j.extract_data(callee0),
                         selfV ? j.extract_data(selfV) : b.getInt64(0)),
          selfSlot, argBase, argc);
      if (!mergeBB) return dynResult;
      auto* dynEndBB = b.GetInsertBlock();
      b.CreateBr(mergeBB);
      mergeBB->moveAfter(dynEndBB);
      b.SetInsertPoint(mergeBB);
      auto* joinPhi = b.CreatePHI(j.valueType_, 2, "call.resolved.join");
      joinPhi->addIncoming(fastResult, fastEndBB);
      joinPhi->addIncoming(dynResult, dynEndBB);
      return joinPhi;
    };

    // The temporaries in flight at a pc die before any scope's defers run, so
    // an instruction that has some unwinds to a prelude of its own that
    // releases them and then continues into the scope chain (the JIT's
    // release_unwind_temps, whose pool this stands in for). Preludes are
    // shared by every instruction with the same scope and the same set, and
    // filled after the walk like the scope pads themselves.
    struct TempPad {
      BasicBlock* bb;
      int32_t scope;
      std::vector<int32_t> temps;
    };
    std::vector<TempPad> temp_pads;
    // Keyed by what the pad releases, not by where it was asked for: two
    // statements abandoning the same temporaries want the same entry.
    std::map<std::pair<int32_t, std::vector<int32_t>>, BasicBlock*> temp_ix;
    auto lpad_for = [&](size_t pc) -> BasicBlock* {
      int32_t k = chunk_innermost_cleanup(c, pc);
      if (k < 0) return nullptr;
      BasicBlock* chain = pads[static_cast<size_t>(k)];
      // Only what this throw abandons — Exec::unwind's own floor.
      int32_t floor = chunk_temp_floor(c, pc);
      std::vector<int32_t> temps;
      for (int32_t s : chunk_unwind_temps_at(c, pc))
        if (s >= floor) temps.push_back(s);
      if (temps.empty()) return chain;
      // This runs per instruction, so the hit path (many pcs share one pad)
      // builds one vector, not two.
      auto key = std::pair{k, std::move(temps)};
      auto it = temp_ix.find(key);
      if (it != temp_ix.end()) return it->second;
      auto* bb = BasicBlock::Create(
          j.ctx_, std::format("vm.temps.{}", temp_pads.size()), fn);
      temp_pads.push_back({bb, k, key.second});
      temp_ix.emplace(std::move(key), bb);
      return bb;
    };

    // A generator body leaves at `pc`, to come back at pc + 1. The resume
    // point re-enters the frame's state that is not in a register: the
    // recursion depth the pads restore to, and the defer marks of the scopes
    // open here, which moved with the defer stack (Exec::gen_rebase_defers).
    // The instruction's `b` register takes whether this resume closes the
    // generator; the exit that follows it is the chunk's own instructions.
    auto gen_suspend = [&](size_t pc) {
      // The compiler's number for this point, which the walk meets in order.
      int64_t k = c.code[pc].c;
      assert(k == static_cast<int64_t>(genSwitch->getNumCases()) + 1);
      b.CreateStore(b.getInt64(k), gen_field(offsetof(JitGenRegs, state)));
      b.CreateRetVoid();
      auto* resumeBB =
          BasicBlock::Create(j.ctx_, std::format("gen.resume.{}", k), fn);
      genSwitch->addCase(b.getInt64(k), resumeBB);
      b.SetInsertPoint(resumeBB);
      if (depthSlot)
        b.CreateStore(
            b.CreateLoad(i64Ty, gen_field(offsetof(JitGenRegs, depth))),
            depthSlot);
      auto* delta = b.CreateLoad(
          i64Ty, gen_field(offsetof(JitGenRegs, defer_delta)), "gen.delta");
      for (int32_t s = chunk_innermost_cleanup(c, pc + 1); s >= 0;) {
        const auto& cu = c.cleanups[static_cast<size_t>(s)];
        if (cu.defer_mark_slot >= 0) {
          auto v = load_slot(cu.defer_mark_slot);
          auto tag = j.extract_tag(v);
          auto data = j.extract_data(v);
          b.CreateStore(
              j.make_value(tag, b.CreateSelect(
                                    b.CreateICmpEQ(tag, b.getInt8(TAG_LONG)),
                                    b.CreateAdd(data, delta), data)),
              slots[cu.defer_mark_slot]);
        }
        if (cu.parent < 0 && cu.site_slot >= 0)
          b.CreateCall(j.module_->getOrInsertFunction(
                           rt::gen_resnap_site, b.getVoidTy(),
                           ptrTy),
                       {slots[cu.site_slot]});
        s = cu.parent;
      }
      b.CreateStore(
          j.make_bool(b.CreateICmpNE(
              b.CreateLoad(i64Ty, gen_field(offsetof(JitGenRegs, closing))),
              b.getInt64(0))),
          slots[c.code[pc].b]);
      // An effect body's suspension has a value, or is where one is thrown.
      if (c.effect != culebra::EffectRole::None && c.code[pc].op == Op::Yield) {
        j.current_lpad_ = lpad_for(pc + 1);
        j.emit_call(j.module_->getOrInsertFunction(rt::gen_answer, b.getVoidTy(),
                                                   ptrTy, ptrTy),
                    {slots[c.code[pc].a], genArg});
      }
      b.CreateBr(blocks.at(static_cast<int32_t>(pc) + 1));
    };

    // Pass 2: linear walk over the instructions. The chunk's position table
    // feeds the JIT's position state, so every emitter that bakes line/col
    // into calls (arith, comparisons, to_bool) attributes exactly as the
    // interp reports.
    //
    // An arith run is walked twice: plain copy first, so its blocks and
    // landing pads land where they would without the run, then the end
    // rewinds into the Float copy, and the second end joins them. Only the
    // head can open a block (no jump lands inside), and the run's ops keep no
    // per-pc state that a second emission would add to (lpad_for caches).
    const auto runs = gen || !optimized ? std::vector<ArithRun>{}
                                        : arith_runs(c, blocks);
    size_t next_run = 0;
    struct Replay {
      const ArithRun* run;
      BasicBlock *fast, *join;
      bool second;
    };
    std::optional<Replay> replay;
    auto mark_version = [&](Instruction* br) {
      br->setMetadata(JIT::kArithVersion, MDNode::get(j.ctx_, {}));
    };
    for (size_t i = 0; i < c.code.size(); ++i) {
      if (replay && i == replay->run->end) {
        if (!JIT::terminator_of(b.GetInsertBlock())) {
          auto* br = b.CreateBr(replay->join);
          if (!replay->second) mark_version(br);
        }
        if (!replay->second) {
          replay->second = true;
          i = replay->run->start;
          b.SetInsertPoint(replay->fast);
        } else {
          b.SetInsertPoint(replay->join);
          replay.reset();
        }
      }
      if (stats) stats->at(op_name(c.code[i].op));
      if (auto it = blocks.find(static_cast<int32_t>(i));
          it != blocks.end() && !(replay && replay->second)) {
        j.close_block(it->second);
        b.SetInsertPoint(it->second);
      }
      if (next_run < runs.size() && runs[next_run].start == i) {
        assert(!replay);  // runs are disjoint
        const ArithRun& run = runs[next_run++];
        auto* fast = BasicBlock::Create(j.ctx_, "arith.float", fn);
        auto* plain = BasicBlock::Create(j.ctx_, "arith.plain", fn);
        auto* join = BasicBlock::Create(j.ctx_, "arith.join", fn);
        llvm::Value* all = nullptr;
        for (int32_t s : run.inputs) {
          auto is = b.CreateICmpEQ(j.extract_tag(load_slot(s)),
                                   b.getInt8(TAG_FLOAT), "arith.is_float");
          all = all ? b.CreateAnd(all, is) : is;
        }
        mark_version(b.CreateCondBr(all, fast, plain));
        b.SetInsertPoint(plain);
        replay = Replay{&run, fast, join, false};
      }
      {
        auto [line, col] = chunk_pos_at(c, i);
        j.current_line_ = static_cast<size_t>(line);
        j.current_column_ = static_cast<size_t>(col);
        di.at(i, line, col);
      }
      j.current_lpad_ = lpad_for(i);
      const auto& in = c.code[i];
      switch (in.op) {
        case Op::LoadConst: {
          const auto& k = c.consts[in.b];
          llvm::Value* v = nullptr;
          switch (k.tag) {
            case TAG_LONG: v = j.make_long(b.getInt64(k.data)); break;
            case TAG_BOOL: v = j.make_bool(b.getInt1(k.data != 0)); break;
            case TAG_NIL: v = j.make_nil(); break;
            case TAG_NO_SELF:  // the unbound sentinel, or how a call is made
              v = j.make_value(b.getInt8(TAG_NO_SELF), b.getInt64(k.data));
              break;
            // "Not supplied", handed to a field-init thunk for a field this
            // constructor takes no argument for (the prologue's own sentinel).
            case TAG_UNFILLED:
              v = j.make_value(b.getInt8(TAG_UNFILLED), b.getInt64(0));
              break;
            case TAG_FLOAT: {
              double d;
              std::memcpy(&d, &k.data, 8);
              v = j.make_float(
                  llvm::ConstantFP::get(b.getDoubleTy(), d));
              break;
            }
            case TAG_STRING: {
              // Re-emit the chunk's string constant as module .rodata (the
              // same layout), so the lowered module owns its bytes.
              v = j.make_string(j.emit_str_literal(
                  _str_sv(reinterpret_cast<const char*>(k.data))));
              break;
            }
            default:
              throw std::runtime_error("vm: unexpected const tag");
          }
          b.CreateStore(v, slots[in.a]);
          break;
        }
        case Op::Move:
          b.CreateStore(load_slot(in.b), slots[in.a]);
          break;
        case Op::MoveRetain:
          b.CreateStore(load_slot(in.b), slots[in.a]);
          j.emit_value_retain(load_slot(in.a));
          break;
        case Op::ReleaseMany:  // a whole ladder, fused by the shape pass
          for (int32_t sl : chunk_release_run(c, in)) {
            j.emit_value_release(load_slot(sl));
            b.CreateStore(j.make_nil(), slots[sl]);
          }
          break;
        case Op::Take:
          b.CreateStore(load_slot(in.b), slots[in.a]);
          b.CreateStore(j.make_nil(), slots[in.b]);
          break;
        case Op::Release:
          j.emit_value_release(load_slot(in.a));
          b.CreateStore(j.make_nil(), slots[in.a]);
          break;
        case Op::Neg:
          b.CreateStore(j.emit_neg_step(load_slot(in.b)), slots[in.a]);
          break;
        case Op::Not: {
          auto t = j.value_to_bool(load_slot(in.b));
          b.CreateStore(j.make_bool(b.CreateNot(t, "not")), slots[in.a]);
          break;
        }
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod: {
          const char* op = arith_symbol(in.op);
          // d=1 (a compound step) picks the in-place `_borrow` twin — the
          // executor's dispatch above and emit_arith_step share the choice.
          auto r = j.emit_arith_step(load_slot(in.b), load_slot(in.c), op,
                                     /*inplace=*/in.d != 0);
          b.CreateStore(r, slots[in.a]);
          break;
        }
        // Operands the slot analysis proved both Float or both Long: the
        // generic op's numeric arm and nothing around it.
        case Op::AddF:
        case Op::SubF:
        case Op::MulF:
        case Op::DivF:
        case Op::ModF:
        case Op::AddL:
        case Op::SubL:
        case Op::MulL:
        case Op::DivL:
        case Op::ModL: {
          const char ope = arith_symbol(untyped_arith(in.op))[0];
          auto l = load_slot(in.b), r = load_slot(in.c);
          b.CreateStore(
              float_arith_op(in.op)
                  ? j.emit_float_arith(ope, j.extract_double(l),
                                       j.extract_double(r))
                  : j.emit_long_arith(ope, j.extract_data(l),
                                      j.extract_data(r)),
              slots[in.a]);
          break;
        }
        case Op::NegF:
          b.CreateStore(j.emit_float_neg(load_slot(in.b)), slots[in.a]);
          break;
        case Op::NegL:
          b.CreateStore(j.emit_long_neg(load_slot(in.b)), slots[in.a]);
          break;
        case Op::Pow: {
          // emit_arith_step's "**" arm, in-place when d=1.
          auto r = j.emit_arith_step(load_slot(in.b), load_slot(in.c), "**",
                                     /*inplace=*/in.d != 0);
          b.CreateStore(r, slots[in.a]);
          break;
        }
        case Op::JumpIfSame: {
          auto cur = load_slot(in.a);
          auto isTensor = b.CreateICmpEQ(j.extract_tag(cur),
                                         b.getInt8(TAG_TENSOR), "same.ten");
          auto sameData = b.CreateICmpEQ(j.extract_data(cur),
                                         j.extract_data(load_slot(in.c)),
                                         "same.data");
          b.CreateCondBr(b.CreateAnd(isTensor, sameData, "same.inplace"),
                         blocks.at(in.b),
                         blocks.at(static_cast<int32_t>(i) + 1));
          break;
        }
        case Op::MatMul: {
          // emit_arith_step's "@" arm has no in-place twin to choose; the
          // `_borrow` one is the VM's, as everywhere else.
          auto r = j.emit_arith_step(load_slot(in.b), load_slot(in.c), "@");
          b.CreateStore(r, slots[in.a]);
          break;
        }
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::Shl:
        case Op::Shr:
        case Op::UShr: {
          const char* op = in.op == Op::BitAnd   ? "&"
                           : in.op == Op::BitOr  ? "|"
                           : in.op == Op::BitXor ? "^"
                           : in.op == Op::Shl    ? "<<"
                           : in.op == Op::UShr   ? ">>>"
                                                 : ">>";
          auto r = j.emit_bitwise_step(load_slot(in.b), load_slot(in.c), op);
          b.CreateStore(r, slots[in.a]);
          break;
        }
        case Op::BitNot:
          b.CreateStore(j.emit_bnot_step(load_slot(in.b)), slots[in.a]);
          break;
        case Op::Eq:
        case Op::Ne:
        case Op::Lt:
        case Op::Le:
        case Op::Gt:
        case Op::Ge: {
          const char* op = in.op == Op::Eq   ? "=="
                           : in.op == Op::Ne ? "!="
                           : in.op == Op::Lt ? "<"
                           : in.op == Op::Le ? "<="
                           : in.op == Op::Gt ? ">"
                                             : ">=";
          auto r = j.emit_comparison_i1(load_slot(in.b), load_slot(in.c), op);
          b.CreateStore(j.make_bool(r), slots[in.a]);
          break;
        }
        case Op::ArrayNew: {
          auto arr = j.emit_call(
              j.module_->getOrInsertFunction(rt::array_new, ptrTy), {},
              "arr");
          b.CreateStore(j.make_array(arr), slots[in.a]);
          break;
        }
        case Op::ArrayAppend: {
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.c);
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::array_set_or_push, b.getVoidTy(), ptrTy, i64Ty,
                  b.getInt8Ty(), i64Ty),
              {arr, b.getInt64(in.b), j.extract_tag(v), j.extract_data(v)});
          b.CreateStore(j.make_nil(), slots[in.c]);
          break;
        }
        case Op::ArrayPush: {
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::array_push, b.getVoidTy(),
                                             ptrTy, b.getInt8Ty(), i64Ty),
              {arr, j.extract_tag(v), j.extract_data(v)});
          b.CreateStore(j.make_nil(), slots[in.b]);
          break;
        }
        case Op::ArrayExtend: {
          // Borrows the source register (compile_array's spread arm); the
          // non-iterable throw unwinds through the region pad with every
          // slot still frame-owned.
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::array_extend, b.getVoidTy(), ptrTy, b.getInt8Ty(),
                  i64Ty, i64Ty, i64Ty),
              {arr, j.extract_tag(v), j.extract_data(v),
               j.current_line_val(), j.current_column_val()});
          break;
        }
        case Op::ArrayResize: {
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto count = j.value_to_long(load_slot(in.b));
          llvm::Value* defTag = b.getInt8(TAG_NIL);
          llvm::Value* defData = b.getInt64(0);
          if (in.c >= 0) {
            auto d = load_slot(in.c);
            defTag = j.extract_tag(d);
            defData = j.extract_data(d);
          }
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::array_resize, b.getVoidTy(), ptrTy, i64Ty,
                  b.getInt8Ty(), i64Ty, i64Ty, i64Ty),
              {arr, count, defTag, defData, j.current_line_val(),
               j.current_column_val()});
          break;
        }
        case Op::TupleNew: {
          auto tup = j.emit_call(
              j.module_->getOrInsertFunction(rt::tuple_new, ptrTy, i64Ty),
              {b.getInt64(in.b)}, "tup");
          b.CreateStore(j.make_tuple(tup), slots[in.a]);
          break;
        }
        case Op::TuplePush: {
          auto tup = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::tuple_push, b.getVoidTy(),
                                             ptrTy, b.getInt8Ty(), i64Ty),
              {tup, j.extract_tag(v), j.extract_data(v)});
          b.CreateStore(j.make_nil(), slots[in.b]);
          break;
        }
        case Op::TupleFromArray: {
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto tup = j.emit_call(
              j.module_->getOrInsertFunction(rt::array_into_tuple, ptrTy,
                                             ptrTy),
              {arr}, "tup");
          b.CreateStore(j.make_tuple(tup), slots[in.a]);
          break;
        }
        case Op::ObjectNew: {
          auto obj = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_new, ptrTy), {},
              "vm.obj");
          b.CreateStore(j.make_object(obj), slots[in.a]);
          break;
        }
        case Op::ObjectNewShaped: {
          const auto& spec = c.object_shape_specs[in.b];
          auto [cacheGlobal, keysArray] = j.build_shape_cache_globals(
              spec.keys, ".obj.shape", j.obj_shape_counter_);
          auto obj = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_new_shaped, ptrTy,
                                             ptrTy, ptrTy, i64Ty),
              {cacheGlobal, keysArray,
               b.getInt64(static_cast<int64_t>(spec.keys.size()))},
              "vm.obj.shaped");
          b.CreateStore(j.make_object(obj), slots[in.a]);
          break;
        }
        case Op::ObjectSet: {
          // object_set consumes the value on every exit, the positionless
          // well-known-contract throw included — pull tag/data into locals
          // and nil the slot BEFORE the call, so a throw into the landing pad
          // never finds a stale value to double-release.
          auto obj = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.b);
          auto vt = j.extract_tag(v);
          auto vd = j.extract_data(v);
          b.CreateStore(j.make_nil(), slots[in.b]);
          auto* nm = reinterpret_cast<const char*>(c.consts[in.c].data);
          auto keyPtr = j.get_or_create_global_str(nm, ".vm.objkey");
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::object_set, b.getVoidTy(), ptrTy, ptrTy, b.getInt1Ty(),
                  b.getInt8Ty(), i64Ty, i64Ty, i64Ty, b.getInt1Ty()),
              {obj, keyPtr, b.getInt1(in.d != 0), vt, vd,
               j.current_line_val(), j.current_column_val(),
               b.getInt1(true)});
          break;
        }
        case Op::SlotInit: {
          // ObjectSet's static-key form: the slot index and the name-keyed
          // checks are both in `d` (Chunk::slot_init_operand). The value is
          // consumed on every exit, so the slot is nil'd first, as above.
          auto obj = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.b);
          auto vt = j.extract_tag(v);
          auto vd = j.extract_data(v);
          b.CreateStore(j.make_nil(), slots[in.b]);
          auto* nm = reinterpret_cast<const char*>(c.consts[in.c].data);
          auto keyPtr = j.get_or_create_global_str(nm, ".vm.objkey");
          auto so = Chunk::decode_slot_init(in.d);
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::object_slot_init, b.getVoidTy(), ptrTy, i64Ty, ptrTy,
                  b.getInt1Ty(), b.getInt8Ty(), i64Ty, b.getInt8Ty()),
              {obj, b.getInt64(so.index), keyPtr, b.getInt1(so.mut), vt, vd,
               b.getInt8(so.key_kind)});
          break;
        }
        case Op::ObjectSetAny: {
          // object_set_any consumes both the key and the value on every
          // exit (including the positionless unhashable/well-known throw)
          // — same pre-nil-before-call reasoning as ObjectSet.
          auto obj = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto k = load_slot(in.b);
          auto kt = j.extract_tag(k);
          auto kd = j.extract_data(k);
          auto v = load_slot(in.c);
          auto vt = j.extract_tag(v);
          auto vd = j.extract_data(v);
          b.CreateStore(j.make_nil(), slots[in.b]);
          b.CreateStore(j.make_nil(), slots[in.c]);
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::object_set_any, b.getVoidTy(), ptrTy, b.getInt8Ty(),
                  i64Ty, b.getInt1Ty(), b.getInt8Ty(), i64Ty, i64Ty, i64Ty,
                  b.getInt1Ty()),
              {obj, kt, kd, b.getInt1(in.d != 0), vt, vd,
               j.current_line_val(), j.current_column_val(),
               b.getInt1(true)});
          break;
        }
        case Op::ObjectMerge: {
          // object_merge borrows the source (retains each copied entry) —
          // the slot keeps its +1, freed later by the statement sweep.
          auto obj = b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          auto v = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::object_merge, b.getVoidTy(), ptrTy, b.getInt8Ty(),
                  i64Ty, i64Ty, i64Ty),
              {obj, j.extract_tag(v), j.extract_data(v),
               j.current_line_val(), j.current_column_val()});
          break;
        }
        case Op::ModReg: {
          auto v = load_slot(in.a);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::module_register,
                                             b.getVoidTy(), ptrTy,
                                             b.getInt8Ty(), i64Ty, ptrTy),
              {vm_str_const(in.b, ".vm.modpath"), j.extract_tag(v),
               j.extract_data(v),
               in.d ? vm_str_const(in.c, ".vm.modexports")
                    : llvm::ConstantPointerNull::get(ptrTy)});
          b.CreateStore(j.make_nil(), slots[in.a]);  // the table took the +1
          break;
        }
        case Op::ModGet: {
          auto [line, col] = chunk_pos_at(c, i);
          auto path = vm_str_const(in.b, ".vm.modpath");
          b.CreateStore(
              j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    j.emit_call(j.module_->getOrInsertFunction(
                                    rt::module_get, b.getVoidTy(), ptrTy,
                                    ptrTy, ptrTy, i64Ty, i64Ty),
                                {path, tag, data, b.getInt64(line),
                                 b.getInt64(col)});
                  },
                  "mod"),
              slots[in.a]);
          break;
        }
        case Op::RangeNew: {
          bool hs = in.c & 1, he = in.c & 2;
          auto res = j.emit_make_range(
              hs ? load_slot(in.b) : nullptr,
              he ? load_slot(in.b + 1) : nullptr, in.c & 4,
              j.extract_data(load_slot(in.b + 2)));
          b.CreateStore(res, slots[in.a]);
          break;
        }
        case Op::ChkLong:
          // value_to_long's error branch is the whole point; the Long
          // payload is discarded.
          j.value_to_long(load_slot(in.a));
          break;
        case Op::ChkNum:
          j.check_num(load_slot(in.a));
          break;
        case Op::NilChk: {
          // emit_nonnull_assert's shape, with the position from the chunk
          // table (the `!!` token's stamp).
          auto isNil = b.CreateICmpEQ(j.extract_tag(load_slot(in.a)),
                                      b.getInt8(TAG_NIL), "vm.nonnull.isnil");
          auto errBB = BasicBlock::Create(j.ctx_, "vm.nonnull.nil", fn);
          auto okBB = BasicBlock::Create(j.ctx_, "vm.nonnull.ok", fn);
          b.CreateCondBr(isNil, errBB, okBB);
          b.SetInsertPoint(errBB);
          j.emit_throw_error("NilError", "`!!` applied to nil",
                             j.current_line_, j.current_column_);
          j.close_block_unreachable();
          b.SetInsertPoint(okBB);
          break;
        }
        case Op::SeqChk: {
          // Array-or-Tuple tag, then the size the pattern asked for. Both
          // arms are pure loads, so this is a plain CondBr — no cleanup, no
          // position: a pattern test cannot throw.
          auto v = load_slot(in.a);
          auto tag = j.extract_tag(v);
          auto sizeBB = BasicBlock::Create(j.ctx_, "vseq.size", fn);
          auto* fall = blocks.at(static_cast<int32_t>(i) + 1);
          b.CreateCondBr(j.emit_is_seq(tag), sizeBB, blocks.at(in.b));
          b.SetInsertPoint(sizeBB);
          auto n = j.emit_array_size(
              b.CreateIntToPtr(j.extract_data(v), ptrTy));
          auto want = b.getInt64(in.c);
          b.CreateCondBr(in.d ? b.CreateICmpSGE(n, want)
                              : b.CreateICmpEQ(n, want),
                         fall, blocks.at(in.b));
          break;
        }
        case Op::SeqGet: {
          // The element is borrowed; the register owns what it holds, so
          // mint the slot's own reference.
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy);
          auto v = j.emit_load_elem(
              j.emit_array_elem_ptr(arr, b.getInt64(in.c)));
          j.emit_value_retain(v);
          b.CreateStore(v, slots[in.a]);
          break;
        }
        case Op::SeqRest: {
          auto arr = b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy);
          auto n = j.emit_array_size(arr);
          auto out = j.emit_call(
              j.module_->getOrInsertFunction(rt::array_slice, ptrTy, ptrTy,
                                             i64Ty, i64Ty),
              {arr, b.getInt64(in.c), b.CreateSub(n, b.getInt64(in.d))},
              "vrest.arr");
          b.CreateStore(j.make_array(out), slots[in.a]);
          break;
        }
        case Op::EnumVariant: {
          auto [line, col] = chunk_pos_at(c, i);
          // Header-backed literals: the variant's name is also the key it is
          // bound under, and a culebra String's length lives in the bytes
          // before the pointer (a bare C global would read garbage there).
          auto name = [&](int32_t k) {
            return j.emit_str_literal(std::string(
                _str_sv(reinterpret_cast<const char*>(c.consts[k].data))));
          };
          auto enum_obj = b.CreateIntToPtr(
              j.extract_data(load_slot(in.a)), ptrTy, "vm.enum.obj");
          j.emit_call(
              j.module_->getOrInsertFunction(rt::enum_define_variant,
                                             b.getVoidTy(), ptrTy, ptrTy, ptrTy,
                                             i64Ty, i64Ty, i64Ty),
              {enum_obj, name(in.c), name(in.d), b.getInt64(in.b),
               b.getInt64(line), b.getInt64(col)});
          break;
        }
        case Op::TypeMatch: {
          auto v = load_slot(in.a);
          auto expected = vm_str_const(in.c, ".vm.tm.name");
          // d: a constructor pattern's head, not a type (Op::TypeMatch).
          auto ok = j.emit_call(
              j.module_->getOrInsertFunction(
                  in.d ? rt::ctor_matches : rt::type_matches, b.getInt1Ty(),
                  b.getInt8Ty(), i64Ty, ptrTy),
              {j.extract_tag(v), j.extract_data(v), expected}, "vm.tm");
          b.CreateCondBr(ok, blocks.at(static_cast<int32_t>(i) + 1),
                         blocks.at(in.b));
          break;
        }
        case Op::DeclMatch: {
          auto v = load_slot(in.a);
          auto ok = j.emit_call(
              j.module_->getOrInsertFunction(rt::is_of_decl, b.getInt1Ty(),
                                             b.getInt8Ty(), i64Ty, ptrTy,
                                             i64Ty),
              {j.extract_tag(v), j.extract_data(v), j.class_decl_slot(in.c),
               b.getInt64(in.d)},
              "vm.decl.match");
          b.CreateCondBr(ok, blocks.at(static_cast<int32_t>(i) + 1),
                         blocks.at(in.b));
          break;
        }
        case Op::ObjGet: {
          auto v = load_slot(in.c);
          auto key = j.emit_str_literal(
              _str_sv(reinterpret_cast<const char*>(c.consts[in.d].data)));
          auto isObj = b.CreateICmpEQ(j.extract_tag(v),
                                      b.getInt8(TAG_OBJECT), "vobj.is_obj");
          auto hasBB = BasicBlock::Create(j.ctx_, "vobj.has", fn);
          auto getBB = BasicBlock::Create(j.ctx_, "vobj.get", fn);
          b.CreateCondBr(isObj, hasBB, blocks.at(in.b));
          b.SetInsertPoint(hasBB);
          auto obj = b.CreateIntToPtr(j.extract_data(v), ptrTy);
          auto [line, col] = chunk_pos_at(c, i);
          auto has = j.emit_call(
              j.module_->getOrInsertFunction(rt::pattern_has, b.getInt1Ty(),
                                             ptrTy, ptrTy, i64Ty, i64Ty),
              {obj, key, b.getInt64(line), b.getInt64(col)}, "vobj.hit");
          b.CreateCondBr(has, getBB, blocks.at(in.b));
          b.SetInsertPoint(getBB);
          auto got = j.with_call_out(
              [&](llvm::Value* tag, llvm::Value* data) {
                j.emit_call(j.module_->getOrInsertFunction(
                                rt::object_get, b.getVoidTy(), ptrTy, ptrTy,
                                ptrTy, ptrTy),
                            {obj, key, tag, data});
              },
              "vobj");
          j.emit_value_retain(got);  // object_get borrows the slot
          b.CreateStore(got, slots[in.a]);
          b.CreateBr(blocks.at(static_cast<int32_t>(i) + 1));
          break;
        }
        case Op::ObjPlain: {
          auto v = load_slot(in.c);
          auto isObj = b.CreateICmpEQ(j.extract_tag(v),
                                      b.getInt8(TAG_OBJECT), "vplain.is_obj");
          auto callBB = BasicBlock::Create(j.ctx_, "vplain.call", fn);
          b.CreateCondBr(isObj, callBB, blocks.at(in.b));
          b.SetInsertPoint(callBB);
          auto obj = b.CreateIntToPtr(j.extract_data(v), ptrTy);
          auto plain = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_is_plain,
                                             b.getInt1Ty(), ptrTy),
              {obj}, "vplain.hit");
          b.CreateCondBr(plain, blocks.at(static_cast<int32_t>(i) + 1),
                         blocks.at(in.b));
          break;
        }
        case Op::ObjRest: {
          auto obj = b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy);
          auto rest = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_rest, ptrTy, ptrTy,
                                             ptrTy),
              {obj, vm_str_const(in.d, ".vm.objrest.keys")}, "vrest.obj");
          b.CreateStore(j.make_object(rest), slots[in.a]);
          break;
        }
        case Op::DestrErr: {
          auto [line, col] = chunk_pos_at(c, i);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::destructure_mismatch,
                                             b.getVoidTy(), i64Ty, i64Ty),
              {b.getInt64(line), b.getInt64(col)});
          j.close_block_unreachable();
          break;
        }
        case Op::Index:
        case Op::IndexWr: {
          // The result is +1 on both arms. IndexWr, the read under
          // `a[i] op= v`, takes an Array only.
          const bool wr = in.op == Op::IndexWr;
          auto recv = load_slot(in.b);
          auto key = load_slot(in.c);
          auto seqBB = BasicBlock::Create(j.ctx_, "vidx.seq", fn);
          auto genBB = BasicBlock::Create(j.ctx_, "vidx.generic", fn);
          auto mergeBB = BasicBlock::Create(j.ctx_, "vidx.merge", fn);
          // An Array (or, read as a value, a Tuple) by a Long: the element
          // read inline. Nothing here consumes an operand, so the registers
          // need no minted +1s.
          auto recvTag = j.extract_tag(recv);
          auto isSeq = wr ? b.CreateICmpEQ(recvTag, b.getInt8(TAG_ARRAY))
                          : j.emit_is_seq(recvTag);
          auto isLong = b.CreateICmpEQ(j.extract_tag(key),
                                       b.getInt8(TAG_LONG), "vidx.is_long");
          b.CreateCondBr(b.CreateAnd(isSeq, isLong), seqBB, genBB);
          b.SetInsertPoint(seqBB);
          auto arrPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          auto v = j.emit_load_elem(
              j.emit_array_elem_ptr(arrPtr, j.extract_data(key)));
          j.emit_value_retain(v);
          b.CreateStore(v, slots[in.a]);
          b.CreateBr(mergeBB);
          // Everything else is the executor's rule, out of line: a slice,
          // an Object's lookup (its `__index__` included), the type errors.
          // It borrows both operands, so the registers keep owning them on
          // the throw edge, and the scope's ladder releases them there.
          b.SetInsertPoint(genBB);
          b.CreateStore(
              j.emit_value_call(
                  j.module_->getOrInsertFunction(
                      rt::index_get, j.valueType_, b.getInt8Ty(), i64Ty,
                      b.getInt8Ty(), i64Ty, b.getInt1Ty(), i64Ty, i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(key), j.extract_data(key), b.getInt1(wr),
                   j.current_line_val(), j.current_column_val()},
                  "idx"),
              slots[in.a]);
          b.CreateBr(mergeBB);
          b.SetInsertPoint(mergeBB);
          break;
        }
        case Op::PropVal:
        case Op::PropRaw: {
          // The JIT's own emitters, so the resolve, the inline cache and
          // the `self` binding are the same IR a `x.name` read compiles to.
          std::string key(_str_sv(c.prop_sites[in.c].key));
          auto recv = load_slot(in.b);
          if (in.op == Op::PropVal && in.d == 0) {
            b.CreateStore(j.emit_property_value(recv, key), slots[in.a]);
            break;
          }
          // own_receiver=false: the register keeps its +1 across the read,
          // and the handler ladder is its sole releaser on a throw edge.
          auto view = j.emit_property_get(recv, key, /*own_receiver=*/false,
                                          /*as_callee=*/in.op == Op::PropRaw);
          if (in.op == Op::PropRaw) {
            // A borrowed object-slot view, which the register must own — except
            // for the three introspection names, whose fn_mode merge hands back
            // a +1 on every arm already.
            if (!fn_introspection_name(key)) j.emit_value_retain(view);
            b.CreateStore(view, slots[in.a]);
          } else {
            // The compiler answered this read's tag from the receiver's
            // declared class (Compiler::declared_read_tag): the field is
            // declared, its type is checked on every write, and the frame
            // only reached here because the entry check accepted an instance
            // of that class. Verified before the value is formed, where the
            // executor verifies it; what agrees is a scalar, with nothing to
            // bind or retain.
            b.CreateStore(
                j.emit_field_type_guard(view, static_cast<int8_t>(in.d), key),
                slots[in.a]);
          }
          break;
        }
        case Op::HasProp: {
          // The UFCS gate — has_prop_apply's twin, term for term: the baked
          // tag mask, then an Object receiver's own probe. It reads a
          // concrete slot where interp's receiver_has_property also honours a
          // trait default; a built-in name reaches this gate only after the
          // user-method arm has declined, which is what makes the two agree.
          std::string key(_str_sv(
              reinterpret_cast<const char*>(c.consts[in.c].data)));
          auto recv = load_slot(in.b);
          auto tagv = j.extract_tag(recv);
          llvm::Value* stat = b.getFalse();
          for (int8_t t = 0; t < 16; ++t)
            if (bmeth_receiver_ok(static_cast<BRecvMask>(in.d & 0xFFFF), t))
              stat = b.CreateOr(stat, b.CreateICmpEQ(tagv, b.getInt8(t)));
          auto entryBB = b.GetInsertBlock();
          auto objBB = BasicBlock::Create(j.ctx_, "vhp.obj", fn);
          auto contBB = BasicBlock::Create(j.ctx_, "vhp.cont", fn);
          b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_OBJECT)), objBB,
                         contBB);
          b.SetInsertPoint(objBB);
          llvm::Value* objHit = j.emit_receiver_resolves_method(recv, key);
          auto* objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          if (in.d & kHasPropIterBit)
            objHit = b.CreateOr(objHit, j.emit_is_sequence_object(objPtr));
          // A name only a non-sequence Object resolves (`size`).
          if (in.d & kHasPropPlainObjBit)
            objHit =
                b.CreateOr(objHit, b.CreateNot(j.emit_is_sequence_object(objPtr)));
          auto objEnd = b.GetInsertBlock();
          b.CreateBr(contBB);
          b.SetInsertPoint(contBB);
          auto objPhi = b.CreatePHI(b.getInt1Ty(), 2, "vhp.obj.hit");
          objPhi->addIncoming(b.getFalse(), entryBB);
          objPhi->addIncoming(objHit, objEnd);
          b.CreateStore(j.make_bool(b.CreateOr(stat, objPhi)), slots[in.a]);
          break;
        }
        case Op::Drop: {
          // The at-most-once guard, borrowing the receiver: the register
          // holding it keeps owning it.
          auto recv = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::explicit_drop, b.getVoidTy(),
                                             b.getInt8Ty(), i64Ty),
              {j.extract_tag(recv), j.extract_data(recv)});
          b.CreateStore(j.make_nil(), slots[in.a]);
          break;
        }
        case Op::UfcsTakes: {
          // The candidate's half of the UFCS gate, asked of the runtime: the
          // answer is in the closure's metadata (or a multimethod's table).
          auto cand = load_slot(in.b);
          auto recv = load_slot(in.c);
          b.CreateStore(
              j.make_bool(j.emit_call(
                  j.module_->getOrInsertFunction(rt::ufcs_takes, b.getInt1Ty(),
                                                 b.getInt8Ty(), i64Ty,
                                                 b.getInt8Ty(), i64Ty),
                  {j.extract_tag(cand), j.extract_data(cand),
                   j.extract_tag(recv), j.extract_data(recv)},
                  "vut.takes")),
              slots[in.a]);
          break;
        }
        case Op::DropChk: {
          auto recv = load_slot(in.b);
          b.CreateStore(
              j.make_bool(j.emit_call(
                  j.module_->getOrInsertFunction(rt::takes_drop_guard,
                                                 b.getInt1Ty(), b.getInt8Ty(),
                                                 i64Ty, b.getInt1Ty()),
                  {j.extract_tag(recv), j.extract_data(recv),
                   b.getInt1(in.c != 0)},
                  "vdc.guard")),
              slots[in.a]);
          break;
        }
        case Op::ClsParamsChk: {
          // compile_class_parameters_call's `useAuto`: an Object carrying a
          // `class` tag and resolving no `parameters` of its own.
          auto recv = load_slot(in.b);
          auto entryBB = b.GetInsertBlock();
          auto objBB = BasicBlock::Create(j.ctx_, "vcp.obj", fn);
          auto contBB = BasicBlock::Create(j.ctx_, "vcp.cont", fn);
          b.CreateCondBr(
              b.CreateICmpEQ(j.extract_tag(recv), b.getInt8(TAG_OBJECT)), objBB,
              contBB);
          b.SetInsertPoint(objBB);
          auto objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          auto hasClass = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_is_instance,
                                             b.getInt1Ty(), ptrTy),
              {objPtr}, "vcp.has.class");
          auto hasUser = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_has_or_trait_default,
                                             b.getInt1Ty(), ptrTy, ptrTy),
              {objPtr, j.get_or_create_global_str("parameters", ".vcp.pk")},
              "vcp.has.user");
          auto useAuto = b.CreateAnd(hasClass, b.CreateNot(hasUser));
          auto objEnd2 = b.GetInsertBlock();
          b.CreateBr(contBB);
          b.SetInsertPoint(contBB);
          auto phi = b.CreatePHI(b.getInt1Ty(), 2, "vcp.auto");
          phi->addIncoming(b.getFalse(), entryBB);
          phi->addIncoming(useAuto, objEnd2);
          b.CreateStore(j.make_bool(phi), slots[in.a]);
          break;
        }
        case Op::ClsParamsWalk:
          b.CreateStore(
              j.emit_value_call(
                  j.module_->getOrInsertFunction(rt::class_parameters_walk,
                                                 j.valueType_, ptrTy),
                  {b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy)},
                  "vcp.walk"),
              slots[in.a]);
          break;
        case Op::MethGate: {
          // checkBB then the receiver gate, in compile_user_method_over_
          // builtin's order, with the JIT's own property emitter.
          std::string key(_str_sv(
              c.prop_sites[in.c].key));
          const BMethSpec& gate = bmeth_specs()[in.d];
          auto id = gate.id;
          auto recv = load_slot(in.b);
          auto tag = j.extract_tag(recv);
          b.CreateStore(j.make_no_self(), slots[in.a]);
          auto objBB = BasicBlock::Create(j.ctx_, "vbm.obj", fn);
          auto gateBB = BasicBlock::Create(j.ctx_, "vbm.gate", fn);
          auto userBB = BasicBlock::Create(j.ctx_, "vbm.user", fn);
          auto contBB = BasicBlock::Create(j.ctx_, "vbm.cont", fn);
          b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_OBJECT)), objBB,
                         gateBB);

          b.SetInsertPoint(objBB);
          // own_receiver=false: the register keeps its +1 across the read.
          auto view = j.emit_property_get(recv, key);
          // The user's own: a Function, an own slot, or (dict builtins) a
          // Shared view. The scan and the call run only when the cheaper
          // tests miss, so a user method reaches userBB with neither.
          auto orUser = [&](llvm::Value* c) {
            auto next = BasicBlock::Create(j.ctx_, "vbm.next", fn);
            b.CreateCondBr(c, userBB, next);
            b.SetInsertPoint(next);
          };
          orUser(b.CreateICmpEQ(j.extract_tag(view), b.getInt8(TAG_FUNC)));
          orUser(j.emit_has_own_field(recv, key));
          if (culebra::is_object_builtin_method_name(key)) {
            // A Shared view carries no dict builtins: every name it lacks is
            // a frozen-tree read, not the dict table's.
            orUser(b.CreateICmpNE(
                j.emit_call(j.module_->getFunction(rt::is_shared_val),
                            {j.extract_data(recv)}, "vbm.isview"),
                b.getInt8(0)));
          }
          b.CreateBr(gateBB);

          b.SetInsertPoint(userBB);
          j.emit_value_retain(view);  // the slot owns what it holds
          b.CreateStore(view, slots[in.a]);
          b.CreateBr(contBB);

          b.SetInsertPoint(gateBB);
          auto mask = gate.recv;
          // The gate-passing edges land here first when this call publishes
          // its own position (see bmeth_publishes_call_pos) — the user arm
          // above must not, since its callee publishes its own call site.
          auto okBB = bmeth_publishes_call_pos(id)
                          ? BasicBlock::Create(j.ctx_, "vbm.pubpos", fn)
                          : contBB;
          if (mask == kRecvAny) {
            b.CreateBr(okBB);  // no gate: every receiver resolves the name
          } else {
            auto badBB = BasicBlock::Create(j.ctx_, "vbm.rcverr", fn);
            // An iterator-protocol name resolves on an Object only when the
            // object carries the protocol; a plain dict merely lacks it.
            llvm::BasicBlock* shapeBB = okBB;
            if ((gate.obj_iter_shaped || gate.obj_plain_only) &&
                bmeth_receiver_ok(mask, TAG_OBJECT))
              shapeBB = BasicBlock::Create(j.ctx_, "vbm.itershape", fn);
            auto sw = b.CreateSwitch(tag, badBB, std::popcount(mask));
            for (int8_t t = 0; t < 16; ++t)
              if (bmeth_receiver_ok(mask, t))
                sw->addCase(b.getInt8(t), t == TAG_OBJECT ? shapeBB : okBB);
            if (shapeBB != okBB) {
              b.SetInsertPoint(shapeBB);
              auto* objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
              if (gate.obj_plain_only)
                // The inverse: a sequence (iterator or Range) lacks the name.
                b.CreateCondBr(j.emit_is_sequence_object(objPtr), badBB, okBB);
              else
                b.CreateCondBr(j.emit_is_sequence_object(objPtr), okBB, badBB);
            }
            // A scalar receiver fails here and now; anything else only lacks
            // the method, which BMeth reports once the arguments have run.
            b.SetInsertPoint(badBB);
            auto scalarBB = BasicBlock::Create(j.ctx_, "vbm.scalar", fn);
            auto missBB = BasicBlock::Create(j.ctx_, "vbm.miss", fn);
            b.CreateCondBr(j.emit_is_scalar_tag(tag), scalarBB, missBB);
            b.SetInsertPoint(scalarBB);
            j.emit_method_not_callable(j.current_line_val(),
                                       j.current_column_val(),
                                       b.getInt8(TAG_NIL), key.c_str(), recv);
            b.CreateUnreachable();
            b.SetInsertPoint(missBB);
            b.CreateStore(j.make_value(b.getInt8(TAG_NO_SELF),
                                       b.getInt64(kBMethGateMiss)),
                          slots[in.a]);
            b.CreateBr(contBB);
          }
          if (okBB != contBB) {
            b.SetInsertPoint(okBB);
            j.emit_set_op_pos();
            b.CreateBr(contBB);
          }

          b.SetInsertPoint(contBB);
          break;
        }
        case Op::CbType: {
          auto [line, col] = chunk_pos_at(c, i);
          auto gate = load_slot(in.b);
          auto chkBB = BasicBlock::Create(j.ctx_, "vbm.cb.chk", fn);
          auto contBB = BasicBlock::Create(j.ctx_, "vbm.cb.cont", fn);
          b.CreateCondBr(
              b.CreateAnd(
                  b.CreateICmpEQ(j.extract_tag(gate), b.getInt8(TAG_NO_SELF)),
                  b.CreateICmpEQ(j.extract_data(gate),
                                 b.getInt64(kBMethGateBuiltin))),
              chkBB, contBB);
          b.SetInsertPoint(chkBB);
          // Same two calls the executor makes: publish the argument's site
          // (the helper's throw reads it), then check the declared type.
          j.emit_call(j.module_->getFunction(rt::set_callback_arg_site),
                      {b.getInt64(line), b.getInt64(col)});
          auto cb = load_slot(in.a);
          j.emit_call(j.module_->getFunction(rt::check_callback_type),
                      {j.extract_tag(cb), j.extract_data(cb),
                       vm_str_const(in.c, ".cb.param")});
          b.CreateBr(contBB);
          b.SetInsertPoint(contBB);
          break;
        }
        case Op::ArityChk: {
          // One arm per receiver tag the rival arity resolves on — the
          // message is a compile-time fact of (tag, shape), so only the
          // iterator-shape probe survives into the IR.
          const BMethSpec& spec = bmeth_specs()[in.c];
          auto [line, col] = chunk_pos_at(c, i);
          auto gate = load_slot(in.a);
          auto recv = load_slot(in.a + 1);
          auto contBB = BasicBlock::Create(j.ctx_, "vbm.ar.cont", fn);
          auto missBB = BasicBlock::Create(j.ctx_, "vbm.ar.miss", fn);
          b.CreateCondBr(
              b.CreateAnd(
                  b.CreateICmpEQ(j.extract_tag(gate), b.getInt8(TAG_NO_SELF)),
                  b.CreateICmpEQ(j.extract_data(gate),
                                 b.getInt64(kBMethGateMiss))),
              missBB, contBB);
          auto throw_msg = [&](const std::string& msg) {
            j.emit_throw_error("ArityError", msg, line, col);
            j.close_block_unreachable();
          };
          std::vector<std::pair<int8_t, llvm::BasicBlock*>> arms;
          for (int8_t t = 0; t < 16; ++t) {
            auto plain = bmeth_rival_arity_message(spec, t, false);
            auto shaped = bmeth_rival_arity_message(spec, t, true);
            if (plain.empty() && shaped.empty()) continue;
            auto armBB = BasicBlock::Create(j.ctx_, "vbm.ar.t", fn);
            arms.emplace_back(t, armBB);
            b.SetInsertPoint(armBB);
            if (t != TAG_OBJECT || plain == shaped) {
              throw_msg(plain.empty() ? shaped : plain);
              continue;
            }
            auto shapedBB = BasicBlock::Create(j.ctx_, "vbm.ar.shaped", fn);
            auto plainBB = BasicBlock::Create(j.ctx_, "vbm.ar.plain", fn);
            b.CreateCondBr(j.emit_is_sequence_object(b.CreateIntToPtr(
                               j.extract_data(recv), ptrTy)),
                           shapedBB, plainBB);
            b.SetInsertPoint(shapedBB);
            if (shaped.empty()) b.CreateBr(contBB); else throw_msg(shaped);
            b.SetInsertPoint(plainBB);
            if (plain.empty()) b.CreateBr(contBB); else throw_msg(plain);
          }
          b.SetInsertPoint(missBB);
          auto sw = b.CreateSwitch(j.extract_tag(recv), contBB,
                                   static_cast<unsigned>(arms.size()));
          for (auto& [t, armBB] : arms) sw->addCase(b.getInt8(t), armBB);
          b.SetInsertPoint(contBB);
          break;
        }
        case Op::ChkParam: {
          const BMethSpec& spec = bmeth_specs()[in.c];
          auto kind = spec.params[in.d];
          auto gate = load_slot(in.b);
          auto gateOkBB = BasicBlock::Create(j.ctx_, "vbm.chk.gate", fn);
          auto chkBB = BasicBlock::Create(j.ctx_, "vbm.chk", fn);
          auto errBB = BasicBlock::Create(j.ctx_, "vbm.chk.err", fn);
          auto contBB = BasicBlock::Create(j.ctx_, "vbm.chk.cont", fn);
          // A user method shadowing the built-in binds by its own signature,
          // and a miss binds nothing at all.
          b.CreateCondBr(
              b.CreateAnd(
                  b.CreateICmpEQ(j.extract_tag(gate), b.getInt8(TAG_NO_SELF)),
                  b.CreateICmpEQ(j.extract_data(gate),
                                 b.getInt64(kBMethGateBuiltin))),
              gateOkBB, contBB);
          b.SetInsertPoint(gateOkBB);
          // A per-arm parameter is only declared on some receivers; regs[b+1]
          // is the receiver (BMeth's own layout), so the arm decides here.
          if (spec.param_when[in.d] == 0) {
            b.CreateBr(chkBB);
          } else {
            auto mask = spec.param_when[in.d];
            auto sw = b.CreateSwitch(j.extract_tag(load_slot(in.b + 1)), contBB,
                                     std::popcount(mask));
            for (int8_t t = 0; t < 16; ++t)
              if (bmeth_receiver_ok(mask, t)) sw->addCase(b.getInt8(t), chkBB);
          }
          b.SetInsertPoint(chkBB);
          // The accepted tags inline, like the JIT arms' own gates — see
          // bmeth_param_ok for why the runtime check can't stand alone.
          auto argTag = j.extract_tag(load_slot(in.a));
          // The same tag set the executor tests, walked bit by bit — see
          // bmeth_param_tags. `Any` emits no ChkParam at all, so the mask
          // here always names a real set.
          llvm::Value* ok = b.getFalse();
          auto tags = bmeth_param_tags(kind);
          for (int8_t t = 0; t < 16; ++t)
            if (bmeth_receiver_ok(tags, t))
              ok = b.CreateOr(ok, b.CreateICmpEQ(argTag, b.getInt8(t)));
          b.CreateCondBr(ok, contBB, errBB);
          b.SetInsertPoint(errBB);
          auto [line, col] = chunk_pos_at(c, i);
          j.emit_throw_error("TypeError", bmeth_param_message(spec, in.d), line,
                             col);
          j.close_block_unreachable();
          b.SetInsertPoint(contBB);
          break;
        }
        case Op::BMeth: {
          auto [line, col] = chunk_pos_at(c, i);
          const BMethSpec& spec = bmeth_specs()[in.c];
          auto gate = load_slot(in.b);
          auto userBB = BasicBlock::Create(j.ctx_, "vbm.call", fn);
          auto biBB = BasicBlock::Create(j.ctx_, "vbm.builtin", fn);
          auto sentBB = BasicBlock::Create(j.ctx_, "vbm.sentinel", fn);
          auto missBB = BasicBlock::Create(j.ctx_, "vbm.missfail", fn);
          auto mergeBB = BasicBlock::Create(j.ctx_, "vbm.merge", fn);
          b.CreateCondBr(
              b.CreateICmpEQ(j.extract_tag(gate), b.getInt8(TAG_NO_SELF)),
              sentBB, userBB);

          // The receiver resolved no method at all: MethGate deferred that to
          // here so the arguments run first, as the interp's order has them.
          b.SetInsertPoint(sentBB);
          b.CreateCondBr(b.CreateICmpEQ(j.extract_data(gate),
                                        b.getInt64(kBMethGateMiss)),
                         missBB, biBB);
          b.SetInsertPoint(missBB);
          j.emit_method_not_callable(
              j.current_line_val(), j.current_column_val(),
              b.getInt8(TAG_NIL), chunk_call_name_at(c, i),
              load_slot(in.b + 1));
          b.CreateUnreachable();

          b.SetInsertPoint(userBB);
          // The shadowing user method: CallM's hand-off, one slot over.
          b.CreateStore(emit_invoke(gate, in.b + 1, in.b + 2, spec.argc, line, col,
                                    chunk_argpos_at(c, i)),
                        slots[in.a]);
          b.CreateBr(mergeBB);

          b.SetInsertPoint(biBB);
          j.emit_set_op_pos();  // the entry site of a dunder the built-in calls
          // Receiver and arguments stay slot-owned (borrowed by the built-in),
          // so nothing here consumes a slot and the ladder keeps releasing
          // them; the result is a fresh +1.
          auto recv = load_slot(in.b + 1);
          llvm::SmallVector<llvm::Value*, 2> argv;
          for (int32_t k = 0; k < spec.nargs; ++k)
            argv.push_back(load_slot(in.b + 2 + k));
          auto arg = [&](int32_t k) { return argv[k]; };
          auto arr = [&] {
            return b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          };
          // A keyword-only slot as the helper's `bool`: the type check ran
          // before the call, so the payload is the Bool's own bit.
          auto kw_flag = [&](int32_t k) {
            return b.CreateICmpNE(j.extract_data(arg(k)), b.getInt64(0),
                                  "vbm.kw");
          };
          // A non-Function callback reports at its own argument: publish the
          // site the runtime helper's check reads.
          if (int8_t cb = bmeth_callback_arg(spec); cb >= 0) {
            if (const auto* ap = chunk_argpos_at(c, i);
                ap && cb < static_cast<int8_t>(ap->size()))
              j.emit_call(
                  j.module_->getOrInsertFunction(rt::set_callback_arg_site,
                                                 b.getVoidTy(), i64Ty, i64Ty),
                  {b.getInt64((*ap)[cb] >> 32),
                   b.getInt64((*ap)[cb] & 0xffffffff)});
          }
          // The consuming built-ins take the arguments off the registers
          // before the call, so the helper is their only owner from there on.
          if (bmeth_consumes_args(spec.id))
            for (int32_t k = 0; k < spec.nargs; ++k)
              b.CreateStore(j.make_nil(), slots[in.b + 2 + k]);
          auto cstr = [&](llvm::Value* v) {
            return j.emit_call(j.module_->getFunction(rt::strlike_to_cstr),
                               {j.extract_tag(v), j.extract_data(v)}, "vbm.s");
          };
          auto str_fn = [&](const char* rt_name,
                            llvm::ArrayRef<llvm::Value*> a) {
            return j.make_string(
                j.emit_call(j.module_->getFunction(rt_name), a, "vbm.r"));
          };
          // sum/product/min/max/tensor_reduce_all return %Value by the
          // struct-return convention emit_value_call matches (see its own
          // comment) — a bare emit_call would read the wrong registers.
          auto val_fn = [&](const char* rt_name,
                            llvm::ArrayRef<llvm::Value*> a) {
            return j.emit_value_call(j.module_->getFunction(rt_name), a,
                                     "vbm.r");
          };
          llvm::Value* res = nullptr;
          switch (spec.id) {
            case BMeth::Size:
              res = j.make_long(j.emit_size_probe(recv, j.extract_tag(recv),
                                                  "vbm.size"));
              break;
            case BMeth::Empty:
              res = j.make_bool(b.CreateICmpEQ(
                  j.emit_size_probe(recv, j.extract_tag(recv), "vbm.empty"),
                  b.getInt64(0)));
              break;
            case BMeth::Presence: {
              // Non-empty yields the receiver retained — a second owner is
              // handing it out; empty yields nil.
              auto size =
                  j.emit_size_probe(recv, j.extract_tag(recv), "vbm.presence");
              auto emptyBB = BasicBlock::Create(j.ctx_, "vbm.pres.e", fn);
              auto fullBB = BasicBlock::Create(j.ctx_, "vbm.pres.f", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.pres.j", fn);
              // Entry-block alloca: this arm can sit inside a loop body.
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.pres");
              b.CreateCondBr(b.CreateICmpEQ(size, b.getInt64(0)), emptyBB,
                             fullBB);
              b.SetInsertPoint(emptyBB);
              b.CreateStore(j.make_nil(), out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(fullBB);
              auto kept = load_slot(in.b + 1);
              j.emit_value_retain(kept);
              b.CreateStore(kept, out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Upper: res = str_fn(rt::str_upper, {cstr(recv)}); break;
            case BMeth::Lower: res = str_fn(rt::str_lower, {cstr(recv)}); break;
            case BMeth::Capitalize:
              res = str_fn(rt::str_capitalize, {cstr(recv)});
              break;
            case BMeth::Trim: res = str_fn(rt::str_trim, {cstr(recv)}); break;
            case BMeth::Lines:
              res = j.make_array(j.emit_call(
                  j.module_->getFunction(rt::str_lines), {cstr(recv)}, "vbm.l"));
              break;
            case BMeth::View:
              res = j.make_stringview(j.emit_call(
                  j.module_->getFunction(rt::strlike_view),
                  {j.extract_tag(recv), j.extract_data(recv)}, "vbm.v"));
              break;
            case BMeth::Repeat:
              res = str_fn(rt::str_repeat,
                           {cstr(recv), j.extract_data(arg(0)),
                            b.getInt64(line), b.getInt64(col)});
              break;
            case BMeth::Truncate:
              res = str_fn(rt::str_truncate,
                           {cstr(recv), j.extract_data(arg(0)), cstr(arg(1)),
                            b.getInt64(line), b.getInt64(col)});
              break;
            case BMeth::TrimStart:
              res = str_fn(rt::str_trim_start, {cstr(recv), cstr(arg(0))});
              break;
            case BMeth::TrimEnd:
              res = str_fn(rt::str_trim_end, {cstr(recv), cstr(arg(0))});
              break;
            case BMeth::Tr:
              res = str_fn(rt::str_tr,
                           {cstr(recv), cstr(arg(0)), cstr(arg(1))});
              break;
            case BMeth::Split:
              res = j.make_array(j.emit_call(
                  j.module_->getFunction(rt::str_split),
                  {cstr(recv), cstr(arg(0)), j.extract_data(arg(1)),
                   b.getInt1(false), j.current_line_val(),
                   j.current_column_val()},
                  "vbm.sp"));
              break;
            case BMeth::StartsWith:
            case BMeth::EndsWith:
              // The predicates are declared i1-returning, so the result
              // rides straight into the Bool (the AST arms' own shape).
              res = j.make_bool(j.emit_call(
                  j.module_->getFunction(
                      spec.id == BMeth::StartsWith
                          ? rt::str_starts_with
                          : rt::str_ends_with),
                  {cstr(recv), cstr(arg(0))}, "vbm.p"));
              break;
            case BMeth::Push:
              j.emit_call(
                  j.module_->getOrInsertFunction(rt::array_push, b.getVoidTy(),
                                                 ptrTy, b.getInt8Ty(), i64Ty),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0))});
              res = j.make_nil();
              break;
            case BMeth::Insert:
              j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::array_insert, b.getVoidTy(), ptrTy, i64Ty,
                      b.getInt8Ty(), i64Ty, i64Ty, i64Ty),
                  {arr(), j.extract_data(arg(0)), j.extract_tag(arg(1)),
                   j.extract_data(arg(1)), b.getInt64(line),
                   b.getInt64(col)});
              res = j.make_nil();
              break;
            case BMeth::Extend:
              j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::array_extend, b.getVoidTy(), ptrTy, b.getInt8Ty(),
                      i64Ty, i64Ty, i64Ty),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(line), b.getInt64(col)});
              res = j.make_nil();
              break;
            case BMeth::Reversed:
              res = j.make_array(j.emit_call(
                  j.module_->getOrInsertFunction(rt::array_reversed, ptrTy,
                                                 ptrTy),
                  {arr()}, "vbm.rvd"));
              break;
            case BMeth::Clear:
              j.emit_call(j.module_->getOrInsertFunction(
                              rt::array_clear, b.getVoidTy(), ptrTy),
                          {arr()});
              res = j.make_nil();
              break;
            case BMeth::Reverse:
            case BMeth::IndexOfFrom:
            case BMeth::IndexOf:
            case BMeth::LastIndexOf: {
              // Two receivers under one name: the Array arm and the String
              // arm, joined through an entry-block alloca like the other
              // polymorphic ones. String/StringView is the default, which is
              // how the executor reads it too.
              bool is_rev = spec.id == BMeth::Reverse;
              bool is_last = spec.id == BMeth::LastIndexOf;
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.rio");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.rio.arr", fn);
              auto strBB = BasicBlock::Create(j.ctx_, "vbm.rio.str", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.rio.join", fn);
              auto sw = b.CreateSwitch(j.extract_tag(recv), strBB, 1);
              sw->addCase(b.getInt8(TAG_ARRAY), arrBB);
              b.SetInsertPoint(arrBB);
              if (is_rev) {
                j.emit_call(j.module_->getOrInsertFunction(
                                rt::array_reverse, b.getVoidTy(), ptrTy),
                            {arr()});
                b.CreateStore(j.make_nil(), out);
              } else {
                // A too-deep element raises a positionless ValueError from
                // the compare.
                j.emit_set_op_pos();
                b.CreateStore(
                    j.make_long(j.emit_call(
                        j.module_->getOrInsertFunction(
                            is_last ? rt::array_last_index_of
                                    : rt::array_index_of,
                            i64Ty, ptrTy, b.getInt8Ty(), i64Ty),
                        {arr(), j.extract_tag(arg(0)),
                         j.extract_data(arg(0))},
                        "vbm.iof")),
                    out);
              }
              b.CreateBr(joinBB);
              b.SetInsertPoint(strBB);
              if (is_rev) {
                b.CreateStore(
                    j.make_string(j.emit_call(
                        j.module_->getFunction(rt::str_reverse), {cstr(recv)},
                        "vbm.srev")),
                    out);
              } else if (is_last) {
                b.CreateStore(
                    j.make_long(j.emit_call(
                        j.module_->getFunction(rt::str_last_index_of),
                        {cstr(recv), cstr(arg(0))}, "vbm.liof")),
                    out);
              } else {
                b.CreateStore(
                    j.make_long(j.emit_call(
                        j.module_->getFunction(rt::str_index_of),
                        {cstr(recv), cstr(arg(0)), j.extract_data(arg(1))},
                        "vbm.siof")),
                    out);
              }
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out, "vbm.rio.v");
              break;
            }
            case BMeth::Title:
              res = str_fn(rt::str_title, {cstr(recv)});
              break;
            case BMeth::Normalize:
              res = str_fn(rt::str_normalize,
                           {cstr(recv), cstr(arg(0)), b.getInt64(line),
                            b.getInt64(col)});
              break;
            case BMeth::StripPrefix:
              res = str_fn(rt::str_strip_prefix, {cstr(recv), cstr(arg(0))});
              break;
            case BMeth::StripSuffix:
              res = str_fn(rt::str_strip_suffix, {cstr(recv), cstr(arg(0))});
              break;
            case BMeth::EqIgnoreCase:
              // Declared i1-returning, so the result rides straight into the
              // Bool (the StartsWith/EndsWith shape).
              res = j.make_bool(j.emit_call(
                  j.module_->getFunction(rt::str_eq_ignore_case),
                  {cstr(recv), cstr(arg(0))}, "vbm.eqic"));
              break;
            case BMeth::RSplit:
              res = j.make_array(j.emit_call(
                  j.module_->getFunction(rt::str_split),
                  {cstr(recv), cstr(arg(0)), j.extract_data(arg(1)),
                   b.getInt1(true), j.current_line_val(),
                   j.current_column_val()},
                  "vbm.rsp"));
              break;
            case BMeth::SplitWhitespace:
              res = j.make_array(j.emit_call(
                  j.module_->getFunction(rt::str_split_whitespace),
                  {cstr(recv)}, "vbm.spw"));
              break;
            case BMeth::IsDigit:
            case BMeth::IsAlpha:
            case BMeth::IsAlnum:
            case BMeth::IsSpace:
            case BMeth::IsAscii:
              res = j.make_bool(j.emit_call(
                  j.module_->getFunction(rt::str_is_class),
                  {cstr(recv),
                   b.getInt64(bmeth_str_class(spec.id))},
                  "vbm.isc"));
              break;
            case BMeth::ByteAt:
              // (tag, data), not cstr: a StringView is read in place.
              res = j.make_long(j.emit_call(
                  j.module_->getFunction(rt::str_byte_at),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_data(arg(0)), b.getInt64(line),
                   b.getInt64(col)},
                  "vbm.bat"));
              break;
            case BMeth::Slice:
            case BMeth::Contains: {
              // The polymorphic arms: one block per receiver, merged through
              // an entry-block alloca (this arm can sit inside a loop body).
              // String/StringView is the switch's default, the executor's own
              // reading. The gate proved the tag is one of the cases.
              bool is_slice = spec.id == BMeth::Slice;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.poly");
              auto strBB = BasicBlock::Create(j.ctx_, "vbm.p.str", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.p.join", fn);
              auto arm = [&](const char* name) {
                return BasicBlock::Create(j.ctx_, name, fn);
              };
              auto boolv = [&](llvm::Value* v) {
                return j.make_bool(
                    v->getType()->isIntegerTy(1)
                        ? v
                        : b.CreateICmpNE(
                              v, llvm::ConstantInt::get(v->getType(), 0)));
              };
              if (is_slice) {
                auto arrBB = arm("vbm.sl.arr");
                auto tenBB = arm("vbm.sl.ten");
                auto sw = b.CreateSwitch(tagv, strBB, 3);
                sw->addCase(b.getInt8(TAG_ARRAY), arrBB);
                sw->addCase(b.getInt8(TAG_TENSOR), tenBB);
                b.SetInsertPoint(arrBB);
                b.CreateStore(
                    j.make_array(j.emit_call(
                        j.module_->getFunction(rt::array_slice2),
                        {arr(), j.extract_data(arg(0)), j.extract_data(arg(1))},
                        "vbm.sl")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(tenBB);
                // The engine's out-of-bounds IndexError arrives positionless.
                j.emit_set_op_pos();
                b.CreateStore(
                    j.make_tensor(j.emit_call(
                        j.module_->getFunction(rt::tensor_slice),
                        {b.CreateIntToPtr(j.extract_data(recv), ptrTy),
                         j.extract_data(arg(0)), j.extract_data(arg(1))},
                        "vbm.slt")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(strBB);
                b.CreateStore(
                    j.make_stringview(j.emit_call(
                        j.module_->getFunction(rt::strlike_slice_view),
                        {tagv, j.extract_data(recv), j.extract_data(arg(0)),
                         j.extract_data(arg(1))},
                        "vbm.sls")),
                    out);
                b.CreateBr(joinBB);
              } else {
                auto arrBB = arm("vbm.ct.arr");
                auto setBB = arm("vbm.ct.set");
                auto tupBB = arm("vbm.ct.tup");
                auto iterBB = arm("vbm.ct.iter");
                // The needle rides into four arms, so it is taken apart here,
                // ahead of the switch: this block ends at that terminator.
                auto nTag = j.extract_tag(arg(0));
                auto nData = j.extract_data(arg(0));
                auto sw = b.CreateSwitch(tagv, strBB, 5);
                sw->addCase(b.getInt8(TAG_ARRAY), arrBB);
                sw->addCase(b.getInt8(TAG_SET), setBB);
                sw->addCase(b.getInt8(TAG_TUPLE), tupBB);
                sw->addCase(b.getInt8(TAG_OBJECT), iterBB);
                b.SetInsertPoint(arrBB);
                // A too-deep element raises a positionless ValueError.
                j.emit_set_op_pos();
                b.CreateStore(
                    boolv(j.emit_call(j.module_->getFunction(rt::array_contains),
                                      {arr(), nTag, nData}, "vbm.ct")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(setBB);
                b.CreateStore(
                    boolv(j.emit_call(
                        j.module_->getOrInsertFunction(
                            rt::set_contains, b.getInt1Ty(), ptrTy,
                            b.getInt8Ty(), i64Ty, i64Ty, i64Ty),
                        {b.CreateIntToPtr(j.extract_data(recv), ptrTy),
                         nTag, nData, b.getInt64(line), b.getInt64(col)},
                        "vbm.cts")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(tupBB);
                j.emit_set_op_pos();
                b.CreateStore(
                    boolv(j.emit_call(
                        j.module_->getOrInsertFunction(rt::tuple_contains,
                                                       b.getInt8Ty(), ptrTy,
                                                       b.getInt8Ty(), i64Ty),
                        {arr(), nTag, nData}, "vbm.ctt")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(iterBB);
                // A range answers by interval rather than by walking.
                auto rangeBB = arm("vbm.ct.range");
                auto walkBB = arm("vbm.ct.walk");
                b.CreateCondBr(j.emit_is_range(recv), rangeBB, walkBB);
                b.SetInsertPoint(rangeBB);
                b.CreateStore(
                    boolv(j.emit_call(
                        j.module_->getOrInsertFunction(
                            rt::range_contains, b.getInt8Ty(), i64Ty,
                            b.getInt8Ty(), i64Ty, i64Ty, i64Ty),
                        {j.extract_data(recv), nTag, nData, b.getInt64(line),
                         b.getInt64(col)},
                        "vbm.ctr")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(walkBB);
                // The iterator protocol itself: an object that does not carry
                // it fails inside the drive, the same error interp reports.
                j.emit_set_op_pos();
                b.CreateStore(
                    boolv(j.emit_call(j.module_->getFunction(rt::iter_contains),
                                      {tagv, j.extract_data(recv), nTag, nData},
                                      "vbm.cti")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(strBB);
                b.CreateStore(
                    boolv(j.emit_call(j.module_->getFunction(rt::str_contains),
                                      {cstr(recv), cstr(arg(0))}, "vbm.ctstr")),
                    out);
                b.CreateBr(joinBB);
              }
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::ToString:
              // The display form of any value — a too-deep one raises
              // positionless.
              j.emit_set_op_pos();
              res = j.make_string(j.emit_call(
                  j.module_->getFunction(rt::value_to_display),
                  {j.extract_tag(recv), j.extract_data(recv)}, "vbm.ts"));
              break;
            // iterator_builtins()'s eager trio: the gate already let through
            // only Array/Tensor/an iterator-shaped Object, so each arm is a
            // straight dispatch on the tag the gate proved — one block per
            // arm, merged through an entry-block alloca like Slice/Contains.
            case BMeth::Join: {
              // A non-String element's display can raise the too-deep
              // ValueError, positionless like ToString's.
              j.emit_set_op_pos();
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.jn");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.jn.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.jn.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.jn.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  str_fn(rt::array_join, {arr(), cstr(arg(0))}), out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  str_fn(rt::iter_join,
                        {tagv, j.extract_data(recv), cstr(arg(0))}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Sum:
            case BMeth::Max: {
              bool is_sum = spec.id == BMeth::Sum;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.sx");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.sx.arr", fn);
              auto tenBB = BasicBlock::Create(j.ctx_, "vbm.sx.ten", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.sx.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.sx.join", fn);
              auto sw = b.CreateSwitch(tagv, iterBB, 2);
              sw->addCase(b.getInt8(TAG_ARRAY), arrBB);
              sw->addCase(b.getInt8(TAG_TENSOR), tenBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  val_fn(is_sum ? rt::array_sum : rt::array_max,
                        {arr(), b.getInt64(line), b.getInt64(col)}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(tenBB);
              b.CreateStore(
                  val_fn(rt::tensor_reduce_all,
                        {arr(), b.getInt64(static_cast<int64_t>(
                                    is_sum ? culebra::Op::Sum
                                           : culebra::Op::Max))}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  val_fn(is_sum ? rt::iter_sum : rt::iter_max,
                        {tagv, j.extract_data(recv), b.getInt64(line),
                         b.getInt64(col)}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Product:
            case BMeth::Min: {
              bool is_product = spec.id == BMeth::Product;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.pn");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.pn.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.pn.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.pn.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  val_fn(is_product ? rt::array_product : rt::array_min,
                        {arr(), b.getInt64(line), b.getInt64(col)}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  val_fn(is_product ? rt::iter_product : rt::iter_min,
                        {tagv, j.extract_data(recv), b.getInt64(line),
                         b.getInt64(col)}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::ToSet: {
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.ts2");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.ts2.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.ts2.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.ts2.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  j.make_set(j.emit_call(
                      j.module_->getFunction(rt::array_to_set),
                      {arr(), b.getInt64(line), b.getInt64(col)}, "vbm.ts2a")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  j.make_set(j.emit_call(
                      j.module_->getFunction(rt::iter_to_set),
                      {tagv, j.extract_data(recv), b.getInt64(line),
                       b.getInt64(col)},
                      "vbm.ts2i")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Sorted:
              // One entry for every receiver the gate let through; `reverse:`
              // rides the trailing keyword-only slot, type-checked before the
              // call.
              res = j.make_array(j.emit_call(
                  j.module_->getOrInsertFunction(rt::seq_sorted, ptrTy,
                                                 b.getInt8Ty(), i64Ty,
                                                 b.getInt1Ty(), i64Ty, i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv), kw_flag(0),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.srt"));
              break;
            case BMeth::Distinct:
            case BMeth::Flatten:
              // An Array's at once, anything else's lazily: the runtime
              // splits on the tag (culebra_runtime_seq_distinct).
              res = val_fn(spec.id == BMeth::Distinct ? rt::seq_distinct
                                                       : rt::seq_flatten,
                           {j.extract_tag(recv), j.extract_data(recv),
                            b.getInt64(line), b.getInt64(col)});
              break;
            // Higher-order group: one block per receiver arm, merged through
            // an entry-block alloca like Sum/Max/ToSet above — the gate
            // already proved Array or an iterator-shaped Object. The
            // callback (and reduce's seed) already left the register run
            // nil'd above (bmeth_consumes_args), so `arg(k)` here is the
            // helper's sole owner from the call on.
            case BMeth::Map:
            case BMeth::Filter:
            case BMeth::FlatMap: {
              auto id = spec.id;
              const char* arrSym = id == BMeth::Map      ? rt::array_map
                                   : id == BMeth::Filter  ? rt::array_filter
                                                          : rt::array_flat_map;
              const char* iterSym = id == BMeth::Map      ? rt::iter_map
                                    : id == BMeth::Filter  ? rt::iter_filter
                                                           : rt::iter_flat_map;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.hof");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.hof.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.hof.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.hof.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  j.make_array(j.emit_call(
                      j.module_->getFunction(arrSym),
                      {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                       b.getInt64(line), b.getInt64(col)},
                      "vbm.hof.a")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  j.make_object(j.emit_call(
                      j.module_->getFunction(iterSym),
                      {tagv, j.extract_data(recv), j.extract_tag(arg(0)),
                       j.extract_data(arg(0)), b.getInt64(line),
                       b.getInt64(col)},
                      "vbm.hof.i")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::ForEach: {
              auto tagv = j.extract_tag(recv);
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.fe.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.fe.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.fe.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              j.emit_call(j.module_->getFunction(rt::array_for_each),
                         {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                          b.getInt64(line), b.getInt64(col)});
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              j.emit_call(j.module_->getFunction(rt::iter_for_each),
                         {tagv, j.extract_data(recv), j.extract_tag(arg(0)),
                          j.extract_data(arg(0)), b.getInt64(line),
                          b.getInt64(col)});
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = j.make_nil();
              break;
            }
            case BMeth::PartitionPoint:
              res = j.make_long(j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::array_partition_point, i64Ty, ptrTy,
                      b.getInt8Ty(), i64Ty, i64Ty, i64Ty),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.pp"));
              break;
            case BMeth::AnyOf:
            case BMeth::All: {
              bool is_any = spec.id == BMeth::AnyOf;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.aa");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.aa.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.aa.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.aa.join", fn);
              auto asBool = [&](llvm::Value* v) {
                return j.make_bool(b.CreateICmpNE(
                    v, llvm::ConstantInt::get(v->getType(), 0)));
              };
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  asBool(j.emit_call(
                      j.module_->getFunction(is_any ? rt::array_any
                                                    : rt::array_all),
                      {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                       b.getInt64(line), b.getInt64(col)},
                      "vbm.aa.a")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  asBool(j.emit_call(
                      j.module_->getFunction(is_any ? rt::iter_any
                                                    : rt::iter_all),
                      {tagv, j.extract_data(recv), j.extract_tag(arg(0)),
                       j.extract_data(arg(0)), b.getInt64(line),
                       b.getInt64(col)},
                      "vbm.aa.i")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Find: {
              // The winning element's +1 arrives through out-params, like
              // Pop/RemoveAt below.
              auto tagv = j.extract_tag(recv);
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.fd.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.fd.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.fd.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              auto arrV = j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    j.emit_call(j.module_->getFunction(rt::array_find),
                                {arr(), j.extract_tag(arg(0)),
                                 j.extract_data(arg(0)), b.getInt64(line),
                                 b.getInt64(col), tag, data});
                  },
                  "vbm.fd");
              auto arrEnd = b.GetInsertBlock();
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              auto iterV = j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    j.emit_call(j.module_->getFunction(rt::iter_find),
                                {tagv, j.extract_data(recv),
                                 j.extract_tag(arg(0)), j.extract_data(arg(0)),
                                 b.getInt64(line), b.getInt64(col), tag, data});
                  },
                  "vbm.fd");
              auto iterEnd = b.GetInsertBlock();
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              auto* phi = b.CreatePHI(j.valueType_, 2, "vbm.fd.v");
              phi->addIncoming(arrV, arrEnd);
              phi->addIncoming(iterV, iterEnd);
              res = phi;
              break;
            }
            case BMeth::MinBy:
            case BMeth::MaxBy: {
              bool is_min = spec.id == BMeth::MinBy;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.mb");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.mb.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.mb.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.mb.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  val_fn(is_min ? rt::array_min_by : rt::array_max_by,
                        {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                         b.getInt64(line), b.getInt64(col)}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  val_fn(is_min ? rt::iter_min_by : rt::iter_max_by,
                        {tagv, j.extract_data(recv), j.extract_tag(arg(0)),
                         j.extract_data(arg(0)), b.getInt64(line),
                         b.getInt64(col)}),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Reduce: {
              auto tagv = j.extract_tag(recv);
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.rd.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.rd.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.rd.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              auto arrV = j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    j.emit_call(j.module_->getFunction(rt::array_reduce),
                                {arr(), j.extract_tag(arg(0)),
                                 j.extract_data(arg(0)), j.extract_tag(arg(1)),
                                 j.extract_data(arg(1)), b.getInt64(line),
                                 b.getInt64(col), tag, data});
                  },
                  "vbm.rd");
              auto arrEnd = b.GetInsertBlock();
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              auto iterV = j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    j.emit_call(j.module_->getFunction(rt::iter_reduce),
                                {tagv, j.extract_data(recv),
                                 j.extract_tag(arg(0)), j.extract_data(arg(0)),
                                 j.extract_tag(arg(1)), j.extract_data(arg(1)),
                                 b.getInt64(line), b.getInt64(col), tag, data});
                  },
                  "vbm.rd");
              auto iterEnd = b.GetInsertBlock();
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              auto* phi = b.CreatePHI(j.valueType_, 2, "vbm.rd.v");
              phi->addIncoming(arrV, arrEnd);
              phi->addIncoming(iterV, iterEnd);
              res = phi;
              break;
            }
            case BMeth::GroupBy:
            case BMeth::Partition: {
              bool is_group_by = spec.id == BMeth::GroupBy;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.gp");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.gp.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.gp.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.gp.join", fn);
              // A Tuple is a JitArray under a different tag (make_tuple's
              // own reading) — partition's runtime helper already returns
              // the pair that way.
              auto wrap = [&](llvm::Value* ptr) {
                return is_group_by ? j.make_object(ptr) : j.make_tuple(ptr);
              };
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  wrap(j.emit_call(
                      j.module_->getFunction(is_group_by
                                                  ? rt::array_group_by
                                                  : rt::array_partition),
                      {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                       b.getInt64(line), b.getInt64(col)},
                      "vbm.gp.a")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              b.CreateStore(
                  wrap(j.emit_call(
                      j.module_->getFunction(is_group_by
                                                  ? rt::iter_group_by
                                                  : rt::iter_partition),
                      {tagv, j.extract_data(recv), j.extract_tag(arg(0)),
                       j.extract_data(arg(0)), b.getInt64(line),
                       b.getInt64(col)},
                      "vbm.gp.i")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::SortBy:
              j.emit_call(
                  j.module_->getFunction(rt::array_sort_by),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   kw_flag(1), b.getInt64(line), b.getInt64(col)});
              res = j.make_nil();
              break;
            case BMeth::SortedBy:
              res = j.make_array(j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::seq_sorted_by, ptrTy, b.getInt8Ty(), i64Ty,
                      b.getInt8Ty(), i64Ty, b.getInt1Ty(), i64Ty, i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(arg(0)), j.extract_data(arg(0)), kw_flag(1),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.sb"));
              break;
            case BMeth::Pop:
            case BMeth::RemoveAt: {
              // The element's +1 arrives through out-params.
              res = j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    if (spec.id == BMeth::Pop) {
                      j.emit_call(j.module_->getOrInsertFunction(
                                      rt::array_pop, b.getVoidTy(), ptrTy,
                                      ptrTy, ptrTy),
                                  {arr(), tag, data});
                    } else {
                      j.emit_call(j.module_->getOrInsertFunction(
                                      rt::array_remove_at, b.getVoidTy(), ptrTy,
                                      i64Ty, ptrTy, ptrTy, i64Ty, i64Ty),
                                  {arr(), j.extract_data(arg(0)), tag, data,
                                   b.getInt64(line), b.getInt64(col)});
                    }
                  },
                  "vbm.pop");
              break;
            }
            // Set-only: both operands stay slot-owned (borrowed by the
            // runtime helper), like Contains'.
            case BMeth::Union:
            case BMeth::Intersect:
            case BMeth::Diff:
            case BMeth::SymDiff: {
              auto id = spec.id;
              const char* rt_name = id == BMeth::Union       ? rt::set_union
                                    : id == BMeth::Intersect ? rt::set_intersect
                                    : id == BMeth::Diff      ? rt::set_diff
                                                              : rt::set_sym_diff;
              res = j.make_set(j.emit_call(
                  j.module_->getOrInsertFunction(rt_name, ptrTy, ptrTy, ptrTy),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.set"));
              break;
            }
            case BMeth::Subset:
            case BMeth::Superset: {
              const char* rt_name = spec.id == BMeth::Subset
                                        ? rt::set_subset
                                        : rt::set_superset;
              auto r = j.emit_call(
                  j.module_->getOrInsertFunction(rt_name, b.getInt8Ty(), ptrTy,
                                                 ptrTy),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.setp");
              res = j.make_bool(b.CreateICmpNE(r, b.getInt8(0)));
              break;
            }
            // `add` absorbed the argument's `+1` already (bmeth_consumes_args
            // nils the slot above); `remove` only hashes it for lookup.
            case BMeth::Add:
            case BMeth::Remove: {
              bool is_add = spec.id == BMeth::Add;
              auto setArm = [&]() {
                auto r = j.emit_call(
                    j.module_->getOrInsertFunction(
                        is_add ? rt::set_add_method : rt::set_remove,
                        b.getInt8Ty(), ptrTy, b.getInt8Ty(), i64Ty, i64Ty,
                        i64Ty),
                    {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                     b.getInt64(line), b.getInt64(col)},
                    "vbm.setm");
                return j.make_bool(b.CreateICmpNE(r, b.getInt8(0)));
              };
              if (is_add) {  // an Object's `add` is a user property, never here
                res = setArm();
                break;
              }
              // `remove` splits by receiver: a Set drops a member and answers
              // whether it held one, an Object drops a dict key and answers
              // nil. The key stays slot-owned on both arms — the dict store
              // takes a `+1`, so mint it (see the executor's own arm).
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.rm");
              auto setBB = BasicBlock::Create(j.ctx_, "vbm.rm.set", fn);
              auto objBB2 = BasicBlock::Create(j.ctx_, "vbm.rm.obj", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.rm.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_OBJECT)),
                             objBB2, setBB);
              b.SetInsertPoint(setBB);
              b.CreateStore(setArm(), out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(objBB2);
              j.emit_value_retain(arg(0));
              j.emit_call(
                  j.module_->getOrInsertFunction(rt::object_remove_any,
                                                 b.getVoidTy(), ptrTy,
                                                 b.getInt8Ty(), i64Ty, i64Ty,
                                                 i64Ty),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(line), b.getInt64(col)});
              b.CreateStore(j.make_nil(), out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            // One conversion behind both names, whatever the receiver.
            case BMeth::ToArray:
            case BMeth::Collect:
              res = j.make_array(j.emit_call(
                  j.module_->getOrInsertFunction(rt::seq_to_array, ptrTy,
                                                 b.getInt8Ty(), i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv)}, "vbm.ta"));
              break;
            case BMeth::ToTuple:
              res = j.make_tuple(j.emit_call(
                  j.module_->getOrInsertFunction(rt::array_to_tuple, ptrTy,
                                                 ptrTy),
                  {arr()}, "vbm.tt"));
              break;
            case BMeth::Keys:
              res = j.make_array(j.emit_call(
                  j.module_->getOrInsertFunction(rt::object_keys, ptrTy,
                                                 ptrTy),
                  {arr()}, "vbm.keys"));
              break;
            case BMeth::Has:
              res = j.make_bool(j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::object_has_value, b.getInt1Ty(), ptrTy,
                      b.getInt8Ty(), i64Ty),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0))},
                  "vbm.has"));
              break;
            // Array indexes by Long, Object looks up by key — the gate
            // proved the tag is one of the two.
            case BMeth::Get: {
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.get");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.get.arr", fn);
              auto objBB = BasicBlock::Create(j.ctx_, "vbm.get.obj", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.get.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             objBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  j.emit_value_call(
                      j.module_->getOrInsertFunction(
                          rt::array_get_default, j.valueType_, ptrTy, i64Ty,
                          b.getInt8Ty(), i64Ty),
                      {arr(), j.extract_data(arg(0)), j.extract_tag(arg(1)),
                       j.extract_data(arg(1))},
                      "vbm.get.a"),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(objBB);
              b.CreateStore(
                  j.emit_value_call(
                      j.module_->getOrInsertFunction(
                          rt::object_get_default, j.valueType_, ptrTy,
                          b.getInt8Ty(), i64Ty, b.getInt8Ty(), i64Ty, i64Ty,
                          i64Ty),
                      {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                       j.extract_tag(arg(1)), j.extract_data(arg(1)),
                       b.getInt64(line), b.getInt64(col)},
                      "vbm.get.o"),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::GetOrPut:
              res = j.emit_value_call(
                  j.module_->getOrInsertFunction(
                      rt::object_get_or_put, j.valueType_, ptrTy,
                      b.getInt8Ty(), i64Ty, b.getInt8Ty(), i64Ty, i64Ty,
                      i64Ty),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   j.extract_tag(arg(1)), j.extract_data(arg(1)),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.gop");
              break;
            // --- The iterator sources ---------------------------------
            case BMeth::Iter: {
              // One block per receiver family, merged through an entry-block
              // alloca (ToArray's shape): Array/Tuple walk their members, a
              // Set walks a snapshot of its own, an Object asks its `iter`
              // before falling back to the (key, value) walk, and a String
              // yields its scalars.
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.it");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.it.arr", fn);
              auto setBB = BasicBlock::Create(j.ctx_, "vbm.it.set", fn);
              auto objBB2 = BasicBlock::Create(j.ctx_, "vbm.it.obj", fn);
              auto strBB = BasicBlock::Create(j.ctx_, "vbm.it.str", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.it.join", fn);
              auto arrIterFn = j.module_->getOrInsertFunction(rt::array_iter,
                                                              ptrTy, ptrTy);
              auto sw = b.CreateSwitch(tagv, strBB, 4);
              sw->addCase(b.getInt8(TAG_ARRAY), arrBB);
              sw->addCase(b.getInt8(TAG_TUPLE), arrBB);
              sw->addCase(b.getInt8(TAG_SET), setBB);
              sw->addCase(b.getInt8(TAG_OBJECT), objBB2);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  j.make_object(j.emit_call(arrIterFn, {arr()}, "vbm.it.a")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(setBB);
              b.CreateStore(
                  j.make_object(j.emit_call(
                      j.module_->getOrInsertFunction(rt::set_iter, ptrTy,
                                                     ptrTy),
                      {arr()}, "vbm.it.s")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(objBB2);
              {
                // A Range walks its start..end sequence — split it out before
                // the generic Object path, which would walk the Range
                // object's own key/value pairs.
                auto rangeBB = BasicBlock::Create(j.ctx_, "vbm.it.rng", fn);
                auto plainBB = BasicBlock::Create(j.ctx_, "vbm.it.plain", fn);
                b.CreateCondBr(j.emit_is_range(recv), rangeBB, plainBB);
                b.SetInsertPoint(rangeBB);
                b.CreateStore(
                    j.make_object(j.emit_call(
                        j.module_->getOrInsertFunction(rt::range_iter, ptrTy,
                                                       i64Ty, i64Ty, i64Ty),
                        {j.extract_data(recv), b.getInt64(line),
                         b.getInt64(col)},
                        "vbm.it.r")),
                    out);
                b.CreateBr(joinBB);
                b.SetInsertPoint(plainBB);
              }
              b.CreateStore(
                  j.make_object(j.emit_call(
                      j.module_->getOrInsertFunction(rt::object_iter_dispatch,
                                                     ptrTy, ptrTy),
                      {arr()}, "vbm.it.o")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(strBB);
              b.CreateStore(
                  j.make_object(j.emit_call(
                      j.module_->getOrInsertFunction(rt::str_scalars, ptrTy,
                                                     ptrTy),
                      {cstr(recv)}, "vbm.it.t")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::CodePoints:
            case BMeth::CodePointIndices:
            case BMeth::Bytes:
            case BMeth::Graphemes:
            case BMeth::Words:
            case BMeth::Sentences: {
              auto id2 = spec.id;
              const char* sym = id2 == BMeth::CodePoints ? rt::str_code_points
                                : id2 == BMeth::CodePointIndices
                                    ? rt::str_code_point_indices
                                : id2 == BMeth::Bytes    ? rt::str_bytes
                                : id2 == BMeth::Graphemes ? rt::str_graphemes
                                : id2 == BMeth::Words    ? rt::str_words
                                                         : rt::str_sentences;
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(sym, ptrTy, ptrTy),
                  {cstr(recv)}, "vbm.sw"));
              break;
            }
            case BMeth::SplitIter: {
              // "Lazy in API, eager underneath": split, then walk the pieces.
              auto pieces = j.emit_call(
                  j.module_->getFunction(rt::str_split),
                  {cstr(recv), cstr(arg(0)), b.getInt64(0), b.getInt1(false),
                   j.current_line_val(), j.current_column_val()},
                  "vbm.spi.a");
              auto it = j.emit_call(
                  j.module_->getOrInsertFunction(rt::array_iter, ptrTy, ptrTy),
                  {pieces}, "vbm.spi");
              j.emit_value_release(j.make_array(pieces));
              res = j.make_object(it);
              break;
            }
            case BMeth::StrCount:
              res = j.make_long(j.emit_call(
                  j.module_->getOrInsertFunction(rt::str_count, i64Ty, ptrTy,
                                                 ptrTy),
                  {cstr(recv), cstr(arg(0))}, "vbm.cnt"));
              break;
            case BMeth::Enumerate:
              // One runtime entry for every receiver — it walks an Array,
              // Range, Set or Tuple itself.
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(rt::iter_enumerate, ptrTy,
                                                 b.getInt8Ty(), i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv)}, "vbm.enum"));
              break;
            case BMeth::ToObject:
            case BMeth::Unzip: {
              bool to_object = spec.id == BMeth::ToObject;
              auto tagv = j.extract_tag(recv);
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.tou");
              auto arrBB = BasicBlock::Create(j.ctx_, "vbm.tou.arr", fn);
              auto iterBB = BasicBlock::Create(j.ctx_, "vbm.tou.iter", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.tou.join", fn);
              auto wrap = [&](llvm::Value* p) {
                return to_object ? j.make_object(p) : j.make_tuple(p);
              };
              b.CreateCondBr(b.CreateICmpEQ(tagv, b.getInt8(TAG_ARRAY)), arrBB,
                             iterBB);
              b.SetInsertPoint(arrBB);
              b.CreateStore(
                  wrap(j.emit_call(
                      j.module_->getOrInsertFunction(
                          to_object ? rt::array_to_object : rt::array_unzip,
                          ptrTy, ptrTy, i64Ty, i64Ty),
                      {arr(), b.getInt64(line), b.getInt64(col)}, "vbm.tou.a")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(iterBB);
              j.emit_set_op_pos();  // the drive's own protocol error
              b.CreateStore(
                  wrap(j.emit_call(
                      j.module_->getOrInsertFunction(
                          to_object ? rt::iter_to_object : rt::iter_unzip,
                          ptrTy, b.getInt8Ty(), i64Ty, i64Ty, i64Ty),
                      {tagv, j.extract_data(recv), b.getInt64(line),
                       b.getInt64(col)},
                      "vbm.tou.i")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            // --- Iterator-only: the gate proved an iterator-shaped Object ---
            case BMeth::Take:
            case BMeth::Skip:
              // No position argument: neither can fail on its own, and the
              // MethGate publish already covers the drive's protocol error.
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(
                      spec.id == BMeth::Take ? rt::iter_take
                                                              : rt::iter_skip,
                      ptrTy, b.getInt8Ty(), i64Ty, i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_data(arg(0))},
                  "vbm.itn"));
              break;
            case BMeth::StepBy:
            case BMeth::Chunks:
            case BMeth::Windows: {
              auto id2 = spec.id;
              const char* sym = id2 == BMeth::StepBy  ? rt::iter_step_by
                                : id2 == BMeth::Chunks ? rt::iter_chunks
                                                       : rt::iter_windows;
              // Each raises "n must be at least 1" from its own position.
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(sym, ptrTy, b.getInt8Ty(),
                                                 i64Ty, i64Ty, i64Ty, i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_data(arg(0)), b.getInt64(line), b.getInt64(col)},
                  "vbm.itnp"));
              break;
            }
            case BMeth::TakeWhile:
            case BMeth::SkipWhile:
            case BMeth::Tap:
            case BMeth::ChunkBy: {
              auto id2 = spec.id;
              const char* sym = id2 == BMeth::TakeWhile ? rt::iter_take_while
                                : id2 == BMeth::SkipWhile
                                    ? rt::iter_skip_while
                                : id2 == BMeth::Tap ? rt::iter_tap
                                                    : rt::iter_chunk_by;
              // The callback left the register run nil'd above
              // (bmeth_consumes_args): the factory owns it from here on.
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(sym, ptrTy, b.getInt8Ty(),
                                                 i64Ty, b.getInt8Ty(), i64Ty,
                                                 i64Ty, i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.itcb"));
              break;
            }
            case BMeth::Scan:
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::iter_scan, ptrTy, b.getInt8Ty(), i64Ty,
                      b.getInt8Ty(), i64Ty, b.getInt8Ty(), i64Ty, i64Ty,
                      i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   j.extract_tag(arg(1)), j.extract_data(arg(1)),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.scan"));
              break;
            case BMeth::Chain:
            case BMeth::Zip:
              // The other iterable is borrowed: the factory coerces it and
              // retains what it stores, so the slot keeps its own `+1`.
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(
                      spec.id == BMeth::Chain ? rt::iter_chain
                                                               : rt::iter_zip,
                      ptrTy, b.getInt8Ty(), i64Ty, b.getInt8Ty(), i64Ty, i64Ty,
                      i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(line), b.getInt64(col)},
                  "vbm.itpair"));
              break;
            case BMeth::IterCount:
              res = j.make_long(j.emit_call(
                  j.module_->getOrInsertFunction(rt::iter_count, i64Ty,
                                                 b.getInt8Ty(), i64Ty),
                  {j.extract_tag(recv), j.extract_data(recv)}, "vbm.icnt"));
              break;
            case BMeth::First:
            case BMeth::Last:
            case BMeth::Nth:
            case BMeth::Position: {
              // An exhausted iterator answers nil, so the element's `+1`
              // arrives through out-params like Find's.
              auto id2 = spec.id;
              llvm::SmallVector<llvm::Value*, 8> a{j.extract_tag(recv),
                                                   j.extract_data(recv)};
              llvm::SmallVector<llvm::Type*, 8> ty{b.getInt8Ty(), i64Ty};
              if (id2 == BMeth::Nth) {
                a.push_back(j.extract_data(arg(0)));
                ty.push_back(i64Ty);
              } else if (id2 == BMeth::Position) {
                a.push_back(j.extract_tag(arg(0)));
                a.push_back(j.extract_data(arg(0)));
                ty.push_back(b.getInt8Ty());
                ty.push_back(i64Ty);
              }
              if (id2 == BMeth::Nth || id2 == BMeth::Position) {
                a.push_back(b.getInt64(line));
                a.push_back(b.getInt64(col));
                ty.push_back(i64Ty);
                ty.push_back(i64Ty);
              }
              const char* sym = id2 == BMeth::First  ? rt::iter_first
                                : id2 == BMeth::Last ? rt::iter_last
                                : id2 == BMeth::Nth  ? rt::iter_nth
                                                     : rt::iter_position;
              res = j.with_call_out(
                  [&](llvm::Value* tag, llvm::Value* data) {
                    a.push_back(tag);
                    a.push_back(data);
                    ty.push_back(ptrTy);
                    ty.push_back(ptrTy);
                    j.emit_call(j.module_->getOrInsertFunction(
                                    sym, llvm::FunctionType::get(
                                             b.getVoidTy(), ty, false)),
                                a);
                  },
                  "vbm.io");
              break;
            }
            // Tensor-only. The gate proved TAG_TENSOR, so `arr()` is the
            // JitTensor*. Each helper that can raise does so positionless, so
            // the arms that can stamp first, exactly as the executor's do.
            case BMeth::Shape:
              res = j.make_array(j.emit_call(
                  j.module_->getFunction(rt::tensor_shape), {arr()},
                  "vbm.tshape"));
              break;
            case BMeth::Pow:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_binop),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(static_cast<int64_t>(culebra::Op::Pow))},
                  "vbm.tpow"));
              break;
            case BMeth::TGt:
            case BMeth::TLt:
            case BMeth::TGe:
            case BMeth::TLe:
            case BMeth::TEq:
            case BMeth::TNe: {
              culebra::Op cmp_op;
              switch (spec.id) {
                case BMeth::TGt: cmp_op = culebra::Op::Gt; break;
                case BMeth::TLt: cmp_op = culebra::Op::Lt; break;
                case BMeth::TGe: cmp_op = culebra::Op::Ge; break;
                case BMeth::TLe: cmp_op = culebra::Op::Le; break;
                case BMeth::TEq: cmp_op = culebra::Op::Eq; break;
                default: cmp_op = culebra::Op::Ne; break;
              }
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_binop),
                  {j.extract_tag(recv), j.extract_data(recv),
                   j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   b.getInt64(static_cast<int64_t>(cmp_op))},
                  "vbm.tcmp"));
              break;
            }
            case BMeth::Clip:
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_clamp),
                  {arr(), j.extract_tag(arg(0)), j.extract_data(arg(0)),
                   j.extract_tag(arg(1)), j.extract_data(arg(1))},
                  "vbm.tclamp"));
              break;
            case BMeth::Rope:
              // pos (arg 0) is Long-typed -- raw data, no tag, same as
              // SumAxis/MaxAxis/Argmax's axis above; base (arg 1) is Any,
              // tag+data like clamp's lo/hi.
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_rope),
                  {arr(), j.extract_data(arg(0)), j.extract_tag(arg(1)),
                   j.extract_data(arg(1))},
                  "vbm.trope"));
              break;
            case BMeth::CausalAttention:
            case BMeth::LayerNorm: {  // two Tensor params, a shape check
              const bool attn = spec.id == BMeth::CausalAttention;
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(attn ? rt::tensor_causal_attention
                                              : rt::tensor_layer_norm),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy),
                   b.CreateIntToPtr(j.extract_data(arg(1)), ptrTy)},
                  attn ? "vbm.tattn" : "vbm.tlnorm"));
              break;
            }
            case BMeth::Transpose:
            case BMeth::Clone:
            case BMeth::RequiresGrad:
            case BMeth::Grad:
            case BMeth::Backward:
            case BMeth::ZeroGrad:
            case BMeth::Detach: {
              auto id2 = spec.id;
              const char* sym =
                  id2 == BMeth::Transpose      ? rt::tensor_transpose
                  : id2 == BMeth::Clone        ? rt::tensor_clone
                  : id2 == BMeth::RequiresGrad ? rt::tensor_requires_grad
                  : id2 == BMeth::Grad         ? rt::tensor_grad
                  : id2 == BMeth::Backward     ? rt::tensor_backward
                  : id2 == BMeth::ZeroGrad     ? rt::tensor_zero_grad
                                               : rt::tensor_detach;
              res = j.make_tensor(j.emit_call(j.module_->getFunction(sym),
                                              {arr()}, "vbm.tuna"));
              break;
            }
            case BMeth::Relu:
            case BMeth::Sigmoid:
            case BMeth::Softmax:
            case BMeth::TensorLog:
            case BMeth::Tanh:
            case BMeth::Sin:
            case BMeth::Cos:
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_unary),
                  {arr(),
                   b.getInt64(bmeth_unary_op(spec.id))},
                  "vbm.tact"));
              break;
            case BMeth::Reshape:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_reshape),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tresh"));
              break;
            case BMeth::Mean:
              res = val_fn(rt::tensor_reduce_all,
                           {arr(), b.getInt64(static_cast<int64_t>(
                                       culebra::Op::Mean))});
              break;
            case BMeth::SumAxis:
            case BMeth::MeanAxis:
            case BMeth::MaxAxis:
            case BMeth::Argmax: {
              // `Long?` on all but argmax, so an explicit nil is the axis-less
              // reduction — one runtime test, the reading the interp's binder
              // gives it.
              auto op = b.getInt64(bmeth_reduce_op(spec.id));
              IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
              auto out = eb.CreateAlloca(j.valueType_, nullptr, "vbm.trd");
              auto allBB = BasicBlock::Create(j.ctx_, "vbm.trd.all", fn);
              auto axBB = BasicBlock::Create(j.ctx_, "vbm.trd.ax", fn);
              auto joinBB = BasicBlock::Create(j.ctx_, "vbm.trd.join", fn);
              b.CreateCondBr(b.CreateICmpEQ(j.extract_tag(arg(0)),
                                            b.getInt8(TAG_NIL)),
                             allBB, axBB);
              b.SetInsertPoint(allBB);
              b.CreateStore(val_fn(rt::tensor_reduce_all, {arr(), op}), out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(axBB);
              j.emit_set_op_pos();  // out-of-range axis
              b.CreateStore(
                  j.make_tensor(j.emit_call(
                      j.module_->getFunction(rt::tensor_reduce_axis),
                      {arr(), op, j.extract_data(arg(0)), kw_flag(1)},
                      "vbm.trax")),
                  out);
              b.CreateBr(joinBB);
              b.SetInsertPoint(joinBB);
              res = b.CreateLoad(j.valueType_, out);
              break;
            }
            case BMeth::Dot:
              j.emit_set_op_pos();  // rank check
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_dot),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tdot"));
              break;
            case BMeth::LinearSigmoid:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_linear_sigmoid),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy),
                   b.CreateIntToPtr(j.extract_data(arg(1)), ptrTy)},
                  "vbm.tls"));
              break;
            case BMeth::IndexSelect:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_index_select),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tidxsel"));
              break;
            case BMeth::SoftmaxCrossEntropy:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_softmax_cross_entropy),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tsmce"));
              break;
            case BMeth::Item:
              j.emit_set_op_pos();  // multi-element check
              res = val_fn(rt::tensor_item, {arr()});
              break;
            case BMeth::Unfold:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_unfold),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tunf"));
              break;
            case BMeth::Pad:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_pad),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tpad"));
              break;
            case BMeth::Fold:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_fold),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tfold"));
              break;
            case BMeth::Permute:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_permute),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tperm"));
              break;
            case BMeth::Narrow:
              j.emit_set_op_pos();
              res = j.make_tensor(j.emit_call(
                  j.module_->getFunction(rt::tensor_narrow),
                  {arr(), b.CreateIntToPtr(j.extract_data(arg(0)), ptrTy)},
                  "vbm.tnarrow"));
              break;
            case BMeth::Sort:
              // In place, answering nil.
              j.emit_call(j.module_->getFunction(rt::array_sort),
                          {arr(), kw_flag(0), b.getInt64(line),
                           b.getInt64(col)});
              res = j.make_nil();
              break;
            case BMeth::Values:
              res = j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(rt::object_values, ptrTy,
                                                 ptrTy),
                  {arr()}, "vbm.values"));
              break;
          }
          b.CreateStore(res, slots[in.a]);
          b.CreateBr(mergeBB);
          b.SetInsertPoint(mergeBB);
          break;
        }
        case Op::BareMethChk: {
          std::string key(_str_sv(
              reinterpret_cast<const char*>(c.consts[in.c].data)));
          auto [line, col] = chunk_pos_at(c, i);
          auto recv = load_slot(in.b);
          // has-own is computed here rather than carried from PropVal: the
          // receiver's register is live until the statement sweep, so no
          // "receiver died between the two reads" window exists to protect
          // against.
          j.emit_reject_bare_builtin_method(load_slot(in.a), recv, key, line,
                                            col);
          break;
        }
        case Op::IndexCo: {
          // The read half of `a[i] ??= v`, with the register-borrow
          // contract: nothing is consumed from a slot, the helper's
          // consuming key contract is fed by a retain, and the +1 result
          // lands in the destination slot.
          auto recv = load_slot(in.b);
          auto key = load_slot(in.c);
          auto tag = j.extract_tag(recv);
          auto arrBB = BasicBlock::Create(j.ctx_, "iwr.arr", fn);
          auto chkObjBB = BasicBlock::Create(j.ctx_, "iwr.chk_obj", fn);
          auto objBB = BasicBlock::Create(j.ctx_, "iwr.obj", fn);
          auto errBB = BasicBlock::Create(j.ctx_, "iwr.err", fn);
          auto mergeBB = BasicBlock::Create(j.ctx_, "iwr.merge", fn);
          b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_ARRAY)), arrBB,
                         chkObjBB);
          b.SetInsertPoint(chkObjBB);
          b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_OBJECT)), objBB,
                         errBB);
          b.SetInsertPoint(errBB);
          j.emit_type_error_typed("Array", tag);
          b.CreateUnreachable();

          // Array arm: the borrowed element is retained for the register.
          b.SetInsertPoint(arrBB);
          llvm::Value* arrV;
          BasicBlock* arrEnd;
          {
            auto idx = j.value_to_long(key);
            auto arrPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
            arrV = j.emit_load_elem(j.emit_array_elem_ptr(arrPtr, idx));
            j.emit_value_retain(arrV);
            arrEnd = b.GetInsertBlock();
            b.CreateBr(mergeBB);
          }
          llvm::Value* objV;
          BasicBlock* objEnd;

          // Object arm: the nc receiver-kind rejects (none constructible in
          // the slice; mirrored 1:1), then object_get_for_coalesce (a
          // plain-dict miss is nil), which consumes the key — the retain
          // keeps the register the owner.
          b.SetInsertPoint(objBB);
          {
            auto objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
            {
              auto kind = j.emit_call(
                  j.module_->getOrInsertFunction(rt::nc_receiver_kind,
                                                 b.getInt8Ty(), i64Ty),
                  {j.extract_data(recv)}, "iwr.kind");
              auto favBB = BasicBlock::Create(j.ctx_, "iwr.faverr", fn);
              auto svBB = BasicBlock::Create(j.ctx_, "iwr.sverr", fn);
              auto sbBB = BasicBlock::Create(j.ctx_, "iwr.sberr", fn);
              auto plainBB = BasicBlock::Create(j.ctx_, "iwr.plain", fn);
              auto sw = b.CreateSwitch(kind, plainBB, 3);
              sw->addCase(b.getInt8(1), favBB);
              sw->addCase(b.getInt8(2), svBB);
              sw->addCase(b.getInt8(3), sbBB);
              b.SetInsertPoint(favBB);
              j.emit_throw_error(
                  "TypeError", "`?" "?=` is not supported on a FixedArray or BoundedArray element",
                  j.current_line_, j.current_column_);
              b.CreateUnreachable();
              b.SetInsertPoint(svBB);
              j.emit_throw_error("ImmutableError",
                                 "Shared values are immutable",
                                 j.current_line_, j.current_column_);
              b.CreateUnreachable();
              b.SetInsertPoint(sbBB);
              j.emit_throw_error(
                  "TypeError",
                  "cannot assign to a SharedBuffer element directly; "
                  "set fields via buf[i].field = value",
                  j.current_line_, j.current_column_);
              b.CreateUnreachable();
              b.SetInsertPoint(plainBB);
              j.emit_value_retain(key);
              objV = j.with_call_out(
                  [&](llvm::Value* outTag, llvm::Value* outData) {
                    j.emit_call(j.module_->getOrInsertFunction(
                                    rt::object_get_for_coalesce,
                                    b.getInt1Ty(), ptrTy, b.getInt8Ty(),
                                    i64Ty, ptrTy, ptrTy, i64Ty, i64Ty),
                                {objPtr, j.extract_tag(key),
                                 j.extract_data(key), outTag, outData,
                                 j.current_line_val(),
                                 j.current_column_val()});
                  },
                  "iwr");
            }
            objEnd = b.GetInsertBlock();
            b.CreateBr(mergeBB);
          }

          b.SetInsertPoint(mergeBB);
          auto* phi = b.CreatePHI(j.valueType_, 2, "iwr.v");
          phi->addIncoming(arrV, arrEnd);
          phi->addIncoming(objV, objEnd);
          b.CreateStore(phi, slots[in.a]);
          break;
        }
        case Op::IndexSet: {
          auto recv = load_slot(in.a);
          auto key = load_slot(in.b);
          auto val = load_slot(in.c);
          auto tag = j.extract_tag(recv);
          auto arrBB = BasicBlock::Create(j.ctx_, "iset.arr", fn);
          auto chkObjBB = BasicBlock::Create(j.ctx_, "iset.chk_obj", fn);
          auto objBB = BasicBlock::Create(j.ctx_, "iset.obj", fn);
          auto errBB = BasicBlock::Create(j.ctx_, "iset.err", fn);
          auto mergeBB = BasicBlock::Create(j.ctx_, "iset.merge", fn);
          b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_ARRAY)), arrBB,
                         chkObjBB);
          b.SetInsertPoint(chkObjBB);
          b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_OBJECT)), objBB,
                         errBB);
          b.SetInsertPoint(errBB);
          j.emit_type_error_typed("Array", tag);
          b.CreateUnreachable();

          // The stores consume a +1 of the value (and, for the Object arm,
          // of the key); the registers keep their own — the assignment
          // expression still reads the value slot afterwards. The Array arm
          // mints its +1 only past the bounds check, and stores before it
          // releases what it replaced (_jit_replace_value's order).
          b.SetInsertPoint(arrBB);
          {
            auto idx = j.value_to_long(key);
            auto arrPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
            auto elemPtr = j.emit_array_elem_ptr(arrPtr, idx);
            j.emit_value_retain(val);
            j.emit_replace_value(elemPtr, val);
            b.CreateBr(mergeBB);
          }
          b.SetInsertPoint(objBB);
          {
            auto objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
            j.emit_value_retain(key);
            j.emit_value_retain(val);
            j.emit_call(
                j.module_->getOrInsertFunction(
                    rt::object_set_any, b.getVoidTy(), ptrTy,
                    b.getInt8Ty(), i64Ty, b.getInt1Ty(), b.getInt8Ty(),
                    i64Ty, i64Ty, i64Ty, b.getInt1Ty()),
                {objPtr, j.extract_tag(key), j.extract_data(key),
                 b.getInt1(true), j.extract_tag(val), j.extract_data(val),
                 j.current_line_val(), j.current_column_val(),
                 b.getInt1(false)});
            b.CreateBr(mergeBB);
          }
          b.SetInsertPoint(mergeBB);
          break;
        }
        case Op::NsWrChk: {
          auto recv = load_slot(in.a);
          auto isObj = b.CreateICmpEQ(j.extract_tag(recv),
                                      b.getInt8(TAG_OBJECT), "nswr.is_obj");
          auto chkBB = BasicBlock::Create(j.ctx_, "vm.nswr.chk", fn);
          auto okBB = BasicBlock::Create(j.ctx_, "vm.nswr.ok", fn);
          b.CreateCondBr(isObj, chkBB, okBB);
          b.SetInsertPoint(chkBB);
          auto* nm = reinterpret_cast<const char*>(c.consts[in.c].data);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::check_namespace_write,
                                             b.getVoidTy(), ptrTy, ptrTy,
                                             i64Ty, i64Ty),
              {b.CreateIntToPtr(j.extract_data(recv), ptrTy),
               j.get_or_create_global_str(nm, ".vm.propname"),
               j.current_line_val(), j.current_column_val()});
          b.CreateBr(okBB);
          b.SetInsertPoint(okBB);
          break;
        }
        case Op::PropSet: {
          auto recv = load_slot(in.a);
          auto val = load_slot(in.b);
          auto valTag = j.extract_tag(val);
          auto valData = j.extract_data(val);
          auto tag = j.extract_tag(recv);
          require_object_recv(tag, in.c, "pset");
          // The retain feeds object_set's consuming store; the slot keeps
          // its +1 (IndexSet's rule) so the expression still reads it.
          j.emit_value_retain(val);
          auto* nm = c.prop_sites[in.c].key;
          auto objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          auto keyPtr = j.get_or_create_global_str(nm, ".vm.propname");
          auto i8Ty = b.getInt8Ty();

          auto [icTy, icGlobal] = j.emit_prop_set_ic_global();

          // The helpers act on probe.entry, the word the guard approved,
          // never on a re-read another isolate may have changed since.
          auto probe = j.emit_ic_probe(objPtr, icTy, icGlobal);
          auto icEntry = probe.entry;
          auto shapeMatch = probe.match;

          auto fastBB = BasicBlock::Create(j.ctx_, "pset.fast", fn);
          auto slowBB = BasicBlock::Create(j.ctx_, "pset.slow", fn);
          auto mergeBB = BasicBlock::Create(j.ctx_, "pset.merge", fn);
          b.CreateCondBr(shapeMatch, fastBB, slowBB);

          b.SetInsertPoint(fastBB);
          // The two name-keyed contract checks object_set_fast owes, answered
          // here where the name is a literal.
          int8_t key_kind = c.prop_sites[in.c].key_kind;
          if (key_kind == 0) {
            // One nounwind call settles the warm update; false (a transition
            // or a refusal) falls to object_set_fast, which words the error.
            // A call, not IR, as such sites are many.
            auto callBB = BasicBlock::Create(j.ctx_, "pset.call", fn);
            auto updated = j.emit_call(
                j.module_->getFunction(rt::object_set_update),
                {objPtr, icEntry, valTag, valData}, "pset.updated");
            b.CreateCondBr(updated, mergeBB, callBB);
            b.SetInsertPoint(callBB);
          }
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::object_set_fast, b.getVoidTy(), ptrTy, ptrTy, ptrTy,
                  i64Ty, i8Ty, i64Ty, i64Ty, i64Ty, b.getInt1Ty(),
                  b.getInt1Ty(), i8Ty),
              {objPtr, keyPtr, icGlobal, icEntry, valTag, valData,
               j.current_line_val(),
               j.current_column_val(), b.getInt1(true), b.getInt1(false),
               b.getInt8(key_kind)});
          b.CreateBr(mergeBB);

          b.SetInsertPoint(slowBB);
          j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::object_set_ic, b.getVoidTy(), ptrTy, ptrTy, ptrTy,
                  b.getInt1Ty(), i8Ty, i64Ty, i64Ty, i64Ty, b.getInt1Ty(),
                  i64Ty, i64Ty),
              {objPtr, keyPtr, icGlobal, b.getInt1(true), valTag, valData,
               j.current_line_val(),
               j.current_column_val(), b.getInt1(false),
               b.getInt64(c.consts[in.d].data >> 32),
               b.getInt64(c.consts[in.d].data & 0xffffffff)});
          b.CreateBr(mergeBB);

          b.SetInsertPoint(mergeBB);
          break;
        }
        case Op::PropWr:
        case Op::PropCo: {
          auto recv = load_slot(in.b);
          auto tag = j.extract_tag(recv);
          const bool co = in.op == Op::PropCo;
          require_object_recv(tag, in.c, co ? "pco" : "pwr");
          auto objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          auto* nm = c.prop_sites[in.c].key;
          auto i8Ty = b.getInt8Ty();
          auto po = co ? Chunk::PropWrOperand{in.d, 0}
                       : Chunk::decode_prop_wr(in.d);
          auto [icTy, icGlobal] = j.emit_prop_ic_global();
          // The read's own-slot arm: prop_wr and prop_co prime the cache from
          // plain Objects only, whose shapes no view shares.
          auto probe = j.emit_ic_probe(objPtr, icTy, icGlobal);
          auto fastBB = BasicBlock::Create(j.ctx_, "pwr.fast", fn);
          auto slowBB = BasicBlock::Create(j.ctx_, "pwr.slow", fn);
          auto mergeBB = BasicBlock::Create(j.ctx_, "pwr.merge", fn);
          b.CreateCondBr(probe.match, fastBB, slowBB);

          b.SetInsertPoint(fastBB);
          auto [fastTag, fastData] = j.emit_prop_ic_own_slot(objPtr, probe.entry);
          b.CreateBr(mergeBB);
          auto fastEnd = b.GetInsertBlock();

          b.SetInsertPoint(slowBB);
          auto slowView = j.emit_value_call(
              j.module_->getOrInsertFunction(co ? rt::prop_co : rt::prop_wr,
                                             j.valueType_, ptrTy, ptrTy, ptrTy,
                                             i64Ty, i64Ty, i64Ty),
              {objPtr, j.get_or_create_global_str(nm, ".vm.propname"),
               icGlobal, j.current_line_val(), j.current_column_val(),
               b.getInt64(c.consts[po.pos_const].data)},
              "pwr.slow");
          auto slowTag = j.extract_tag(slowView);
          auto slowData = j.extract_data(slowView);
          b.CreateBr(mergeBB);
          auto slowEnd = b.GetInsertBlock();

          b.SetInsertPoint(mergeBB);
          auto tagPhi = b.CreatePHI(i8Ty, 2, "pwr.tag");
          tagPhi->addIncoming(fastTag, fastEnd);
          tagPhi->addIncoming(slowTag, slowEnd);
          auto dataPhi = b.CreatePHI(i64Ty, 2, "pwr.data");
          dataPhi->addIncoming(fastData, fastEnd);
          dataPhi->addIncoming(slowData, slowEnd);
          llvm::Value* view = j.make_value(tagPhi, dataPhi);
          // PropVal's declared-tag guard: the retain then folds away.
          if (po.tag != 0) view = j.emit_field_type_guard(view, po.tag, nm);
          j.emit_value_retain(view);
          b.CreateStore(view, slots[in.a]);
          break;
        }
        case Op::Jump:
          b.CreateBr(blocks.at(in.a));
          break;
        case Op::JumpIfFalse:
        case Op::JumpIfTrue: {
          auto t = j.value_to_bool(load_slot(in.a));
          auto* taken = blocks.at(in.b);
          auto* fall = blocks.at(static_cast<int32_t>(i) + 1);
          if (in.op == Op::JumpIfFalse)
            b.CreateCondBr(t, fall, taken);
          else
            b.CreateCondBr(t, taken, fall);
          break;
        }
        case Op::JumpIfNotNil: {
          auto notNil = b.CreateICmpNE(j.extract_tag(load_slot(in.a)),
                                       b.getInt8(TAG_NIL), "notnil");
          b.CreateCondBr(notNil, blocks.at(in.b),
                         blocks.at(static_cast<int32_t>(i) + 1));
          break;
        }
        case Op::JumpIfNil: {
          auto isNil = b.CreateICmpEQ(j.extract_tag(load_slot(in.a)),
                                      b.getInt8(TAG_NIL), "isnil");
          b.CreateCondBr(isNil, blocks.at(in.b),
                         blocks.at(static_cast<int32_t>(i) + 1));
          break;
        }
        case Op::JumpIfTag: {
          auto tagIs = b.CreateICmpEQ(
              j.extract_tag(load_slot(in.a)),
              b.getInt8(static_cast<uint8_t>(in.c)), "tag.is");
          b.CreateCondBr(tagIs, blocks.at(in.b),
                         blocks.at(static_cast<int32_t>(i) + 1));
          break;
        }
        case Op::MakeClosure: {
          const Chunk& f = p.chunks[in.b];
          auto n = f.capture_src_slots.size();
          // The body's metadata — the parameter names a keyword call binds
          // against, the `mut` bindings `Isolate.spawn` rejects it on, what
          // introspection reports — is a global of THIS module, not a
          // pointer into the compiler's heap: an AOT object outlives the
          // process that wrote it, so a baked address would be dangling by
          // the time the built program ran. Cached per chunk: the globals
          // are constant, so every site naming a chunk gets the same one.
          if (!metas[in.b])
            metas[in.b] = param_meta_global(j, p.chunks[in.b], fns[in.b]);
          auto cls = j.emit_call(
              j.module_->getOrInsertFunction(rt::closure_new, ptrTy, ptrTy,
                                             i64Ty, i64Ty, i64Ty, ptrTy),
              {fns[in.b], b.getInt64(static_cast<int64_t>(n)),
               b.getInt64(f.arity),
               b.getInt64(static_cast<int64_t>(chunk_closure_flags(f))),
               metas[in.b]},
              "cls");
          if (n > 0) {
            auto capsFieldPtr =
                b.CreateStructGEP(j.closureType_, cls, 3, "caps.ptr");
            auto capsArr = b.CreateLoad(ptrTy, capsFieldPtr, "caps");
            for (size_t k = 0; k < n; ++k) {
              auto cellPtr = b.CreateIntToPtr(
                  j.extract_data(load_slot(f.capture_src_slots[k])), ptrTy);
              auto dst = b.CreateInBoundsGEP(
                  ptrTy, capsArr, {b.getInt64(static_cast<int64_t>(k))});
              b.CreateStore(cellPtr, dst);
              j.emit_cell_retain(cellPtr);  // the closure owns a ref
            }
          }
          b.CreateStore(j.make_func(cls), slots[in.a]);
          break;
        }
        case Op::Call:
        case Op::CallM: {
          // One arm for both: a method call differs only in where the arg run
          // starts (its head slot is the receiver) and in what rides the ABI's
          // receiver pair.
          bool meth = in.op == Op::CallM;
          auto [line, col] = chunk_pos_at(c, i);
          auto tgt = chunk_call_target_at(c, i);
          // A borrowed callee reads the cell here and takes no `+1`: the
          // cell's own reference outlives the call, so the retain the copy
          // would have paid — and the release that matched it — are both
          // gone (Chunk::CallTarget::callee_in_cell).
          b.CreateStore(emit_invoke(tgt.callee_in_cell
                                        ? load_cell_value(load_slot(in.b))
                                        : load_slot(in.b),
                                    meth ? in.c : -1, in.c + (meth ? 1 : 0),
                                    in.d, line, col, chunk_argpos_at(c, i),
                                    tgt, chunk_call_name_at(c, i)),
                        slots[in.a]);
          break;
        }
        case Op::CallKw: {
          const Chunk::KwCall& kc = c.kwcalls[in.d];
          auto [line, col] = chunk_pos_at(c, i);
          // Positional arguments report at themselves, keyword ones at the
          // call — see the executor's own arm.
          publish_site(line, col, chunk_argpos_at(c, i));
          int32_t off = kc.has_receiver ? 1 : 0;
          int32_t total = off + kc.n_pos + kc.n_kw + kc.n_splat;
          auto callee = load_slot(in.b);
          // The two cold probes, in the plain call's order: a callable
          // instance becomes both callee and receiver, a class object hands
          // over its `new`. Everything merges through entry-block scratch,
          // the shape the rest of the lowering uses for a per-arm result.
          IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
          auto* calleeSlot = eb.CreateAlloca(j.valueType_, nullptr, "kw.callee");
          auto* selfSlot = eb.CreateAlloca(j.valueType_, nullptr, "kw.self");
          // Set on the `__call__` arm, whose callee comes back at +1 and is
          // called through the entry that owns that count for the call.
          auto* heldSlot = eb.CreateAlloca(b.getInt1Ty(), nullptr, "kw.held");
          b.CreateStore(b.getInt1(false), heldSlot);
          b.CreateStore(callee, calleeSlot);
          b.CreateStore(kc.has_receiver ? load_slot(in.c)
                                        : j.make_value(b.getInt8(TAG_NO_SELF),
                                                       b.getInt64(0)),
                        selfSlot);
          auto probeBB = BasicBlock::Create(j.ctx_, "kw.probe", fn);
          auto readyBB = BasicBlock::Create(j.ctx_, "kw.ready", fn);
          b.CreateCondBr(
              b.CreateICmpEQ(j.extract_tag(callee), b.getInt8(TAG_FUNC)),
              readyBB, probeBB);
          b.SetInsertPoint(probeBB);
          {
            auto ovBB = BasicBlock::Create(j.ctx_, "kw.overload", fn);
            auto ctorBB = BasicBlock::Create(j.ctx_, "kw.ctor", fn);
            auto errBB = BasicBlock::Create(j.ctx_, "kw.err", fn);
            // No positional count to guard (argc 0): the probe at the call's
            // position, where an ambiguous `__call__` raises.
            auto callM = j.emit_value_call(
                j.module_->getOrInsertFunction(rt::class_call_method_checked,
                                               j.valueType_, b.getInt8Ty(),
                                               i64Ty, i64Ty, i64Ty, i64Ty),
                {j.extract_tag(callee), j.extract_data(callee), b.getInt64(0),
                 b.getInt64(line), b.getInt64(col)},
                "kw.method");
            b.CreateCondBr(
                b.CreateICmpEQ(j.extract_tag(callM), b.getInt8(TAG_FUNC)),
                ovBB, ctorBB);
            b.SetInsertPoint(ovBB);
            b.CreateStore(b.getInt1(true), heldSlot);
            j.emit_value_retain(callee);
            if (kc.has_receiver) {
              j.emit_value_release(load_slot(in.c));
              b.CreateStore(j.make_nil(), slots[in.c]);
            }
            b.CreateStore(callee, selfSlot);
            b.CreateStore(callM, calleeSlot);
            b.CreateBr(readyBB);
            b.SetInsertPoint(ctorBB);
            auto ctorV = j.emit_value_call(
                j.module_->getOrInsertFunction(rt::class_new_method,
                                               j.valueType_, b.getInt8Ty(),
                                               i64Ty),
                {j.extract_tag(callee), j.extract_data(callee)}, "kw.ctor.m");
            b.CreateStore(ctorV, calleeSlot);
            auto ctorOkBB = BasicBlock::Create(j.ctx_, "kw.ctor.ok", fn);
            b.CreateCondBr(
                b.CreateICmpEQ(j.extract_tag(ctorV), b.getInt8(TAG_FUNC)),
                ctorOkBB, errBB);
            // The class object becomes the constructor's receiver, as the
            // callable instance does on the arm above.
            b.SetInsertPoint(ctorOkBB);
            j.emit_value_retain(callee);
            if (kc.has_receiver) {
              j.emit_value_release(load_slot(in.c));
              b.CreateStore(j.make_nil(), slots[in.c]);
            }
            b.CreateStore(callee, selfSlot);
            b.CreateBr(readyBB);
            b.SetInsertPoint(errBB);
            if (const char* member = chunk_call_name_at(c, i);
                member && kc.has_receiver) {
              j.emit_method_not_callable(b.getInt64(line), b.getInt64(col),
                                         j.extract_tag(callee), member,
                                         load_slot(in.c));
            } else {
              j.emit_call(j.module_->getOrInsertFunction(
                              rt::type_error_typed, b.getVoidTy(), i64Ty,
                              i64Ty, ptrTy, b.getInt8Ty()),
                          {b.getInt64(line), b.getInt64(col),
                           b.CreateGlobalString("Function"),
                           j.extract_tag(callee)});
            }
            j.close_block_unreachable();
          }
          b.SetInsertPoint(readyBB);
          // The values, in the frame's call area: positionals, then keyword
          // values, then the `**` operands. The resolver consumes every one
          // of them, so the slots are nil'd before the call — it is their
          // only owner from there on, throw paths included.
          int32_t n_vals = total - off;
          std::vector<Constant*> keyPtrs;
          for (const char* k : kc.kw_keys)
            keyPtrs.push_back(j.get_or_create_global_str(
                std::string(_str_sv(k)), ".vm.kwname"));
          llvm::Value* keys =
              kc.n_kw > 0
                  ? j.build_str_ptr_array(keyPtrs, ".vm.kwnames")
                  : ConstantPointerNull::get(cast<PointerType>(ptrTy));
          auto* kwTy = FunctionType::get(
              j.valueType_,
              {ptrTy, b.getInt8Ty(), i64Ty, i64Ty, ptrTy, i64Ty, ptrTy, ptrTy,
               i64Ty, ptrTy, i64Ty, i64Ty},
              false);
          auto* kwEntry = b.CreateSelect(
              b.CreateLoad(b.getInt1Ty(), heldSlot, "kw.held.v"),
              j.module_->getOrInsertFunction(rt::call_with_kwargs_held, kwTy)
                  .getCallee(),
              j.module_->getOrInsertFunction(rt::call_with_kwargs, kwTy)
                  .getCallee(),
              "kw.entry");
          auto res = j.with_call_area(
              slot_values(in.c + off, n_vals), [&](llvm::Value* area) {
                for (int32_t k = 0; k < total; ++k)
                  b.CreateStore(j.make_nil(), slots[in.c + k]);
                auto self = b.CreateLoad(j.valueType_, selfSlot);
                // A run of n Values from the k-th; an empty one is null, as
                // the window's is, so no call is handed a word it did not fill.
                auto at = [&](int32_t k, int64_t n) -> llvm::Value* {
                  return n == 0 ? ConstantPointerNull::get(ptrTy)
                                : b.CreateConstInBoundsGEP1_64(
                                      j.valueType_, area,
                                      static_cast<uint64_t>(k));
                };
                return j.emit_value_call(
                    llvm::FunctionCallee(kwTy, kwEntry),
                    {b.CreateIntToPtr(
                         j.extract_data(
                             b.CreateLoad(j.valueType_, calleeSlot)),
                         ptrTy),
                     j.extract_tag(self), j.extract_data(self),
                     b.getInt64(kc.resolver_n_pos()),
                     at(0, kc.n_pos), b.getInt64(kc.n_kw), keys,
                     at(kc.n_pos, kc.n_kw), b.getInt64(kc.n_splat),
                     at(kc.n_pos + kc.n_kw, kc.n_splat),
                     b.getInt64(line), b.getInt64(col)},
                    "kw.res");
              });
          b.CreateStore(res, slots[in.a]);
          break;
        }
        case Op::RaiseErr: {
          auto [line, col] = chunk_pos_at(c, i);
          j.emit_throw_error(
              reinterpret_cast<const char*>(c.consts[in.b].data),
              std::string(_str_sv(
                  reinterpret_cast<const char*>(c.consts[in.c].data))),
              line, col);
          j.close_block_unreachable();
          // Instructions follow in the same run — the throw is unconditional,
          // so they are dead, but they still need somewhere well-formed to
          // land (a throw inside a region ends its block with an invoke).
          b.SetInsertPoint(BasicBlock::Create(j.ctx_, "raise.after", fn));
          break;
        }
        case Op::Ret: {
          if (c.counts_frame) j.emit_recursion_leave();
          b.CreateStore(load_slot(in.a), retPtr);
          b.CreateRetVoid();
          break;
        }
        case Op::CellNew: {
          // Release the previous generation's cell (null on the first pass),
          // then wrap the value, at the declaration point.
          j.emit_cell_release(
              b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy));
          auto v = load_slot(in.b);
          auto cellPtr = j.emit_call(
              j.module_->getOrInsertFunction(rt::cell_new, ptrTy,
                                             b.getInt8Ty(), i64Ty),
              {j.extract_tag(v), j.extract_data(v)}, "cell");
          if (c.effect != culebra::EffectRole::None)
            b.CreateStore(
                b.CreateLoad(i64Ty, gen_field(offsetof(JitGenRegs, computation))),
                b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), cellPtr,
                                             offsetof(JitCell, computation)));
          b.CreateStore(j.make_long(b.CreatePtrToInt(cellPtr, i64Ty)),
                        slots[in.a]);
          b.CreateStore(j.make_nil(), slots[in.b]);
          break;
        }
        case Op::CellGet: {
          auto v = load_cell_value(load_slot(in.b));
          j.emit_value_retain(v);
          b.CreateStore(v, slots[in.a]);
          break;
        }
        case Op::CellSet: {
          auto cellPtr =
              b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy);
          j.emit_replace_value(
              b.CreateStructGEP(j.cellType_, cellPtr, 1, "cell.vp"),
              load_slot(in.b));
          b.CreateStore(j.make_nil(), slots[in.b]);
          break;
        }
        case Op::CellRelease:
          j.emit_cell_release(
              b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy));
          b.CreateStore(j.make_nil(), slots[in.a]);
          break;
        case Op::BindCapture: {
          auto capsFieldPtr =
              b.CreateStructGEP(j.closureType_, clsArg, 3, "caps.ptr");
          auto capsArr = b.CreateLoad(ptrTy, capsFieldPtr, "caps");
          auto cellSlot = b.CreateInBoundsGEP(ptrTy, capsArr,
                                              {b.getInt64(in.b)}, "cell.slot");
          auto cellPtr = b.CreateLoad(ptrTy, cellSlot, "cell");
          b.CreateStore(j.make_long(b.CreatePtrToInt(cellPtr, i64Ty)),
                        slots[in.a]);
          break;
        }
        case Op::ImmutErr: {
          auto [line, col] = chunk_pos_at(c, i);
          j.emit_immutable_assign_throw(
              reinterpret_cast<const char*>(c.consts[in.a].data),
              static_cast<size_t>(line), static_cast<size_t>(col));
          j.close_block_unreachable();
          break;
        }
        case Op::UnboundErr: {
          auto v = in.c ? load_cell_value(load_slot(in.a)) : load_slot(in.a);
          auto unbound = b.CreateICmpEQ(j.extract_tag(v),
                                        b.getInt8(TAG_NO_SELF), "vm.unbound");
          auto errBB = BasicBlock::Create(j.ctx_, "vm.unbound.err", fn);
          auto okBB = BasicBlock::Create(j.ctx_, "vm.unbound.ok", fn);
          b.CreateCondBr(unbound, errBB, okBB);
          b.SetInsertPoint(errBB);
          auto* nm = reinterpret_cast<const char*>(c.consts[in.b].data);
          j.emit_throw_error("NameError",
                             std::format("undefined variable '{}'", nm),
                             j.current_line_, j.current_column_);
          j.close_block_unreachable();
          b.SetInsertPoint(okBB);
          break;
        }
        case Op::MultifnReg: {
          const Chunk& f = p.chunks[in.d];
          auto nameG = j.get_or_create_global_str(f.multifn_name, ".vm.mfname");
          // The callee chunk's signature as .rodata (emit_multifn_register's
          // arrays, via the shared builder): declared types where it has
          // them, null where the param is untyped.
          // Only the REGULAR parameters take part in dispatch — see the
          // executor's own arm.
          auto regular_end = static_cast<size_t>(
              f.first_kw_only_idx >= 0 ? f.first_kw_only_idx
              : f.kwargs_rest_idx >= 0 ? f.kwargs_rest_idx
                                       : f.arity);
          auto nparams = static_cast<int64_t>(regular_end);
          int64_t min_arity = 0;
          std::vector<llvm::Constant*> nameCs;
          std::vector<llvm::Constant*> typeCs;
          for (size_t k = 0; k < regular_end; ++k) {
            nameCs.push_back(
                j.get_or_create_global_str(f.param_names[k], ".vm.mfpn"));
            typeCs.push_back(
                f.param_types[k].empty()
                    ? llvm::ConstantPointerNull::get(ptrTy)
                    : llvm::cast<llvm::Constant>(j.get_or_create_global_str(
                          f.param_types[k], ".vm.mfpt")));
            if (k >= f.param_has_default.size() || !f.param_has_default[k])
              min_arity++;
          }
          auto namesPtr = j.build_str_ptr_array(nameCs, ".vm.mfnames");
          auto typesPtr = j.build_str_ptr_array(typeCs, ".vm.mftypes");
          auto bodyPtr =
              b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy);
          llvm::Value* intoPtr = llvm::ConstantPointerNull::get(ptrTy);
          if (in.c >= 0)
            intoPtr = b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy);
          auto disp = j.emit_call(
              j.module_->getOrInsertFunction(
                  rt::multifn_register_and_install, ptrTy, ptrTy, ptrTy,
                  ptrTy, ptrTy, i64Ty, i64Ty, i64Ty, ptrTy),
              {nameG, intoPtr, bodyPtr, typesPtr, b.getInt64(nparams),
               b.getInt64(f.variadic ? 1 : 0), b.getInt64(min_arity),
               namesPtr},
              "vm.mf.disp");
          b.CreateStore(j.make_nil(), slots[in.b]);
          b.CreateStore(j.make_func(disp), slots[in.a]);
          break;
        }
        case Op::MfSelf: {
          // 16-byte by-value return — emit_value_call for the Win64 sret ABI.
          auto v = j.emit_value_call(
              j.module_->getOrInsertFunction(rt::multifn_self, j.valueType_,
                                             ptrTy),
              {clsArg}, "mf.self");
          b.CreateStore(v, slots[in.a]);
          break;
        }
        case Op::ClsSelf: {
          auto selfV = load_slot(in.b);
          b.CreateStore(
              j.emit_value_call(
                  j.module_->getOrInsertFunction(rt::class_self, j.valueType_,
                                                 b.getInt8Ty(), i64Ty),
                  {j.extract_tag(selfV), j.extract_data(selfV)}, "cls.self"),
              slots[in.a]);
          break;
        }
        case Op::WkErr: {
          j.emit_call(
              j.module_->getOrInsertFunction(rt::wk_contract_error,
                                             b.getVoidTy(), ptrTy),
              {vm_str_const(in.a, ".vm.wkname")});
          j.close_block_unreachable();
          break;
        }
        case Op::ClassMeta: {
          // The method run is handed over in the frame's call area, and the
          // names ride as .rodata.
          std::vector<llvm::Constant*> nameCs;
          for (const auto& nm : c.name_tables[in.d])
            nameCs.push_back(j.get_or_create_global_str(nm, ".vm.mname"));
          auto namesPtr = in.c ? j.build_str_ptr_array(nameCs, ".vm.mnames")
                               : llvm::ConstantPointerNull::get(ptrTy);
          auto meta = j.with_call_area(
              slot_values(in.b, in.c), [&](llvm::Value* area) {
                for (int32_t k = 0; k < in.c; ++k)  // +1 handed over
                  b.CreateStore(j.make_nil(), slots[in.b + k]);
                return j.emit_call(
                    j.module_->getOrInsertFunction(
                        rt::build_class_meta, ptrTy, ptrTy, ptrTy, ptrTy,
                        i64Ty, i64Ty, ptrTy),
                    {j.get_or_create_global_str(c.name_table_class[in.d],
                                                ".vm.cname"),
                     namesPtr, area, b.getInt64(in.c),
                     b.getInt64(c.name_table_flags[in.d]),
                     j.class_decl_slot(c.name_table_decl[in.d])},
                    "vm.class.meta");
              });
          b.CreateStore(j.make_object(meta), slots[in.a]);
          break;
        }
        case Op::DeriveFn: {
          auto cl = j.emit_call(
              j.module_->getOrInsertFunction(rt::make_derived_method, ptrTy,
                                             i64Ty),
              {b.getInt64(in.b)}, "vm.derive.closure");
          b.CreateStore(j.make_func(cl), slots[in.a]);
          break;
        }
        case Op::RegPack: {
          auto name = vm_str_const(in.a, ".vm.pkg.name");
          auto spec = vm_str_const(in.b, ".vm.pkg.spec");
          if (in.d) {
            j.emit_call(j.module_->getOrInsertFunction(
                            rt::register_packable_enum, b.getVoidTy(), ptrTy,
                            ptrTy),
                        {name, spec});
          } else {
            j.emit_call(
                j.module_->getOrInsertFunction(rt::register_packable,
                                               b.getVoidTy(), ptrTy, ptrTy,
                                               ptrTy),
                {name, spec,
                 b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy)});
          }
          break;
        }
        case Op::ClassObj: {
          auto o = j.emit_call(
              j.module_->getOrInsertFunction(rt::object_new, ptrTy), {},
              "vm.class.ns");
          auto meta = b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy);
          j.emit_call(j.module_->getOrInsertFunction(
                          rt::mark_class, b.getVoidTy(), ptrTy, ptrTy),
                      {o, meta});
          b.CreateStore(j.make_nil(), slots[in.b]);
          b.CreateStore(j.make_object(o), slots[in.a]);
          break;
        }
        case Op::BindStatic: {
          auto v = load_slot(in.c);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::object_bind_static,
                                             b.getVoidTy(), ptrTy, ptrTy,
                                             b.getInt8Ty(), i64Ty),
              {b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy),
               vm_str_const(in.b, ".vm.key"),
               j.extract_tag(v), j.extract_data(v)});
          b.CreateStore(j.make_nil(), slots[in.c]);  // the slot took the +1
          break;
        }
        case Op::MakeInst: {
          // The frame's own ABI arguments, forwarded untouched — the helper
          // consumes each +1 on every exit (the `new` body's ABI, its
          // field-init guard, or its own release loop).
          auto meta = load_slot(in.b);
          auto finit = load_slot(in.b + 1);
          auto body = load_slot(in.b + 2);
          auto clsV = load_slot(in.d);  // the receiver: the class object
          auto inst = j.emit_value_call(
              j.module_->getOrInsertFunction(
                  rt::build_class_instance, j.valueType_, ptrTy, ptrTy,
                  b.getInt8Ty(), i64Ty, b.getInt8Ty(), i64Ty, b.getInt8Ty(),
                  i64Ty, i64Ty, ptrTy),
              {// The instance stores this as its `class` TAG_STRING, so it
               // must be header-backed (the length sits at data[-8]) — a
               // bare C global would make every later read walk garbage.
               j.emit_str_literal(_str_sv(reinterpret_cast<const char*>(
                   c.consts[in.c].data))),
               b.CreateIntToPtr(j.extract_data(meta), ptrTy),
               j.extract_tag(clsV), j.extract_data(clsV),
               j.extract_tag(finit), j.extract_data(finit),
               j.extract_tag(body), j.extract_data(body), nArgs, argsPtr},
              "vm.instance");
          b.CreateStore(inst, slots[in.a]);
          break;
        }
        case Op::ValueBox: {
          const auto& spec = c.value_box_specs[in.c];
          const int64_t n_fields = static_cast<int64_t>(spec.keys.size());
          auto [cacheGlobal, keysArray] = j.build_shape_cache_globals(
              spec.keys, ".value.box", j.value_box_counter_);
          // The field values are scattered across N separate slot allocas
          // (each Chunk slot is its own alloca, not a contiguous array), so
          // they are handed over in the frame's call area, as a call's
          // arguments are.
          auto clsV = load_slot(in.d);
          auto inst = j.with_call_area(
              slot_values(in.b, static_cast<int32_t>(n_fields)),
              [&](llvm::Value* fields) {
                return j.emit_value_call(
                    j.module_->getOrInsertFunction(
                        rt::materialize_value, j.valueType_, ptrTy, ptrTy,
                        i64Ty, ptrTy, ptrTy),
                    {cacheGlobal, keysArray, b.getInt64(n_fields),
                     b.CreateIntToPtr(j.extract_data(clsV), ptrTy), fields},
                    "vm.value.box");
              });
          b.CreateStore(inst, slots[in.a]);
          break;
        }
        case Op::PropPeek: {
          // emit_property_value's own-slot arm, with every other answer a
          // jump to `b` instead of a read: the cache's slot, or the helper's
          // full own-slot lookup (which primes the cache). The helper alone
          // primes this site's cache, and never from a dictionary or a
          // handle, so a shape the cache holds is an ordinary object's.
          auto recv = load_slot(in.d);
          auto missBB = blocks.at(in.b);
          auto objBB = BasicBlock::Create(j.ctx_, "peek.obj", fn);
          auto fastBB = BasicBlock::Create(j.ctx_, "peek.fast", fn);
          auto slowBB = BasicBlock::Create(j.ctx_, "peek.slow", fn);
          auto hitBB = BasicBlock::Create(j.ctx_, "peek.hit", fn);
          b.CreateCondBr(
              b.CreateICmpEQ(j.extract_tag(recv), b.getInt8(TAG_OBJECT)),
              objBB, missBB);
          b.SetInsertPoint(objBB);
          auto objPtr = b.CreateIntToPtr(j.extract_data(recv), ptrTy);
          auto [icTy, icGlobal] = j.emit_prop_ic_global();
          auto probe = j.emit_ic_probe(objPtr, icTy, icGlobal);
          b.CreateCondBr(probe.match, fastBB, slowBB);
          b.SetInsertPoint(fastBB);
          auto fastPtr = j.emit_object_entry_ptr(
              objPtr, j.emit_ic_slot(probe.entry, "ic.off"));
          b.CreateBr(hitBB);
          b.SetInsertPoint(slowBB);
          auto slowPtr = j.emit_call(
              j.module_->getOrInsertFunction(rt::prop_peek, ptrTy, ptrTy,
                                             ptrTy, ptrTy),
              {objPtr,
               j.get_or_create_global_str(c.prop_sites[in.c].key,
                                          ".vm.propname"),
               icGlobal},
              "peek.slow");
          auto slowEnd = b.GetInsertBlock();
          b.CreateCondBr(b.CreateIsNull(slowPtr), missBB, hitBB);
          b.SetInsertPoint(hitBB);
          auto at = b.CreatePHI(ptrTy, 2, "peek.at");
          at->addIncoming(fastPtr, fastBB);
          at->addIncoming(slowPtr, slowEnd);
          auto v = j.emit_load_elem(at);
          j.emit_value_retain(v);
          b.CreateStore(v, slots[in.a]);
          b.CreateBr(blocks.at(static_cast<int32_t>(i) + 1));
          break;
        }
        case Op::ValueUnbox: {
          auto objPtr =
              b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy);
          for (int32_t k = 0; k < in.c; ++k)
            b.CreateStore(j.emit_load_elem(j.emit_object_entry_ptr(
                              objPtr, b.getInt64(k))),
                          slots[in.a + k]);
          break;
        }
        case Op::ValueStore: {
          const auto& vs = c.value_store_specs[in.d];
          auto stored = j.with_call_area(
              slot_values(in.b, vs.n), [&](llvm::Value* area) {
                return j.emit_value_call(
                    j.module_->getOrInsertFunction(
                        rt::value_store, j.valueType_, ptrTy, ptrTy, ptrTy,
                        ptrTy, ptrTy, i64Ty, i64Ty, i64Ty, i64Ty),
                    {b.CreateIntToPtr(j.extract_data(load_slot(vs.recv)),
                                      ptrTy),
                     j.get_or_create_global_str(c.prop_sites[in.c].key,
                                                ".vm.propname"),
                     j.emit_prop_set_ic_global().second,
                     b.CreateIntToPtr(j.extract_data(load_slot(vs.box)),
                                      ptrTy),
                     area, j.current_line_val(), j.current_column_val(),
                     b.getInt64(vs.dot >> 32),
                     b.getInt64(vs.dot & 0xffffffff)},
                    "vm.value.store");
              });
          b.CreateStore(stored, slots[in.a]);
          break;
        }
        case Op::FieldsInit: {
          // The site's shape cache is a private global, filled on first
          // execution the same lazy way ObjectNewShaped's is (a Shape* is a
          // per-process pointer); the starting values are an immutable
          // `[2n x i64]` of (tag, data) pairs, the C-side JitValue layout.
          const auto& spec = c.field_layout_specs[in.b];
          auto n = static_cast<int64_t>(spec.keys.size());
          auto [cacheGlobal, keysArray] = j.build_shape_cache_globals(
              spec.keys, ".fields.init", j.fields_init_counter_);
          auto table = [&](Constant* init, const char* name) {
            return new llvm::GlobalVariable(
                *j.module_, init->getType(), /*isConstant=*/true,
                llvm::GlobalValue::PrivateLinkage, init, name);
          };
          std::vector<Constant*> words;
          for (const auto& z : spec.starts) {
            words.push_back(b.getInt64(z.tag));
            // A String is one of the chunk's own literals, whose data is an
            // address in the compiling process — re-emit it as module
            // .rodata, exactly as LoadConst does, or the built binary reads
            // a pointer into a heap that no longer exists.
            words.push_back(
                z.tag == TAG_STRING
                    ? ConstantExpr::getPtrToInt(
                          j.emit_str_literal(_str_sv(
                              reinterpret_cast<const char*>(z.data))),
                          i64Ty)
                    : b.getInt64(z.data));
          }
          auto* startsGlobal = table(
              llvm::ConstantArray::get(ArrayType::get(i64Ty, words.size()),
                                       words),
              ".fields.init.starts");
          auto* typesGlobal = table(
              llvm::ConstantDataArray::get(
                  j.ctx_, llvm::ArrayRef<uint8_t>(spec.types)),
              ".fields.init.types");
          // A Named field's annotation, null for the others.
          std::vector<Constant*> annPtrs;
          for (const char* a : spec.annotations)
            annPtrs.push_back(
                a ? j.get_or_create_global_str(a, ".fields.init.ann")
                  : static_cast<Constant*>(ConstantPointerNull::get(ptrTy)));
          auto annArray = j.build_str_ptr_array(annPtrs, ".fields.init.anns");
          // The constructor arguments, borrowed, and the field of each.
          std::vector<llvm::Value*> given;
          for (const auto& from : spec.given_slots)
            given.push_back(from.is_cell ? load_cell_value(load_slot(from.slot))
                                         : load_slot(from.slot));
          auto* givenGlobal =
              table(llvm::ConstantDataArray::get(
                        j.ctx_, llvm::ArrayRef<int32_t>(spec.given)),
                    ".fields.init.given");
          j.with_call_area(given, [&](llvm::Value* area) {
            return j.emit_call(
                j.module_->getOrInsertFunction(
                    rt::object_fields_init, b.getVoidTy(), ptrTy, ptrTy, ptrTy,
                    i64Ty, ptrTy, ptrTy, ptrTy, ptrTy, ptrTy, i64Ty, i64Ty,
                    i64Ty),
                {b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy),
                 cacheGlobal, keysArray, b.getInt64(n), startsGlobal,
                 typesGlobal, annArray, area, givenGlobal,
                 b.getInt64(static_cast<int64_t>(given.size())),
                 j.current_line_val(), j.current_column_val()});
          });
          break;
        }
        case Op::FieldInit: {
          auto self = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::run_field_init, b.getVoidTy(),
                                             ptrTy, b.getInt8Ty(), i64Ty),
              {b.CreateIntToPtr(j.extract_data(load_slot(in.a)), ptrTy),
               j.extract_tag(self), j.extract_data(self)});
          break;
        }
        case Op::SelfMerge: {
          auto abi = load_slot(in.b);  // kept: the merge is a +1 of its own
          auto merged = j.emit_value_call(
              j.module_->getOrInsertFunction(rt::self_merge, j.valueType_,
                                             b.getInt8Ty(), i64Ty, ptrTy,
                                             b.getInt8Ty()),
              {j.extract_tag(abi), j.extract_data(abi),
               b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy),
               b.getInt8(in.d)},
              "vm.self");
          b.CreateStore(merged, slots[in.a]);
          break;
        }
        case Op::TraitReset:
          j.emit_call(
              j.module_->getOrInsertFunction(rt::trait_defaults_reset,
                                             b.getVoidTy(), ptrTy),
              {vm_str_const(in.a, ".vm.tname")});
          break;
        case Op::TraitDefault: {
          auto fn = load_slot(in.c);
          b.CreateStore(j.make_nil(), slots[in.c]);  // the registry takes it
          j.emit_call(
              j.module_->getOrInsertFunction(rt::register_trait_default,
                                             b.getVoidTy(), ptrTy, ptrTy,
                                             ptrTy),
              {vm_str_const(in.a, ".vm.tname"),
               vm_str_const(in.b, ".vm.tmethod"),
               b.CreateIntToPtr(j.extract_data(fn), ptrTy)});
          break;
        }
        case Op::TraitReg:
          j.emit_call(
              j.module_->getOrInsertFunction(rt::register_trait,
                                             b.getVoidTy(), ptrTy, ptrTy,
                                             ptrTy),
              {vm_str_const(in.a, ".vm.tname"),
               vm_str_const(in.b, ".vm.tspec"),
               vm_str_const(in.c, ".vm.tsuper")});
          break;
        case Op::PosSnap: {
          int64_t def = c.consts[in.b].data;
          if (in.c < 0) {
            // param_pos without an argument index, inlined: every library
            // function's prologue runs it (Cleanup::site_slot).
            auto i8Ty = b.getInt8Ty();
            auto ts = j.thread_state_ptr();
            auto line = b.CreateLoad(
                i64Ty, b.CreateConstInBoundsGEP1_64(
                           i8Ty, ts, offsetof(JitThreadState, call_line)),
                "call.line");
            auto col = b.CreateLoad(
                i64Ty, b.CreateConstInBoundsGEP1_64(
                           i8Ty, ts, offsetof(JitThreadState, call_col)),
                "call.col");
            auto site = b.CreateOr(
                b.CreateShl(line, 32),
                b.CreateAnd(col, b.getInt64(0xffffffff)), "call.site");
            auto packed = b.CreateSelect(
                b.CreateICmpNE(line, b.getInt64(0)), site, b.getInt64(def),
                "vm.errpos");
            b.CreateStore(j.make_value(b.getInt8(TAG_LONG), packed),
                          slots[in.a]);
            break;
          }
          auto packed = j.emit_call(
              j.module_->getOrInsertFunction(rt::param_pos, i64Ty, i64Ty,
                                             i64Ty, i64Ty),
              {b.getInt64(in.c), b.getInt64(def >> 32),
               b.getInt64(def & 0xffffffff)},
              "vm.errpos");
          b.CreateStore(j.make_value(b.getInt8(TAG_LONG), packed),
                        slots[in.a]);
          break;
        }
        case Op::ChkTypeAt: {
          auto v = load_slot(in.a);
          auto [line, col] = chunk_pos_at(c, i);
          llvm::Value* lineV = b.getInt64(line);
          llvm::Value* colV = b.getInt64(col);
          if (in.d >= 0) {
            auto packed = j.extract_data(load_slot(in.d));
            lineV = b.CreateLShr(packed, b.getInt64(32));
            colV = b.CreateAnd(packed, b.getInt64(0xffffffff));
          }
          const auto& type = c.type_sites[in.b]->text;
          j.emit_call(
              j.module_->getOrInsertFunction(rt::type_check, b.getVoidTy(),
                                             b.getInt8Ty(), i64Ty, ptrTy,
                                             ptrTy, ptrTy, i64Ty, i64Ty),
              {j.extract_tag(v), j.extract_data(v), j.type_site_cache(type),
               j.get_or_create_global_str(type, ".vm.chktype"),
               vm_str_const(in.c, ".vm.chkctx"), lineV, colV});
          break;
        }
        case Op::ChkArg: {
          auto [line, col] = chunk_pos_at(c, i);
          auto v = load_slot(in.a);
          const auto& type = c.type_sites[in.b]->text;
          j.emit_call(
              j.module_->getOrInsertFunction(rt::type_check_param,
                                             b.getVoidTy(), b.getInt8Ty(),
                                             i64Ty, ptrTy, ptrTy, ptrTy,
                                             i64Ty, i64Ty, i64Ty),
              {j.extract_tag(v), j.extract_data(v), j.type_site_cache(type),
               j.get_or_create_global_str(type, ".vm.chktype"),
               vm_str_const(in.c, ".vm.chkctx"), b.getInt64(in.d),
               b.getInt64(line), b.getInt64(col)});
          break;
        }
        case Op::ArgTag: {
          // What the entry check just accepted, written back as constants:
          // every read below the prologue then sees a settled tag, which is
          // what lets a chain of built-in calls on the parameter fold (the
          // receiver switch in emit_size_probe and friends collapses to the
          // set's own arms). One tag is a constant; several are a select
          // among them keyed on the tag itself, which LLVM folds a switch on
          // into a branch between those arms, and a compare against any
          // other tag into false. The payload is untouched.
          auto v = load_slot(in.a);
          auto set = static_cast<CulebraTagSet>(in.b);
          auto actual = j.extract_tag(v);
          llvm::Value* tag = nullptr;
          for (int8_t t = 15; t >= 0; --t) {
            if (!_culebra_tag_set_has(set, t)) continue;
            tag = tag ? b.CreateSelect(b.CreateICmpEQ(actual, b.getInt8(t)),
                                       b.getInt8(t), tag)
                      : b.getInt8(t);
          }
          b.CreateStore(j.make_value(tag, j.extract_data(v)), slots[in.a]);
          break;
        }
        case Op::JumpIfFilled: {
          auto unf = b.CreateICmpEQ(j.extract_tag(load_slot(in.a)),
                                    b.getInt8(TAG_UNFILLED), "arg.unf");
          b.CreateCondBr(unf, blocks.at(static_cast<int32_t>(i) + 1),
                         blocks.at(in.b));
          break;
        }
        case Op::ArgsRest: {
          // The caller's `+1` on each overflow argument moves into the
          // Array; the prologue left them alone for this chunk.
          b.CreateStore(
              j.make_array(j.emit_call(
                  j.module_->getOrInsertFunction(rt::args_slice_to_array,
                                                 ptrTy, ptrTy, i64Ty, i64Ty),
                  {argsPtr, b.CreateLoad(i64Ty, argsFromSlot), nArgs},
                  "args.arr")),
              slots[in.a]);
          break;
        }
        case Op::KwRest: {
          // The marked Object arrives already owned by this slot; anything
          // else means no keyword content reached the call.
          auto v = load_slot(in.a);
          auto markedBB = BasicBlock::Create(j.ctx_, "kwrest.take", fn);
          auto emptyBB = BasicBlock::Create(j.ctx_, "kwrest.empty", fn);
          auto joinBB = BasicBlock::Create(j.ctx_, "kwrest.done", fn);
          b.CreateCondBr(b.CreateICmpEQ(j.extract_tag(v),
                                        b.getInt8(TAG_KWREST)),
                         markedBB, emptyBB);
          b.SetInsertPoint(markedBB);
          b.CreateStore(j.make_value(b.getInt8(TAG_OBJECT), j.extract_data(v)),
                        slots[in.a]);
          b.CreateBr(joinBB);
          b.SetInsertPoint(emptyBB);
          b.CreateStore(
              j.make_object(j.emit_call(
                  j.module_->getOrInsertFunction(rt::object_new, ptrTy), {},
                  "kwrest.new")),
              slots[in.a]);
          b.CreateBr(joinBB);
          b.SetInsertPoint(joinBB);
          break;
        }
        case Op::RecEnter: {
          auto d = j.emit_recursion_enter();
          if (in.a && depthSlot) b.CreateStore(d, depthSlot);
          break;
        }
        case Op::RecLeave:
          j.emit_recursion_leave();
          break;
        case Op::ModuleEnter:
          break;  // no code: it moves the line table to another file
        case Op::NsGet: {
          // The JIT's own bare-builtin slow path; nothrow for allowlisted
          // names, so a plain call even inside a region.
          auto* nm = reinterpret_cast<const char*>(c.consts[in.b].data);
          b.CreateStore(j.emit_builtin_var_get(nm), slots[in.a]);
          break;
        }
        case Op::SetOpPos:
          // Uses the JIT's own emitter (rt::set_op_pos over the current
          // position state, already fed from this instruction's table row).
          j.emit_set_op_pos();
          break;
        case Op::BoundPos:
          // Same shape: the UFCS boundary publish over this row's position.
          j.emit_set_call_boundary();
          break;
        case Op::Disp: {
          auto v = load_slot(in.b);
          j.emit_set_op_pos();  // a __str__'s entry site
          auto s = j.emit_call(
              j.module_->getOrInsertFunction(rt::value_to_display, ptrTy,
                                             b.getInt8Ty(), i64Ty),
              {j.extract_tag(v), j.extract_data(v)}, "disp");
          b.CreateStore(j.make_string(s), slots[in.a]);
          break;
        }
        case Op::Fmt: {
          auto v = load_slot(in.b);
          // d=1: the spec was assembled into a register by the pieces above.
          llvm::Value* specPtr =
              in.d ? b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy)
                   : vm_str_const(in.c, ".fmtspec");
          auto [line, col] = chunk_pos_at(c, i);
          auto s = j.emit_call(
              j.module_->getOrInsertFunction(rt::format_value, ptrTy,
                                             b.getInt8Ty(), i64Ty, ptrTy,
                                             i64Ty, i64Ty),
              {j.extract_tag(v), j.extract_data(v), specPtr, b.getInt64(line),
               b.getInt64(col)},
              "fmt");
          b.CreateStore(j.make_string(s), slots[in.a]);
          break;
        }
        case Op::StrCat: {
          auto l = b.CreateIntToPtr(j.extract_data(load_slot(in.b)), ptrTy);
          auto r = b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy);
          auto s = j.emit_call(
              j.module_->getOrInsertFunction(rt::str_concat, ptrTy, ptrTy,
                                             ptrTy),
              {l, r}, "concat");
          b.CreateStore(j.make_string(s), slots[in.a]);
          break;
        }
        case Op::Throw: {
          auto v = load_slot(in.a);
          b.CreateStore(j.make_nil(), slots[in.a]);
          auto [line, col] = chunk_pos_at(c, i);
          j.emit_call(j.module_->getOrInsertFunction(
                          rt::throw_, b.getVoidTy(), b.getInt8Ty(), i64Ty,
                          i64Ty, i64Ty),
                      {j.extract_tag(v), j.extract_data(v),
                       b.getInt64(line), b.getInt64(col)});
          j.close_block_unreachable();
          break;
        }
        case Op::Rethrow: {
          auto v = load_slot(in.a);
          auto at = j.extract_data(load_slot(in.b));
          b.CreateStore(j.make_nil(), slots[in.a]);
          j.emit_call(j.module_->getOrInsertFunction(
                          rt::rethrow_caught, b.getVoidTy(), b.getInt8Ty(),
                          i64Ty, i64Ty),
                      {j.extract_tag(v), j.extract_data(v), at});
          j.close_block_unreachable();
          break;
        }
        case Op::CaughtPos: {
          // A plain read of the carrier: nothrow, like get_thrown_tag.
          auto packed = b.CreateCall(
              j.module_->getOrInsertFunction(rt::get_thrown_pos, i64Ty), {},
              "caught.pos");
          b.CreateStore(j.make_long(packed), slots[in.a]);
          break;
        }
        case Op::DeferMark: {
          // defer_mark is nothrow: a plain call, like the JIT's marks.
          auto m = b.CreateCall(j.module_->getFunction(rt::defer_mark), {},
                                "defer.mark");
          b.CreateStore(j.make_long(m), slots[in.a]);
          break;
        }
        case Op::DeferPush: {
          auto v = load_slot(in.a);
          b.CreateCall(j.module_->getFunction(rt::defer_push),
                       {j.extract_tag(v), j.extract_data(v)});
          break;
        }
        case Op::DeferRunTo:
          // May throw (a defer body throws): emit_call routes the unwind
          // edge through the enclosing region's pad / the frame pad.
          j.emit_call(j.module_->getFunction(rt::defer_run_to),
                      {j.extract_data(load_slot(in.a))});
          break;
        case Op::ForOpen: {
          auto [line, col] = chunk_pos_at(c, i);
          auto& cur = for_cursor(in.a);
          // A fresh walk: the latch belongs to this execution, not to the
          // previous one that left the slot behind.
          b.CreateStore(j.make_long(b.getInt64(0)),
                        slots[in.a + kForDisposed]);
          auto head = j.emit_for_open_dispatch(
              cur, load_slot(in.a + kForIterable), slots[in.a + kForSetArr],
              slots[in.a + kForSrc], static_cast<size_t>(line),
              static_cast<size_t>(col));
          b.SetInsertPoint(head);
          break;
        }
        case Op::ForNext: {
          auto& cur = for_cursor(in.a);
          int32_t line = in.c, col = in.d;  // baked at the emit site
          auto advArrayBB = BasicBlock::Create(j.ctx_, "vm.for.adv.arr", fn);
          auto advProtoBB = BasicBlock::Create(j.ctx_, "vm.for.adv.proto", fn);
          auto advStringBB = BasicBlock::Create(j.ctx_, "vm.for.adv.str", fn);
          auto advSharedBB =
              BasicBlock::Create(j.ctx_, "vm.for.adv.shared", fn);
          auto kindV = b.CreateLoad(b.getInt8Ty(), cur.kind, "vm.for.kind");
          auto sw = b.CreateSwitch(kindV, advArrayBB, 4);
          sw->addCase(b.getInt8(FOR_ARRAY), advArrayBB);
          sw->addCase(b.getInt8(FOR_PROTO), advProtoBB);
          sw->addCase(b.getInt8(FOR_STRING), advStringBB);
          sw->addCase(b.getInt8(FOR_SHARED), advSharedBB);
          auto* bodyBB = blocks.at(static_cast<int32_t>(i) + 1);
          auto* exitBB = blocks.at(in.b);
          j.emit_for_advance_array(cur, advArrayBB, bodyBB, exitBB);
          j.emit_for_advance_protocol(cur, advProtoBB, bodyBB, exitBB,
                                      static_cast<size_t>(line),
                                      static_cast<size_t>(col));
          j.emit_for_advance_string(cur, advStringBB, bodyBB, exitBB);
          j.emit_for_advance_shared(cur, advSharedBB, bodyBB, exitBB);
          break;
        }
        case Op::ForDispose: {
          auto [line, col] = chunk_pos_at(c, i);
          emit_for_dispose(in.a, in.d != 0, line, col);
          break;
        }
        case Op::ForPrep: {
          auto [line, col] = chunk_pos_at(c, i);
          j.emit_range_step_check(j.extract_data(load_slot(in.a + 2)), line,
                                  col);
          b.CreateStore(j.make_long(b.getInt64(0)), slots[in.a + 3]);
          b.CreateBr(blocks.at(in.b));
          break;
        }
        case Op::ForLoop: {
          // RangeBounds::done()/take() spelled as IR; inclusive is the
          // instruction's `d` immediate, so the compares are picked here.
          auto cur = j.extract_data(load_slot(in.a));
          auto end = j.extract_data(load_slot(in.a + 1));
          auto step = j.extract_data(load_slot(in.a + 2));
          auto exhausted = b.CreateICmpNE(
              j.extract_data(load_slot(in.a + 3)), b.getInt64(0));
          auto up = in.d ? b.CreateICmpSGT(cur, end)
                         : b.CreateICmpSGE(cur, end);
          auto down = in.d ? b.CreateICmpSLT(cur, end)
                           : b.CreateICmpSLE(cur, end);
          auto step_pos = b.CreateICmpSGT(step, b.getInt64(0));
          auto done =
              b.CreateOr(exhausted, b.CreateSelect(step_pos, up, down));
          auto advBB = BasicBlock::Create(j.ctx_, "for.adv", fn);
          b.CreateCondBr(done, blocks.at(static_cast<int32_t>(i) + 1), advBB);
          b.SetInsertPoint(advBB);
          auto sadd = Intrinsic::getOrInsertDeclaration(
              j.module_, Intrinsic::sadd_with_overflow, {i64Ty});
          auto res = b.CreateCall(sadd, {cur, step});
          b.CreateStore(j.make_long(b.CreateExtractValue(res, 0)),
                        slots[in.a]);
          b.CreateStore(
              j.make_long(b.CreateZExt(b.CreateExtractValue(res, 1), i64Ty)),
              slots[in.a + 3]);
          j.emit_value_release(load_slot(in.c));
          b.CreateStore(j.make_long(cur), slots[in.c]);
          b.CreateBr(blocks.at(in.b));
          break;
        }
        case Op::Println: {
          auto v = load_slot(in.a);
          j.emit_set_op_pos();  // the too-deep walk's backfill anchor
          j.emit_call(j.module_->getFunction(rt::println),
                      {j.extract_tag(v), j.extract_data(v)});
          break;
        }
        case Op::ToFloat:
          b.CreateStore(j.emit_to_float_step(load_slot(in.b)), slots[in.a]);
          break;
        case Op::NsCall: {
          auto [line, col] = chunk_pos_at(c, i);
          b.CreateStore(j.emit_ns_call(static_cast<NsFn>(in.c),
                                       slot_values(in.b, in.d), line, col),
                        slots[in.a]);
          break;
        }
        case Op::Safepoint:
          j.emit_safepoint();
          break;
        case Op::DropSuppress:
          b.CreateCall(
              j.module_->getOrInsertFunction(rt::set_drop_suppressed,
                                             b.getVoidTy(), b.getInt8Ty()),
              {b.getInt8(static_cast<int8_t>(in.a))});
          break;
        case Op::BArity: {
          auto r = load_slot(in.a);
          auto tag = j.extract_tag(r);
          for (const auto& arm : c.arity_checks[in.b]) {
            auto badBB = BasicBlock::Create(j.ctx_, "barity.bad", fn);
            auto okBB = BasicBlock::Create(j.ctx_, "barity.ok", fn);
            llvm::Value* hit = nullptr;
            if (arm.tag >= 0) {
              hit = b.CreateICmpEQ(tag, b.getInt8(arm.tag));
            } else {
              // object_has probes the pointer, so both questions are only
              // safe once the tag is known — the JIT's own arm order.
              auto shapeBB = BasicBlock::Create(j.ctx_, "barity.shape", fn);
              b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(TAG_OBJECT)),
                             shapeBB, okBB);
              b.SetInsertPoint(shapeBB);
              auto objPtr = b.CreateIntToPtr(j.extract_data(r), ptrTy);
              auto name = std::string(_str_sv(reinterpret_cast<const char*>(
                  c.consts[arm.name_k].data)));
              // Exec's arm: a trait default counts as the receiver's own.
              auto own = j.emit_call(
                  j.module_->getOrInsertFunction(
                      rt::object_has_or_trait_default, b.getInt1Ty(), ptrTy,
                      ptrTy),
                  {objPtr, j.get_or_create_global_str(name, ".vm.barity.name")},
                  "barity.own");
              // A view never takes the table's diagnostic —
              // Exec::object_takes_builtin_table, in IR.
              auto plain = b.CreateICmpEQ(
                  j.emit_call(j.module_->getOrInsertFunction(
                                  rt::nc_receiver_kind, b.getInt8Ty(), i64Ty),
                              {j.extract_data(r)}, "barity.kind"),
                  b.getInt8(0));
              hit = b.CreateAnd(plain, b.CreateNot(own));
              if (arm.tag == Chunk::kArityIter)
                hit = b.CreateAnd(hit, j.emit_is_sequence_object(objPtr));
            }
            b.CreateCondBr(hit, badBB, okBB);
            b.SetInsertPoint(badBB);
            j.emit_throw_error(
                reinterpret_cast<const char*>(c.consts[arm.kind_k].data),
                std::string(_str_sv(reinterpret_cast<const char*>(
                    c.consts[arm.msg_k].data))),
                arm.line, arm.col);
            j.close_block(okBB);
            b.SetInsertPoint(okBB);
          }
          break;
        }
        case Op::LazyNsReg: {
          auto v = load_slot(in.b);
          j.emit_call(
              j.module_->getOrInsertFunction(rt::lazy_ns_register,
                                             b.getVoidTy(), ptrTy,
                                             b.getInt8Ty(), i64Ty),
              {j.emit_str_literal(std::string(_str_sv(
                   reinterpret_cast<const char*>(c.consts[in.c].data)))),
               j.extract_tag(v), j.extract_data(v)});
          break;
        }
        case Op::FnHandle: {
          // The frame's cached handle (slot `d`, which owns it) is the
          // helper's in/out argument: it crosses in the call area and is
          // read back from there into its slot.
          auto selfV = load_slot(in.b);
          auto cls = b.CreateIntToPtr(j.extract_data(load_slot(in.c)), ptrTy);
          auto handle = j.with_call_area(
              slot_values(in.d, 1), [&](llvm::Value* cache) {
                auto h = j.emit_value_call(
                    j.module_->getOrInsertFunction(
                        rt::fn_handle, j.valueType_, b.getInt8Ty(), i64Ty,
                        ptrTy, ptrTy),
                    {j.extract_tag(selfV), j.extract_data(selfV), cls, cache},
                    "fn.handle");
                b.CreateStore(b.CreateLoad(j.valueType_, cache), slots[in.d]);
                return h;
              });
          b.CreateStore(handle, slots[in.a]);
          break;
        }
        case Op::OwnedMark:
          // next_id sits at offset 0 of the hot fields, which the JIT's own
          // scope entry loads the same way.
          b.CreateStore(b.CreateLoad(i64Ty, b.CreateIntToPtr(
                                                j.owned_hot_ptr(), ptrTy)),
                        owned_mark_ptr(in.a));
          break;
        case Op::OwnedExit:
          j.emit_owned_scope_exit(load_owned_mark(in.a));
          break;
        case Op::ReplCell:
        case Op::ReplBind:
          // REPL-only, and the REPL runs on the executor: it is tier 0, and
          // a line is never a hot loop (include/repl.h — the same reason
          // `--jit` does not get its own REPL). No lane emits these into a
          // chunk this pass can be handed, so there is nothing here to
          // write that could be tested.
          throw std::runtime_error("vm: REPL op in a lowered chunk");
        case Op::DbgStmt:
          // Only a forced boundary reaches this pass: a debug session runs
          // on the executor (it reads register windows and frame stacks
          // that native code does not keep), so `--debug` — where the
          // `debugger` statement is the only boundary emitted — is the one
          // mode a lowered chunk carries. Same minimal break as the JIT's.
          if (!in.a) throw std::runtime_error("vm: step boundary in a lowered chunk");
          j.emit_call(j.module_->getOrInsertFunction(
                          rt::debugger_break, b.getVoidTy(), ptrTy, i64Ty,
                          i64Ty),
                      {b.CreateGlobalString(p.source_path, ".dbgpath"),
                       b.getInt64(static_cast<int64_t>(j.current_line_)),
                       b.getInt64(static_cast<int64_t>(j.current_column_))});
          break;
        case Op::Halt:
          b.CreateRetVoid();
          break;
        case Op::GenStart:
          if (c.counts_frame) j.emit_recursion_leave();
          gen_suspend(i);
          break;
        case Op::Yield: {
          auto v = load_slot(in.a);
          b.CreateStore(j.make_nil(), slots[in.a]);
          b.CreateStore(v, retPtr);
          b.CreateStore(b.getInt64(1),
                        gen_field(offsetof(JitGenRegs, yielded)));
          gen_suspend(i);
          break;
        }
      }
    }
    j.current_lpad_ = nullptr;
    di.pads();
    if (stats) stats->at("[unwind]");
    auto release_slot_ir = [&](int32_t s, bool as_cell) {
      if (s < 0 || s >= c.num_slots) return;
      if (as_cell)
        j.emit_cell_release(
            b.CreateIntToPtr(j.extract_data(load_slot(s)), ptrTy));
      else
        j.emit_value_release(load_slot(s));
      b.CreateStore(j.make_nil(), slots[s]);
    };
    // A temp rung calls the release helper alone, whose own first act is the
    // refcount test: the inline test made two blocks per release on a throw's
    // path, and every rung of the shared ladders carried it (−9% translation
    // of the largest functions, the ordinary path unchanged).
    auto release_slot_untested = [&](int32_t s, bool) {
      if (s < 0 || s >= c.num_slots) return;
      auto v = load_slot(s);
      j.emit_refcount_call(rt::value_release, j.extract_tag(v),
                           j.extract_data(v));
      b.CreateStore(j.make_nil(), slots[s]);
    };
    auto restoreFn = j.module_->getOrInsertFunction(rt::recursion_restore,
                                                    b.getVoidTy(), i64Ty);
    // The block that releases slot `s` and continues into `next`, made once
    // per (slot, as a cell, next): an unwind ladder is a chain of these, and
    // ladders that end alike share the rungs they have in common.
    using Rungs = std::map<std::tuple<int32_t, bool, BasicBlock*>, BasicBlock*>;
    auto rung = [&](Rungs& rungs, const char* name, int32_t s, bool as_cell,
                    BasicBlock* next, auto&& release) {
      auto [it, fresh] = rungs.try_emplace({s, as_cell, next}, nullptr);
      if (!fresh) return it->second;
      auto* bb = BasicBlock::Create(j.ctx_, std::format("{}{}", name, s), fn);
      auto* saved = b.GetInsertBlock();
      b.SetInsertPoint(bb);
      release(s, as_cell);
      b.CreateBr(next);
      b.SetInsertPoint(saved);
      return it->second = bb;
    };

    // The temp preludes first: their branches are what keep the scope bodies
    // they continue into alive (a body nothing reaches is erased).
    //
    // A scope's entries share one descent chain rather than each carrying its
    // own copy of the releases — the frame ladder's shape. The abandoned sets
    // of one scope are stacks with a common floor, so a set that is another's
    // prefix costs no rung of its own, and the whole scope continues the
    // unwind through a single branch at the foot.
    std::map<int32_t, std::vector<const TempPad*>> temps_by_scope;
    for (const auto& tp : temp_pads) temps_by_scope[tp.scope].push_back(&tp);
    for (const auto& [k, group] : temps_by_scope) {
      JIT::CleanupPad pad(j, bodies[static_cast<size_t>(k)]);
      BasicBlock* foot = nullptr;
      Rungs rungs;
      // The block that releases `t.back()` and descends the rest, building
      // whatever rungs of the chain do not exist yet.
      auto rung_for = [&](const std::vector<int32_t>& t) {
        if (!foot) foot = BasicBlock::Create(j.ctx_, "vm.temps.done", fn);
        BasicBlock* next = foot;
        for (int32_t s : t)
          next = rung(rungs, "vm.temps.rel", s, /*as_cell=*/false, next,
                      release_slot_untested);
        return next;
      };
      for (const auto* tp : group) {
        if (!pad.open(tp->bb, "vm.temps.exc")) continue;
        auto* entry = b.GetInsertBlock();
        auto* target = rung_for(tp->temps);
        b.SetInsertPoint(entry);
        b.CreateBr(target);
      }
      // The branch the pad's destructor emits belongs at the foot, where
      // every entry has finished descending.
      if (foot) b.SetInsertPoint(foot);
    }

    // Then the scope pads: enter_pad's prelude, the bindings released in
    // reverse declaration order, then leave_pad.
    bool hush_frame = c.suppress_frame_drop;
    auto suppress = [&](int v) {
      b.CreateCall(j.module_->getOrInsertFunction(rt::set_drop_suppressed,
                                                  b.getVoidTy(),
                                                  b.getInt8Ty()),
                   {b.getInt8(static_cast<int8_t>(v))});
    };
    // A scope's pending defers (Exec::unwind's `replaced`): a defer that
    // throws replaces the exception this pad carries and the ladder goes on
    // with it — the relay swaps the carried exception and rejoins, so the
    // bindings below still release and the enclosing pads see the
    // replacement. Returns whether the scope's own defer threw, for a try
    // scope to read; nullptr when the scope declares none.
    auto run_defers = [&](const Chunk::Cleanup& cu) -> llvm::Value* {
      if (cu.defer_mark_slot < 0) return nullptr;
      auto markV = b.CreateLoad(j.valueType_, slots[cu.defer_mark_slot]);
      auto ranBB = BasicBlock::Create(j.ctx_, "vm.scope.defers.ran", fn);
      auto relayBB = BasicBlock::Create(j.ctx_, "vm.scope.defer.exc", fn);
      auto* fromBB = b.GetInsertBlock();
      b.CreateInvoke(j.module_->getFunction(rt::defer_run_to), ranBB, relayBB,
                     {j.extract_data(markV)});
      j.emit_landingpad(relayBB, "defer.exc", /*open=*/false,
                        /*replaces=*/true);
      b.CreateBr(ranBB);
      b.SetInsertPoint(ranBB);
      if (cu.handler == Chunk::kNoHandler) return nullptr;
      auto* threw = b.CreatePHI(b.getInt1Ty(), 2, "defer.threw");
      threw->addIncoming(b.getFalse(), fromBB);
      threw->addIncoming(b.getTrue(), relayBB);
      return threw;
    };
    // What every scope pad does before its releases, in Exec::unwind's
    // order: restore this frame's depth (the unwound callees never ran their
    // `leave`, and a defer body's own calls must count from here), drain the
    // unwind temps, run the pending defers.
    //
    // The JIT's own unwind-temp pool drains here too. A shared emitter called
    // from an arm above can park a `+1` in an Owned handle rather than a
    // register — emit_for_open_protocol holds the iterator that way while it
    // validates the protocol — and that pool lives in the LLVM function, so
    // the bytecode temp table (which the preludes above stand on) cannot see
    // it. Without this a rejected iterator stranded its object
    // (`for x in {iter: fn () { {a: 1} }}`). Releasing nil-clears each slot,
    // so an enclosing pad draining again is a no-op.
    auto enter_pad = [&](const Chunk::Cleanup& cu) -> llvm::Value* {
      b.CreateCall(restoreFn, {b.CreateLoad(i64Ty, depthSlot, "rec.d")});
      j.release_unwind_temps();
      return run_defers(cu);
    };
    // What a scope pad does after its releases, in Exec::unwind's order. At
    // the frame: resolve the owned region once (see the executor's own
    // unwind for why only here), re-anchor a library frame's call site — a
    // replacement rides the relay — and uncount before the throw travels on.
    auto leave_pad = [&](bool frame, bool hush, llvm::Value* site) {
      if (hush) suppress(0);
      if (frame && !hush && c.owned_frame_depth >= 0)
        j.emit_owned_scope_exit(load_owned_mark(c.owned_frame_depth));
      if (site) {
        auto doneBB = BasicBlock::Create(j.ctx_, "vm.scope.anchored", fn);
        auto relayBB = BasicBlock::Create(j.ctx_, "vm.scope.anchor.exc", fn);
        b.CreateInvoke(j.module_->getOrInsertFunction(
                           rt::reanchor, b.getVoidTy(), i64Ty),
                       doneBB, relayBB, {site});
        j.emit_landingpad(relayBB, "anchor.exc", /*open=*/false,
                          /*replaces=*/true);
        b.CreateBr(doneBB);
        b.SetInsertPoint(doneBB);
      }
      if (frame && chunk_idx != 0)
        b.CreateCall(restoreFn,
                     {b.CreateSub(b.CreateLoad(i64Ty, depthSlot, "rec.d"),
                                  b.getInt64(1), "rec.d1")});
    };
    // Where a scope hands its throw to: its encloser's body, or nowhere in
    // this function at the frame.
    auto body_of = [&](int32_t parent) -> BasicBlock* {
      return parent < 0 ? nullptr : bodies[static_cast<size_t>(parent)];
    };
    // One binding's release on the throw path. A for-in's own step closes
    // its iterator as it reaches the cursor, swallowing a throwing dispose —
    // an exception is already in flight (docs §18.5).
    auto release_on_unwind = [&](const Chunk::Cleanup& cu, int32_t s,
                                 bool as_cell) {
      if (cu.dispose_base >= 0 && s == cu.dispose_base + kForIter)
        emit_for_dispose(cu.dispose_base, /*swallow=*/true, /*line=*/0,
                         /*col=*/0);
      release_slot_ir(s, as_cell);
    };

    // The segments of one scope differ only in how far their range reaches
    // and which of its slots a throw there owes (chunk_unwind_run), how many
    // cells existed (a cell opens a segment in every open scope) and which
    // segment of the encloser they hand the throw to. Emitted one
    // ladder each they cost the square of the cells a scope makes — a
    // module's top level with a hundred captured bindings spent most of its
    // IR here. Segments that agree on everything else share one descent: a
    // rung releases one slot and continues into the rung below it, interned
    // by (slot, as a cell, next), so a segment whose ladder ends like
    // another's costs only the rungs where it differs. The foot runs the
    // scope's exit once and hands the throw on, to the encloser the entry
    // came for when the members have several. rustc's drop tree shares its
    // unwind drops the same way. Two kinds of pad keep a ladder of their own,
    // as each carries a value of its own entry into the tail: a library
    // frame's call site, read before the releases nil its slot, and a try
    // scope's "its own defer threw".
    auto shares_ladder = [&](const Chunk::Cleanup& cu) {
      return !(cu.parent < 0 && cu.site_slot >= 0) &&
             !(cu.defer_mark_slot >= 0 && cu.handler != Chunk::kNoHandler);
    };
    // The depth keeps a scope apart from the scopes it encloses, which may
    // agree with it on all the rest (an inner scope opened before the outer
    // bound anything): a group holding a pad and its encloser would open the
    // encloser before the pad's branch reaches its body. A split closes
    // every open scope at once, so one scope's segments share a depth.
    std::vector<uint32_t> depth(c.cleanups.size(), 0);
    for (size_t k = c.cleanups.size(); k-- > 0;)
      if (int32_t p = c.cleanups[k].parent; p >= 0)
        depth[k] = depth[static_cast<size_t>(p)] + 1;
    auto ladder_key = [&](size_t k) {
      const auto& cu = c.cleanups[k];
      return std::tuple{depth[k],       cu.defer_mark_slot, cu.handler,
                        cu.caught_slot, cu.dispose_base,    cu.slot_lo};
    };
    // Every pad is one group's member, a pad with a ladder of its own the
    // only member of its group.
    std::vector<std::vector<size_t>> groups;
    std::vector<size_t> group_of(c.cleanups.size());
    {
      std::map<decltype(ladder_key(0)), size_t> by_key;
      for (size_t k = 0; k < c.cleanups.size(); ++k) {
        size_t g = groups.size();
        if (shares_ladder(c.cleanups[k]))
          g = by_key.try_emplace(ladder_key(k), g).first->second;
        if (g == groups.size()) groups.emplace_back();
        groups[g].push_back(k);
        group_of[k] = g;
      }
    }

    auto emit_shared = [&](const std::vector<size_t>& members) {
      const auto& head = c.cleanups[members.front()];
      bool frame = head.parent < 0;
      bool hush = frame && hush_frame;
      // One region per encloser, in the order first reached; their exits are
      // emitted (and the regions closed) in reverse, as they nest.
      std::vector<std::pair<int32_t, std::unique_ptr<JIT::CleanupPad>>> exits;
      std::vector<size_t> exit_of(members.size());
      for (size_t m = 0; m < members.size(); ++m) {
        int32_t parent = c.cleanups[members[m]].parent;
        size_t e = 0;
        while (e < exits.size() && exits[e].first != parent) ++e;
        if (e == exits.size())
          exits.emplace_back(
              parent,
              std::make_unique<JIT::CleanupPad>(j, body_of(parent)));
        exit_of[m] = e;
      }
      // Which encloser this entry came for, when the foot has to choose.
      llvm::AllocaInst* exitSlot = nullptr;
      if (exits.size() > 1) {
        IRBuilder<> eb(&fn->getEntryBlock(), fn->getEntryBlock().begin());
        exitSlot = eb.CreateAlloca(b.getInt32Ty(), nullptr, "vm.scope.exit");
      }
      std::vector<bool> used(exits.size(), false);
      BasicBlock* foot = nullptr;
      Rungs rungs;
      for (size_t m = 0; m < members.size(); ++m) {
        size_t k = members[m];
        const auto& cu = c.cleanups[k];
        // Each member's own entry (which exit, enter_pad) is its body, so a
        // scope nested in this one comes in ahead of it, not at the foot.
        if (!exits[exit_of[m]].second->open(pads[k], "vm.scope.exc",
                                            bodies[k]))
          continue;
        used[exit_of[m]] = true;
        if (!foot) foot = BasicBlock::Create(j.ctx_, "vm.scope.foot", fn);
        if (exitSlot)
          b.CreateStore(b.getInt32(static_cast<uint32_t>(exit_of[m])),
                        exitSlot);
        enter_pad(cu);
        if (hush) suppress(1);
        auto order = chunk_unwind_run(c, cu);
        BasicBlock* next = foot;
        for (auto it = order.rbegin(); it != order.rend(); ++it)
          next = rung(rungs, "vm.scope.rel", *it,
                      chunk_slot_is_cell(c, *it, cu.cells_before), next,
                      [&](int32_t s, bool cell) {
                        release_on_unwind(cu, s, cell);
                      });
        b.CreateBr(next);
      }
      if (foot) {
        b.SetInsertPoint(foot);
        leave_pad(frame, hush, /*site=*/nullptr);
      }
      // The exits some entry reached; the first is the switch's default.
      std::vector<BasicBlock*> exitBBs(exits.size(),
                                       foot ? b.GetInsertBlock() : nullptr);
      if (foot && exitSlot) {
        llvm::SwitchInst* sw = nullptr;
        for (size_t e = 0; e < exits.size(); ++e) {
          if (!used[e]) continue;
          exitBBs[e] = BasicBlock::Create(j.ctx_, "vm.scope.out", fn);
          if (!sw)
            sw = b.CreateSwitch(b.CreateLoad(b.getInt32Ty(), exitSlot),
                                exitBBs[e]);
          else
            sw->addCase(b.getInt32(static_cast<uint32_t>(e)), exitBBs[e]);
        }
      }
      // Each exit hands the throw to its encloser: a try scope classifies it
      // first, and a pad's destructor passes on whatever is left open.
      for (size_t e = exits.size(); e-- > 0;) {
        if (used[e]) {
          b.SetInsertPoint(exitBBs[e]);
          if (head.handler != Chunk::kNoHandler) {
            j.emit_open_exception();
            j.emit_classify_tail(
                body_of(exits[e].first), depthSlot, slots[head.caught_slot],
                blocks.at(static_cast<int32_t>(head.handler)));
          }
        }
        exits[e].second.reset();
      }
    };

    // Emitted innermost first: a body is erased when nothing reaches it, so
    // every pad that hands its throw to a group's member must exist before
    // the group does. An encloser's index is always the higher, so a group
    // first emits the groups of the pads below its members that branch into
    // them.
    std::vector<std::vector<size_t>> inner(groups.size());
    for (size_t k = 0; k < c.cleanups.size(); ++k)
      if (int32_t p = c.cleanups[k].parent; p >= 0)
        inner[group_of[static_cast<size_t>(p)]].push_back(group_of[k]);
    std::vector<bool> emitted(groups.size(), false);
    std::function<void(size_t)> emit_group;
    auto emit_alone = [&](size_t k) {
      const auto& cu = c.cleanups[k];
      bool frame = cu.parent < 0;
      JIT::CleanupPad pad(j, body_of(cu.parent));
      if (!pad.open(pads[k], "vm.scope.exc", bodies[k])) return;
      // Read before the releases below, which nil the slot.
      llvm::Value* site =
          frame && cu.site_slot >= 0
              ? j.extract_data(b.CreateLoad(j.valueType_, slots[cu.site_slot]))
              : nullptr;
      llvm::Value* ownDeferThrew = enter_pad(cu);
      bool hush = frame && hush_frame;
      if (hush) suppress(1);
      for (int32_t s : chunk_unwind_run(c, cu))
        release_on_unwind(cu, s, chunk_slot_is_cell(c, s, cu.cells_before));
      leave_pad(frame, hush, site);
      if (cu.handler == Chunk::kNoHandler) return;  // pad dtor passes it on
      // A try scope classifies what it just cleaned up after: our own throw
      // enters the catch, a foreign one travels on to the encloser (interp's
      // catch(...) sees the same order — cleanup, then the decision). What
      // the body's own defer threw is not this catch's: that arm is left
      // open, and the pad's destructor hands it on like any cleanup pad's.
      BasicBlock* passBB = nullptr;
      if (ownDeferThrew) {
        passBB = BasicBlock::Create(j.ctx_, "vm.scope.defer.pass", fn);
        auto classifyBB = BasicBlock::Create(j.ctx_, "vm.scope.classify", fn);
        b.CreateCondBr(ownDeferThrew, passBB, classifyBB);
        b.SetInsertPoint(classifyBB);
      }
      j.emit_open_exception();
      j.emit_classify_tail(body_of(cu.parent), depthSlot, slots[cu.caught_slot],
                           blocks.at(static_cast<int32_t>(cu.handler)));
      if (passBB) b.SetInsertPoint(passBB);
    };
    emit_group = [&](size_t g) {
      if (emitted[g]) return;
      emitted[g] = true;
      for (size_t in : inner[g]) emit_group(in);
      if (shares_ladder(c.cleanups[groups[g].front()]))
        emit_shared(groups[g]);
      else
        emit_alone(groups[g].front());
    };
    for (size_t g = 0; g < groups.size(); ++g) emit_group(g);
    j.settle_call_area(*fn);
    if (stats) {
      std::string who = chunk_idx == 0         ? "main"
                        : c.multifn_name.empty() ? "fn"
                                                 : c.multifn_name;
      auto [line, col] = chunk_pos_at(c, 0);
      stats->finish(std::format("{} {} ({}:{})", fn->getName().str(), who,
                                line, col));
    }
    return n_scratch;
  }
};

// The compiled lane for a loader's module list: what `--jit` runs. One
// bytecode program, lowered to one LLVM module, kept in the object cache
// by its text. `baked` is what the splice took
// out of the preamble for this lane (stdlib_preamble.h): entries the lowered
// program calls instead of compiling their source.
inline void run_modules_via_llvm(const std::vector<LoadedModule>& modules,
                                 std::span<const BakedPreamble* const> baked,
                                 bool emit_llvm = false, bool debug = false,
                                 int opt_level = 2,
                                 bool fast_codegen = false) {
  if (modules.empty()) return;
  // The baked modules' `@value` declarations, parsed for the compiler —
  // without them the unbox splice cannot fire on a stdlib class this lane
  // never compiles the source of (Vector2, ...).
  auto value_decls = parse_baked_value_decls(baked);
  // ...and the built-in traits ahead of them, which the splice never had a
  // say in: every program registers them, so they reach the entry list here
  // rather than through resolve_baked_preamble (stdlib_preamble.h).
  auto entries = with_baked_traits(baked);
  auto prog = Compiler::compile_modules(modules,
                                        debug ? Debug::Break : Debug::Off,
                                        {&value_decls, entries.traits});
  // Nothing host-side to prepare: a body's metadata is a global of the
  // lowered module, handed to each closure at its MakeClosure site (see
  // Lowering's param_meta_global).
  Lowering::run_program(prog, emit_llvm, opt_level, fast_codegen, entries.all);
}

// For a caller that spliced the whole preamble — the doctest runner, whose
// one module list feeds both lanes — or an embedder, whose list is spliced
// here: the same run with the baked modules taken back out
// (stdlib_preamble.h). The CLI's --jit path passes them in instead, having
// never parsed their source.
inline void run_modules_via_llvm(const std::vector<LoadedModule>& modules,
                                 bool emit_llvm = false, bool debug = false,
                                 int opt_level = 2,
                                 bool fast_codegen = false) {
  if (modules.empty()) return;
  auto res = resolve_baked_preamble(with_stdlib_preamble(modules),
                                    /*force_source=*/false);
  run_modules_via_llvm(res.modules, res.baked, emit_llvm, debug, opt_level,
                       fast_codegen);
}

// `culebra build`: the same program the JIT lane runs, emitted as an object
// file. Nothing host-side is registered here — the metadata a keyword call
// resolves against is a global of the module (Lowering::param_meta_globals),
// and the stdlib namespaces it can reach are a list in the module too — so
// the built binary carries its own. The namespace scan runs over every
// module, the spliced preamble included, so a lazy module's `_Canvas` counts
// once `Canvas` pulled it in; over-linking costs bytes, a miss is a namespace
// that throws at first use, which is why it is textual and not a resolution.
inline int build_object_from_modules(
    const std::vector<LoadedModule>& modules, const std::string& out_path,
    int opt_level = 2, bool emit_llvm = false,
    const std::string& target_triple = "", bool preamble_from_source = false,
    const std::string& trace_path = "",
    std::vector<std::string>* objects = nullptr) {
  if (modules.empty()) {
    std::fprintf(stderr, "culebra build: empty module list\n");
    return 1;
  }
  // An embedder's unspliced list gets the splice the CLI's already carries.
  // Baked stdlib modules become references into the archive rather than
  // code in this object (stdlib_preamble.h); a cross build keeps the
  // source, since its archive is the user's.
  const auto spliced = with_stdlib_preamble(modules);
  auto res = resolve_baked_preamble(spliced, preamble_from_source);
  // As the run lane above: the baked modules' `@value` declarations still
  // reach the compiler, so both lanes emit the same spliced bytecode, and
  // the built-in traits are an entry ahead of them. A cross build keeps the
  // traits as source for the same reason it keeps the modules — its archive
  // is the user's, and may carry no entry to call.
  auto value_decls = parse_baked_value_decls(res.baked);
  auto entries = with_baked_traits(res.baked, preamble_from_source);
  auto prog = Compiler::compile_modules(res.modules, Debug::Off,
                                        {&value_decls, entries.traits});
  // Over `spliced`, NOT `res.modules`: a baked module's source is what names
  // the namespaces it needs (the Canvas preamble's `_Canvas`, ...), and the
  // resolver just took that source out of the list. Scanning the resolved
  // list would link no group for them and the baked code would raise
  // "namespace is not linked" at its first use.
  return Lowering::build_object(prog, out_path, opt_level, emit_llvm,
                                target_triple,
                                aot_collect_program_names(spliced),
                                entries.all, trace_path, objects);
}

}  // namespace culebra::vm

namespace culebra {

// The embedding entries declared in jit.h. They are the same two lanes the
// driver takes, under the names docs/deployment.md publishes.
inline void JIT::run(const std::shared_ptr<peg::Ast>& ast, bool emit_llvm,
                     bool debug, int opt_level) {
  run_modules({{.ast = ast}}, emit_llvm, debug, opt_level);
}

inline void JIT::run_modules(const std::vector<LoadedModule>& modules,
                             bool emit_llvm, bool debug, int opt_level,
                             bool fast_codegen) {
  vm::run_modules_via_llvm(modules, emit_llvm, debug, opt_level, fast_codegen);
}

inline int JIT::build_object(const std::vector<LoadedModule>& modules,
                             const std::string& out_path, int opt_level,
                             bool emit_llvm,
                             const std::string& target_triple,
                             const std::string& trace_path) {
  return vm::build_object_from_modules(modules, out_path, opt_level, emit_llvm,
                                       target_triple,
                                       /*preamble_from_source=*/false,
                                       trace_path);
}

}  // namespace culebra

#endif  // CULEBRA_JIT_ENABLED
