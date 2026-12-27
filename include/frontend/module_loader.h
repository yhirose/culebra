#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "frontend/effects_transform.h"
#include "frontend/lint.h"
#include "frontend/module_members.h"
#include "frontend/embed_paths.h"
#include "frontend/parser.h"
#include "frontend/source_excerpt.h"
#include "base/shared.h"
#include "base/io_record.h"  // --record-io: the modules loaded

namespace culebra {

// A source path as an error names it — a syntax error and each call of a
// trace alike: relative to the working directory when the file lies under
// it, which reads as the name a program run from its own directory typed,
// and as it is otherwise (an absolute path; `<stdin>` and the like). Its
// separators are `/` on every OS, Windows' included, as an import spells
// them, so a message reads the same wherever it was printed.
inline std::string display_path(std::string_view path) {
  std::filesystem::path p(path);
  if (p.is_absolute()) {
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
      auto rel = p.lexically_relative(cwd);
      if (!rel.empty() && *rel.begin() != "..") p = std::move(rel);
    }
  }
  return p.generic_string();
}

// One module after parse: absolute on-disk path, parsed AST, and the
// absolute paths of every module it `import`s. `deps` is in source
// order — the loader's topological sort uses it to schedule evaluation.
// `source` retains the read buffer through a shared_ptr because the
// AST's tokens reference it as string_views; using a heap allocation
// pins the bytes against std::string SSO / std::vector reallocation
// that would otherwise relocate them and dangle the views.
struct LoadedModule {
  std::filesystem::path abs_path;
  std::shared_ptr<std::string> source;
  std::shared_ptr<peg::Ast> ast;
  std::vector<std::filesystem::path> deps;
  // What the module's names mean where they are written, read before the
  // lowerings (lint::scope_diagnostics) and reported once every module is
  // read (lint::check_module), when the program is loaded to run.
  std::vector<lint::Diagnostic> scope_diagnostics;
  // Names the program reaches at run time without writing them: what a
  // source it hands Isolate.spawn_source may name (`culebra build --with`).
  // The scans that decide what the program carries read them as its own
  // (program_tokens, aot_collect_program_names).
  std::vector<std::string> reached_names;
};

// Path stamped on the synthesized preamble module, so it is distinguishable
// from user modules. Lives here rather than beside the splice that mints it
// (stdlib_preamble.h) because every reader that has to tell the prologue
// apart from a real dependency needs it — the bytecode compiler among them.
inline constexpr const char* kStdlibPreamblePath = "<stdlib>";

// `culebra test`'s ambient bindings (src/preambles/test_ambient.cul), by the
// path their diagnostics carry. Same reason as above: both engines run it.
inline constexpr const char* kTestAmbientPath = "<test>";

// The library's own source: the stdlib preamble, the built-in traits, and the
// test ambient. An error raised in it reports at the user's call into it.
inline bool is_library_path(std::string_view path) {
  return path == kStdlibPreamblePath || path == kBuiltinTraitsPath ||
         path == kTestAmbientPath;
}

// Resolve a relative module path against an importing module's
// directory into a stable absolute key. Used by the loader, interp,
// and JIT — they must all agree on the same key so the module table
// lookup matches the register call.
inline std::filesystem::path resolve_module_path(
    const std::string& rel, const std::filesystem::path& from_dir) {
  std::filesystem::path abs(rel);
  if (!abs.is_absolute()) abs = from_dir / abs;
  std::error_code ec;
  auto canon = std::filesystem::weakly_canonical(abs, ec);
  if (ec) canon = std::filesystem::absolute(abs).lexically_normal();
  return canon;
}

// Name the file of an error raised over the source `path` before any of it
// runs, by the check or the compile that found it: a trace of the file alone,
// where a run's error has its calls. One that has its file keeps it.
inline void set_error_file(CulebraError& e, std::string_view path) {
  if (e.trace || path.empty() || is_library_path(path) || !is_user_line(e.line))
    return;
  auto trace = std::make_shared<ErrorTrace>();
  trace->frames.push_back({intern_trace_names(display_path(path), "")});
  e.trace = std::move(trace);
  culebra_note_pending_error(e);
}

// `body`, which reads the source `path`, with its errors so named.
template <class Body>
decltype(auto) naming_error_file(std::string_view path, Body&& body) {
  try {
    return body();
  } catch (CulebraError& e) {
    set_error_file(e, path);
    throw;
  }
}

// The AST of `source`, the text of `path`, as the grammar builds it; one that
// does not parse throws. The text is kept for the reports of the run it is
// read for, its newlines settled first: what every position counts in.
inline std::shared_ptr<peg::Ast> parse_to_run(
    const std::string& path, const std::shared_ptr<std::string>& source) {
  normalize_source_newlines(*source);
  if (!is_library_path(path)) keep_source(display_path(path), source);
  std::vector<ParseFailure> failures;
  auto ast = parse(path, *source, failures);
  if (!ast) throw_parse_failure(failures);
  return ast;
}

// A program of one source, about to run: parsed and lowered, or its
// SyntaxError thrown under `path`. The loader's modules take the same steps
// with their checks between them.
inline std::shared_ptr<peg::Ast> read_program(
    const std::string& path, const std::shared_ptr<std::string>& source) {
  return naming_error_file(path, [&] {
    return apply_transforms(parse_to_run(path, source), path, *source);
  });
}

// Walks the dependency graph reachable from an entry module, returning
// every loaded module in topological order (every module appears after
// all of its dependencies, except one it imports back while that one is
// still loading: a circular import, which runs the module reached first to
// completion and lets it read the other's members only once they exist).
// interp / JIT / AOT all share this loader so they observe identical
// evaluation order, identical caching, and identical I/O / parse errors.
// The loader itself does not evaluate user code — each backend processes
// the returned ASTs.
class ModuleLoader {
 public:
  // `entry_source` is the already-preprocessed source for the entry
  // file (e.g. with the stdlib preamble prepended). Subsequent modules
  // are read from disk verbatim and do not receive the preamble.
  // `check` false skips the static checks a run makes first
  // (lint::check_module): for a reader that prints the program and runs
  // none of it (--ast), so that what it prints does not depend on which
  // names this build defines (a build without a window has no `Scene`).
  std::vector<LoadedModule> load_program(
      const std::filesystem::path& entry_path,
      std::string_view entry_source,
      std::vector<std::string>& parse_msgs, bool check = true);

 private:
  std::unordered_map<std::string, size_t> index_;  // abs path → loaded_ idx
  std::vector<LoadedModule> loaded_;               // in load (post-order)
  std::vector<std::filesystem::path> stack_;       // the modules loading
  // The entry script, whose directory every other module's `Dir.embedded`
  // names are rebased onto (frontend/embed_paths.h).
  std::filesystem::path entry_abs_;
  // What each loaded module exports, by its absolute path: the members an
  // importer binds (module_members.h).
  std::unordered_map<std::string, std::set<std::string, std::less<>>>
      exports_;

  void load_recursive(const std::filesystem::path& abs_path,
                      std::optional<std::string_view> source,
                      std::vector<std::string>& parse_msgs);

  // Enforce two rules that the grammar can't express directly:
  // (1) IMPORT_STMT / EXPORT_STMT only at PROGRAM/STATEMENTS top level
  //     — nested forms (inside fn bodies, if branches, etc.) are
  //     parse-rejected because a static dependency graph requires
  //     import positions to be deterministic.
  // (2) An EXPORT_STMT may not list the same name twice.
  // Both fire as SyntaxError at module load time.
  static void validate_module(const peg::Ast& ast);

  [[noreturn]] static void throw_io_error(const std::filesystem::path& p);
};

// A module's top-level statements. AstOptimizer folds every one-child node
// into that child, so PROGRAM arrives as its STATEMENTS list — and a module
// of a single statement arrives as that statement itself, whose children are
// not statements at all.
template <typename Fn>
inline void for_each_toplevel_statement(const peg::Ast& ast, Fn&& fn) {
  using namespace peg::udl;
  if (ast.tag == "STATEMENTS"_) {
    for (const auto& child : ast.nodes) fn(*child);
  } else {
    fn(ast);
  }
}

// The names a module's `export { ... }` statements list: what its export
// Object holds once it has run, and what an importer binds of it
// (module_members.h).
template <typename Fn>
inline void for_each_export(const peg::Ast& module, Fn&& fn) {
  for_each_toplevel_statement(module, [&](const peg::Ast& s) {
    using namespace peg::udl;
    if (s.tag == "EXPORT_STMT"_)
      for (const auto& id : s.nodes) fn(*id);
  });
}

// The absolute paths a module imports, each once, in source order: the
// loader's edges, and the compiler's (vm.h, Compiler::loading_targets).
inline std::vector<std::filesystem::path> module_imports(
    const peg::Ast& ast, const std::filesystem::path& from_dir) {
  using namespace peg::udl;
  std::vector<std::filesystem::path> out;
  std::unordered_set<std::string> seen;
  for_each_toplevel_statement(ast, [&](const peg::Ast& node) {
    if (node.tag != "IMPORT_STMT"_) return;
    auto canon = resolve_module_path(
        std::string(node.nodes[1]->token), from_dir);
    if (seen.insert(canon.string()).second) out.push_back(canon);
  });
  return out;
}

inline std::vector<LoadedModule> ModuleLoader::load_program(
    const std::filesystem::path& entry_path,
    std::string_view entry_source,
    std::vector<std::string>& parse_msgs, bool check) {
  std::error_code ec;
  auto entry_abs = std::filesystem::weakly_canonical(entry_path, ec);
  if (ec) entry_abs = std::filesystem::absolute(entry_path);
  entry_abs_ = entry_abs;
  load_recursive(entry_abs, entry_source, parse_msgs);
  // Static lint pass: shared by interp / JIT / AOT (all backends share
  // this loader), so a sound diagnostic aborts before any of them eval.
  if (check)
    for (const auto& m : loaded_)
      naming_error_file(m.abs_path.string(), [&] {
        lint::check_module(*m.ast, m.scope_diagnostics);
      });
  return std::move(loaded_);
}

inline void ModuleLoader::load_recursive(
    const std::filesystem::path& abs_path,
    std::optional<std::string_view> source,
    std::vector<std::string>& parse_msgs) {
  auto key = abs_path.string();
  if (index_.contains(key)) return;
  // Imported back while it loads (it is on `stack_`, not yet in `index_`):
  // a circular import. The module runs after its importer, which reads its
  // members as they appear (vm.h, Compiler::loading_targets); its exports
  // are unknown here, so the importer binds none of them at the import.
  if (std::ranges::find(stack_, abs_path) != stack_.end()) return;

  stack_.push_back(abs_path);

  // Heap-allocate the source so its data() pointer survives moves of
  // the enclosing LoadedModule — the AST tokens are string_views into
  // these bytes.
  auto src_buf = std::make_shared<std::string>();
  if (source) {
    src_buf->assign(source->data(), source->size());
  } else {
    io_record(IoKind::Module, abs_path.string());
    std::ifstream ifs(abs_path, std::ios::binary);
    if (!ifs) throw_io_error(abs_path);
    ifs.seekg(0, std::ios::end);
    auto pos = ifs.tellg();
    if (pos < 0) throw_io_error(abs_path);  // dir / FIFO / unseekable
    src_buf->resize(static_cast<size_t>(pos));
    ifs.seekg(0, std::ios::beg);
    if (!src_buf->empty()) {
      ifs.read(src_buf->data(),
                static_cast<std::streamsize>(src_buf->size()));
    }
  }

  std::shared_ptr<peg::Ast> ast;
  std::vector<lint::Diagnostic> scope;
  naming_error_file(key, [&] {
    ast = parse_to_run(key, src_buf);
    // The scope checks read the module as written, so before the lowerings.
    scope = lint::scope_diagnostics(*ast);
    ast = culebra::apply_transforms(ast, key, *src_buf);
    validate_module(*ast);
  });
  // A module's `Dir.embedded` names the directory next to it, as its imports
  // name modules next to it; the runtime and the build resolve a name from
  // the entry script's directory.
  if (abs_path != entry_abs_ && !is_library_path(abs_path.string()))
    rebase_embedded_calls(
        *ast, embed_base(abs_path.parent_path(), entry_abs_.parent_path()));
  auto deps = module_imports(*ast, abs_path.parent_path());

  // Recurse before recording self so dependencies sit at lower indices
  // — the result vector ends up topologically sorted.
  for (const auto& dep : deps) {
    load_recursive(dep, std::nullopt, parse_msgs);
  }
  bind_module_members(*ast, *src_buf, [&](const peg::Ast& import) {
    auto it = exports_.find(
        resolve_module_path(std::string(import.nodes[1]->token),
                            abs_path.parent_path())
            .string());
    return it == exports_.end() ? nullptr : &it->second;
  });
  auto& exports = exports_[key];
  for_each_export(*ast,
                  [&](const peg::Ast& id) { exports.emplace(id.token); });

  index_[key] = loaded_.size();
  loaded_.push_back(LoadedModule{abs_path, src_buf, ast, deps,
                                 std::move(scope)});
  stack_.pop_back();
}

inline void ModuleLoader::validate_module(const peg::Ast& ast) {
  using namespace peg::udl;

  // Recursive walk that flags an IMPORT_STMT / EXPORT_STMT found
  // anywhere off the toplevel STATEMENTS chain.
  std::function<void(const peg::Ast&, bool)> walk =
      [&](const peg::Ast& node, bool toplevel) {
        if (!toplevel &&
            (node.tag == "IMPORT_STMT"_ || node.tag == "EXPORT_STMT"_)) {
          const char* kind = node.tag == "IMPORT_STMT"_ ? "import" : "export";
          throw CulebraError(
              "SyntaxError",
              std::format("`{}` statement must be at the top level",
                          kind),
              static_cast<long>(node.line),
              static_cast<long>(node.column));
        }
        for (const auto& c : node.nodes) walk(*c, false);
      };
  for_each_toplevel_statement(ast,
                              [&](const peg::Ast& s) { walk(s, true); });

  std::unordered_set<std::string_view> seen;
  for_each_toplevel_statement(ast, [&](const peg::Ast& s) {
    if (s.tag != "EXPORT_STMT"_) return;
    for (const auto& id : s.nodes) {
      auto name = id->token;
      if (!seen.insert(name).second) {
        throw CulebraError(
            "SyntaxError",
            std::format("duplicate export name '{}'", name),
            static_cast<long>(id->line),
            static_cast<long>(id->column));
      }
    }
  });
}

[[noreturn]] inline void ModuleLoader::throw_io_error(
    const std::filesystem::path& p) {
  throw CulebraError(
      "IOError",
      std::format("can't open module '{}'", p.generic_string()));
}

}  // namespace culebra
