#pragma once

// `culebra lint`'s member check: a member that no value of its receiver's
// kind has, where the source settles that kind — a literal, a constructor
// call, a stdlib namespace, an imported module, or a `let` bound to one of
// those other than an object literal. A missing member reads as nil, so a
// misspelt method fails only when its line runs, and a misspelt module member
// never does.
//
// It reports only what is certain to miss, so it stays silent wherever the
// language leaves the set open:
//  - a value's built-in methods are the tables the runtime binds calls from
//    (canon_sigs.h, kJitRangeMethods, kJitFileMethods), and a call of a name a
//    free function could answer (UFCS: any name the file declares, any stdlib
//    global) is left alone;
//  - a class instance has its declared members, its fields, the `Object`
//    built-ins, and any name the program writes as a member, spells as a
//    key or a string, or a trait in view declares (a default reaches every
//    class that conforms); a class whose decorators can replace it, whose
//    methods write `self[k]`, or which lets `self` out as a value (passed,
//    returned, stored) is not judged, nor is a `let` the instance escapes
//    through the same ways;
//  - a Range or a File takes trait defaults too, so the same trait names count
//    there;
//  - a namespace is judged only when the runtime closes it
//    (`AttributeError` on a miss), and a module by the names it exports.
// What is read is the file, the modules it imports (transitively), and the
// stdlib's own traits. A trait default declared only in a module this file
// does not reach (one that imports it, or a sibling) is not seen, so a call
// that only such a default answers is reported.

#include <frontend/lint.h>
#include <frontend/module_loader.h>
#include <frontend/parser.h>
#include <frontend/resolve.h>
#include <stdlib/bindings.h>
#include <stdlib/canon_sigs.h>
#include <stdlib/preamble.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace culebra::lint_members {

using NameSet = std::set<std::string, std::less<>>;

// What the check reads of one module: the names it exports, and what it can
// add to the members of a value it does not own.
struct ModuleFacts {
  NameSet exports;
  // Every method name a trait it declares names: a default of one reaches
  // every class that conforms, and a Range.
  NameSet trait_methods;
  // Every name it writes as a member (`o.x = v`), keys with an object
  // literal, or spells as a string: what an instance may hold beyond its
  // class's declaration.
  NameSet member_names;
  std::vector<std::string> imports;  // absolute paths
};

namespace _detail {

using namespace peg::udl;

inline bool is_member(const peg::Ast& n) {
  return n.tag == "IDENTIFIER"_ &&
         (n.original_tag == "DOT"_ || n.original_tag == "SAFE_DOT"_);
}
inline bool is_arguments(const peg::Ast& n) {
  return n.original_tag == "ARGUMENTS"_;
}
inline bool is_string_literal(const peg::Ast& n) {
  return n.tag == "STRING"_ || n.tag == "RAW_STRING"_;
}

inline void collect_facts(const peg::Ast& n, ModuleFacts& f) {
  if (n.tag == "TRAIT_DECL"_) {
    for_each_trait_method(n, [&](const TraitMethodView& tv) {
      f.trait_methods.emplace(tv.name);
    });
  } else if (n.tag == "ASSIGNMENT"_ || n.tag == "PLACE"_) {
    // An lvalue chain's members, the written one last.
    for (const auto& c : n.nodes)
      if (is_member(*c)) f.member_names.emplace(c->token);
  } else if (n.tag == "OBJECT_PROPERTY"_) {
    auto pv = view_object_property(n);
    if (pv.key->tag == "IDENTIFIER"_) f.member_names.emplace(pv.key->token);
  } else if (is_string_literal(n) && n.is_token) {
    f.member_names.emplace(n.token);
  } else if (n.tag == "INTERPOLATED_CONTENT"_) {
    f.member_names.emplace(n.token);
  }
  for (const auto& c : n.nodes) collect_facts(*c, f);
}

inline ModuleFacts facts_of(const peg::Ast& ast, const std::filesystem::path& dir) {
  ModuleFacts f;
  for_each_export(ast, [&](const peg::Ast& id) { f.exports.emplace(id.token); });
  collect_facts(ast, f);
  for (const auto& p : module_imports(ast, dir)) f.imports.push_back(p.string());
  return f;
}

// The library's own traits: the built-in ones and those the stdlib modules
// declare. Every program has them in view.
inline const NameSet& library_trait_methods() {
  static const NameSet names = [] {
    NameSet out;
    auto read = [&](std::string_view label, std::string_view source) {
      std::string src(source);
      std::vector<ParseFailure> failures;
      if (auto ast = parse("<" + std::string(label) + ">", src, failures)) {
        ModuleFacts f;
        collect_facts(*ast, f);
        out.insert(f.trait_methods.begin(), f.trait_methods.end());
      }
    };
    if (auto core = parse_builtin_traits_preamble()) {
      ModuleFacts f;
      collect_facts(*core, f);
      out.insert(f.trait_methods.begin(), f.trait_methods.end());
    }
    for (const auto& u : builtin_trait_units()) read(u.name, u.source);
    // Parsing every module costs more than the rest of a lint: read only
    // those that declare a trait.
    for (const auto& m : lazy_ns_modules())
      if (std::string_view(m.source).find("trait ") != std::string_view::npos)
        read(m.name, m.source);
    return out;
  }();
  return names;
}

// Optimal string alignment distance, for a suggestion.
inline size_t edit_distance(std::string_view a, std::string_view b) {
  std::vector<std::vector<size_t>> d(a.size() + 1,
                                     std::vector<size_t>(b.size() + 1));
  for (size_t i = 0; i <= a.size(); i++) d[i][0] = i;
  for (size_t j = 0; j <= b.size(); j++) d[0][j] = j;
  for (size_t i = 1; i <= a.size(); i++)
    for (size_t j = 1; j <= b.size(); j++) {
      size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
      d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + cost});
      if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
        d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
    }
  return d[a.size()][b.size()];
}

// The candidate nearest `name`, as rustc picks one: within a third of the
// name's length (at least one edit), or equal but for case.
inline std::optional<std::string> nearest(std::string_view name,
                                          const NameSet& candidates) {
  const std::string lname = ascii_lower(std::string(name));
  const size_t limit = std::max<size_t>(name.size(), 3) / 3;
  std::optional<std::string> best;
  size_t best_d = limit + 1;
  for (const auto& c : candidates) {
    if (c.starts_with("_")) continue;
    size_t d = ascii_lower(c) == lname ? 0 : edit_distance(name, c);
    if (d < best_d) {
      best_d = d;
      best = c;
    }
  }
  return best;
}

}  // namespace _detail

// Reads imported modules, each once: a `culebra lint` run shares one across
// its files.
class ModuleReader {
 public:
  // The facts of the module at `abs_path`, or null when it cannot be read or
  // does not parse.
  const ModuleFacts* read(const std::string& abs_path) {
    auto [it, fresh] = cache_.try_emplace(abs_path);
    if (!fresh) return it->second ? &*it->second : nullptr;
    std::ifstream in(abs_path, std::ios::binary);
    if (!in) return nullptr;
    std::stringstream ss;
    ss << in.rdbuf();
    std::string src = ss.str();
    std::vector<ParseFailure> failures;
    auto ast = parse(abs_path, src, failures);
    if (!ast) return nullptr;
    it->second = _detail::facts_of(
        *ast, std::filesystem::path(abs_path).parent_path());
    return &*it->second;
  }

 private:
  std::map<std::string, std::optional<ModuleFacts>, std::less<>> cache_;
};

namespace _detail {

// What the source settles about a receiver.
enum class Shape : uint8_t {
  None,         // nothing
  Value,        // a String, Array, Set, Tuple, Range, File or scalar: `type`
  Object,       // an object literal: `node`
  Instance,     // of the class `node` declares
  ClassValue,   // the class `node` declares, before its constructor runs
  ClassNew,     // `C.new`, about to be called
  Namespace,    // a closed stdlib namespace: `type`
  Module,       // an import: `module`, written as `type`
};

struct Recv {
  Shape shape = Shape::None;
  std::string type;
  const peg::Ast* node = nullptr;
  const ModuleFacts* module = nullptr;
};

// The value kinds a type name stands for, as `type_of` spells them.
inline bool is_value_type(std::string_view t) {
  return t == "String" || t == "Array" || t == "Set" || t == "Tuple" ||
         t == "Range" || t == "Long" || t == "Float" || t == "Bool" ||
         t == "Nil";
}

// The members the runtime gives every instance-like Object (a class
// instance, a Range) beyond its tables: `parameters()`, the walker of the
// fields that hold instances, and `drop()`, which reaches a release hook.
// Left to the runtime.
inline bool runtime_instance_member(std::string_view name) {
  return name == "parameters" || name == kDropCall;
}

// Whether a value with these members is walked as a sequence: one with the
// iterator protocol's names takes the iterator methods, as a Range does.
inline bool sequence_shaped(const NameSet& members) {
  return members.contains("next") || members.contains("has_next") ||
         members.contains("iter");
}

// A value that is an Object with a type of its own: the built-in tables its
// method calls bind from, its meta's methods and the fields it is made with.
struct ObjectType {
  std::string_view type;
  std::vector<const CanonSigTable*> tables;
  std::span<const JitHandleMethod> methods;
  std::span<const char* const> fields;
};
inline const ObjectType* object_type(std::string_view type) {
  static const ObjectType types[] = {
      {"Range",
       {&canon_iterator_sigs(), &canon_object_sigs()},
       kJitRangeMethods,
       kJitRangeFields},
      {"File", {&canon_object_sigs()}, kJitFileMethods, {}},
  };
  for (const auto& t : types)
    if (t.type == type) return &t;
  return nullptr;
}

// The tables a value of `type` binds its method calls from: a scalar has
// none.
inline std::vector<const CanonSigTable*> value_tables(std::string_view type) {
  if (type == "String") return {&canon_string_sigs()};
  if (type == "Array") return {&canon_array_sigs()};
  if (type == "Set") return {&canon_set_sigs()};
  if (type == "Tuple") return {&canon_tuple_sigs()};
  if (const auto* o = object_type(type)) return o->tables;
  return {};
}

// Whether a value of `type` resolves `name` itself.
inline bool value_has(std::string_view type, std::string_view name) {
  for (const auto* t : value_tables(type))
    if (t->contains(name)) return true;
  const auto* o = object_type(type);
  if (!o) return false;
  for (const auto& m : o->methods)
    if (m.name == name) return true;
  for (const char* f : o->fields)
    if (name == f) return true;
  return runtime_instance_member(name);
}

// The methods a value of `type` has, for a suggestion.
inline NameSet value_names(std::string_view type) {
  NameSet out;
  for (const auto* t : value_tables(type))
    for (const auto& [n, _] : *t) out.emplace(n);
  if (const auto* o = object_type(type))
    for (const auto& m : o->methods) out.emplace(m.name);
  return out;
}

inline void add_object_builtins(NameSet& out) {
  for (const auto& [n, _] : canon_object_sigs()) out.emplace(n);
}

// The members a closed stdlib namespace has: a native one's from the tables
// the runtime builds its object from, one written in Culebra from the object
// its module's builder returns. `complete` is false when that object takes
// members it does not spell out (a spread).
struct NamespaceNames {
  NameSet names;
  bool complete = true;
};

inline const NamespaceNames* namespace_names(std::string_view ns) {
  static std::mutex mu;
  static std::map<std::string, std::optional<NamespaceNames>, std::less<>> cache;
  std::lock_guard lock(mu);
  if (auto it = cache.find(ns); it != cache.end())
    return it->second ? &*it->second : nullptr;
  std::optional<NamespaceNames> got;
  for (const auto& m : lazy_ns_modules()) {
    if (ns != m.name) continue;
    std::string src(m.source);
    std::vector<ParseFailure> failures;
    auto ast = parse("<" + std::string(ns) + ">", src, failures);
    const peg::Ast* object = ast ? namespace_module_object(*ast, m.builder) : nullptr;
    if (!object) break;
    got.emplace();
    for (const auto& p : object->nodes) {
      const peg::Ast* key = p->tag == "OBJECT_PROPERTY"_
                                ? view_object_property(*p).key
                                : nullptr;
      if (key && key->tag == "IDENTIFIER"_)
        got->names.emplace(key->token);
      else
        got->complete = false;
    }
  }
  if (!got && _is_known_ns(ns)) got.emplace();
  if (got)
    for (std::string_view n : ns_top_level_names(ns)) got->names.emplace(n);
  auto& slot = cache[std::string(ns)];
  slot = std::move(got);
  return slot ? &*slot : nullptr;
}

// A top-level stdlib namespace whose unknown members raise AttributeError,
// as the runtime builds it (bindings.h, _jit_namespace_get_or_build): a
// native one always, one written in Culebra when it is listed as closed.
inline bool closed_namespace(std::string_view name) {
  for (const auto& m : lazy_ns_modules())
    if (name == m.name) return lazy_namespace_static_name(name) != nullptr;
  return _is_known_ns(name);
}

class Checker {
 public:
  Checker(const peg::Ast& root, const resolve::Resolution& res,
          const std::filesystem::path& file, ModuleReader& reader,
          std::vector<lint::Diagnostic>& out)
      : root_(root), res_(res), dir_(file.parent_path()), reader_(reader),
        out_(out) {
    for (const auto& s : res_.symbols) ufcs_.insert(s.name);
    if (const auto* g = lint::builtin_names()) ufcs_.insert(g->begin(), g->end());
    for (const auto& [node, use] : res_.uses)
      if (use.symbol != resolve::kNone) reads_[use.symbol].push_back(node);
  }

  void run() { walk(root_); }

 private:
  // What can add to an instance or a Range: this file and every module it
  // reaches. Read the first time a check needs it, which most files never do.
  void absorb_program() {
    if (absorbed_) return;
    absorbed_ = true;
    auto absorb = [&](const ModuleFacts& f) {
      trait_methods_.insert(f.trait_methods.begin(), f.trait_methods.end());
      member_names_.insert(f.member_names.begin(), f.member_names.end());
    };
    ModuleFacts own = facts_of(root_, dir_);
    absorb(own);
    std::vector<std::string> todo = own.imports;
    NameSet seen;
    while (!todo.empty()) {
      auto p = std::move(todo.back());
      todo.pop_back();
      if (!seen.insert(p).second) continue;
      if (const auto* f = reader_.read(p)) {
        absorb(*f);
        todo.insert(todo.end(), f->imports.begin(), f->imports.end());
      }
    }
  }

  // Whether a trait default may answer `name`: a trait of the program's or
  // of the library's.
  bool trait_method(std::string_view name) {
    absorb_program();
    return trait_methods_.contains(name) || library_trait_methods().contains(name);
  }

  // Whether the program writes `name` as a member somewhere, or spells it as
  // a key or a string.
  const NameSet& member_names() {
    absorb_program();
    return member_names_;
  }

  void walk(const peg::Ast& n) {
    if (n.tag == "CALL"_) chain(n, /*report=*/true);
    if (n.tag == "DESTRUCTURE_ASSIGN"_) destructure(n);
    for (const auto& c : n.nodes) walk(*c);
  }

  // `let {a, b} = m`: each key a member of a module or a namespace.
  void destructure(const peg::Ast& n) {
    auto dv = view_destructure(n);
    if (dv.pattern->tag != "OBJECT_PATTERN"_) return;
    Recv r = recv_of(*dv.rhs, 0);
    if (r.shape != Shape::Module && r.shape != Shape::Namespace) return;
    for (const auto& e : dv.pattern->nodes) {
      const peg::Ast* key = e->tag == "IDENTIFIER"_ ? e.get()
                            : e->original_tag == "OBJECT_PAT_ENTRY"_ &&
                                    !e->nodes.empty()
                                ? e->nodes[0].get()
                                : nullptr;
      if (key && key->tag == "IDENTIFIER"_) check(r, *key, /*called=*/false);
    }
  }

  // Walk a postfix chain, checking each member against what is known of its
  // receiver (when `report`), and give what the whole chain is.
  Recv chain(const peg::Ast& call, bool report, int depth = 0) {
    if (call.nodes.empty()) return {};
    Recv cur = recv_of(*call.nodes[0], depth);
    for (size_t i = 1; i < call.nodes.size(); i++) {
      const peg::Ast& c = *call.nodes[i];
      if (is_member(c)) {
        // `nil?.m()` reads nothing: the chain stops there.
        if (c.original_tag == "SAFE_DOT"_ && cur.shape == Shape::Value &&
            cur.type == "Nil")
          return {};
        bool called = i + 1 < call.nodes.size() && is_arguments(*call.nodes[i + 1]);
        if (cur.shape == Shape::ClassValue && c.token == "new" && called) {
          cur.shape = Shape::ClassNew;
          continue;
        }
        if (cur.shape == Shape::Namespace && called) {
          if (auto made = makes(cur.type, c.token); !made.empty()) {
            cur = {Shape::Value, std::string(made)};
            i++;  // the ARGUMENTS
            continue;
          }
        }
        if (report) check(cur, c, called);
        cur = {};
        continue;
      }
      if (is_arguments(c)) {
        if (cur.shape == Shape::ClassValue || cur.shape == Shape::ClassNew) {
          cur.shape = Shape::Instance;
        } else if (cur.shape == Shape::Namespace &&
                   !makes(cur.type, "new").empty()) {
          cur = {Shape::Value, std::string(makes(cur.type, "new"))};
        } else {
          cur = {};
        }
        continue;
      }
      cur = {};
    }
    return cur;
  }

  // What an expression is, as far as its text says.
  Recv recv_of(const peg::Ast& e, int depth) {
    if (depth > 8) return {};
    switch (e.tag) {
      case "NUMBER"_: return {Shape::Value, "Long"};
      case "FLOAT"_: return {Shape::Value, "Float"};
      case "BOOLEAN"_: return {Shape::Value, "Bool"};
      case "NIL"_: return {Shape::Value, "Nil"};
      case "STRING"_:
      case "RAW_STRING"_:
      case "INTERPOLATED_STRING"_:
      case "TRIPLE_STRING"_: return {Shape::Value, "String"};
      case "ARRAY"_: return {Shape::Value, "Array"};
      case "TUPLE"_: return {Shape::Value, "Tuple"};
      case "RANGE"_: return {Shape::Value, "Range"};
      case "OBJECT"_: return object_literal(e);
      case "CALL"_: return chain(e, /*report=*/false, depth + 1);
      case "IDENTIFIER"_: return name(e, depth);
      default: return {};
    }
  }

  // An object literal whose keys are all spelled out.
  static Recv object_literal(const peg::Ast& e) {
    for (const auto& p : e.nodes) {
      if (p->tag != "OBJECT_PROPERTY"_) return {};
      auto pv = view_object_property(*p);
      if (pv.key->tag != "IDENTIFIER"_ && !is_string_literal(*pv.key)) return {};
    }
    Recv r{Shape::Object, "Object"};
    r.node = &e;
    return r;
  }

  Recv name(const peg::Ast& e, int depth) {
    if (is_member(e) || e.token == "self") return {};
    size_t sym = res_.symbol_of(e);
    if (sym == resolve::kNone) {
      // Nothing declares it: a stdlib global, if anything.
      if (!closed_namespace(e.token)) return {};
      return {Shape::Namespace, std::string(e.token)};
    }
    const resolve::Symbol& s = res_.symbols[sym];
    if (s.declarations != 1 || !s.declared_at) return {};
    switch (s.kind) {
      case resolve::SymbolKind::Import: {
        for (const auto& imp : res_.imports) {
          if (imp.symbol != sym) continue;
          auto abs = resolve_module_path(imp.path, dir_).string();
          const ModuleFacts* f = reader_.read(abs);
          if (!f) return {};
          Recv r{Shape::Module, imp.path};
          r.module = f;
          return r;
        }
        return {};
      }
      case resolve::SymbolKind::Class: {
        auto decl = s.declared_at->parent.lock();
        if (!decl || decl->tag != "CLASS_DECL"_ || !class_facts(*decl).settled)
          return {};
        Recv r{Shape::ClassValue,
               std::string(parse_generic_head(s.declared_at->token).outer)};
        r.node = decl.get();
        return r;
      }
      case resolve::SymbolKind::Variable: {
        if (auto it = lets_.find(sym); it != lets_.end()) return it->second;
        Recv r = let_value(sym, s, depth);
        lets_.emplace(sym, r);
        return r;
      }
      default:
        return {};
    }
  }

  // What a `let` holds wherever it is read: its value, when it is bound once
  // and never written to.
  Recv let_value(size_t sym, const resolve::Symbol& s, int depth) {
    if (s.forms != (1u << static_cast<int>(resolve::Form::Let))) return {};
    auto site = s.declared_at->parent.lock();
    if (!site || site->tag != "ASSIGNMENT"_) return {};
    auto av = view_assignment(*site);
    if (av.compound || assign_name_target(*site, av) != s.declared_at)
      return {};
    for (const auto* r : reads_[sym])
      if (res_.uses.at(r).role == resolve::Role::Write) return {};
    Recv r = recv_of(*av.rhs, depth + 1);
    // An Object gains members through any write, so a let of one is not
    // judged; an instance only while every use reads a member off this
    // name.
    if (r.shape == Shape::Object) return {};
    if (r.shape == Shape::Instance && escapes(sym)) return {};
    return r;
  }

  // The type of the value a native namespace's function makes, or empty: a
  // constructor's (`N(...)`, `N.new(...)`) as it is declared, and a File,
  // which its signature calls the Object it is.
  static std::string_view makes(std::string_view ns, std::string_view fn) {
    if (ns == "File" && fn == "open") return "File";
    if (fn != "new") return {};
    if (const NsGroupRef* ref = _ns_group_ref(ns); ref && ref->group)
      for (const auto& sig : ref->group->sigs)
        if (sig.sub.empty() && sig.name == "new" && is_value_type(sig.return_type))
          return sig.return_type;
    return {};
  }

  // Whether some use of `sym` does anything but read a member off it.
  bool escapes(size_t sym) {
    for (const auto* n : reads_[sym]) {
      if (n == res_.symbols[sym].declared_at) continue;
      auto p = n->parent.lock();
      if (!p || p->tag != "CALL"_ || p->nodes.empty() || p->nodes[0].get() != n ||
          p->nodes.size() < 2 || !is_member(*p->nodes[1]) ||
          p->nodes[1]->token == "get_or_put")
        return true;
    }
    return false;
  }

  // What the check reads of a class declaration, once per class.
  struct ClassFacts {
    bool settled = false;
    NameSet names;
  };
  const ClassFacts& class_facts(const peg::Ast& decl) {
    auto [it, fresh] = classes_.try_emplace(&decl);
    if (fresh) it->second = {class_settled(decl), instance_names(decl)};
    return it->second;
  }

  // Whether `n` is `self` (or `@`) read as a value rather than as the head
  // of a member chain: `f(self)`, `return self`, `[self]`.
  static bool self_as_value(const peg::Ast& parent, size_t i) {
    const peg::Ast& n = *parent.nodes[i];
    if (n.tag != "IDENTIFIER"_ || is_member(n) ||
        (n.token != "self" && n.token != "@"))
      return false;
    const size_t head = parent.tag == "CALL"_        ? 0
                        : parent.tag == "PLACE"_     ? 0
                        : parent.tag == "ASSIGNMENT"_ ? 2
                                                     : SIZE_MAX;
    return i != head || i + 1 >= parent.nodes.size() ||
           !is_member(*parent.nodes[i + 1]);
  }

  // A class whose instances this check can judge: no decorator that may
  // replace it, no method that writes `self[k]` (a member named at run
  // time), and no `self` let out as a value, which code anywhere could then
  // give such a member.
  static bool class_settled(const peg::Ast& decl) {
    if (!decorators_all_compile_time(decl)) return false;
    bool dynamic = false;
    auto walk = [&](auto& self, const peg::Ast& n) -> void {
      if (dynamic) return;
      for (size_t i = 0; i < n.nodes.size(); i++)
        if (self_as_value(n, i)) dynamic = true;
      if (n.tag == "ASSIGNMENT"_ || n.tag == "PLACE"_) {
        size_t first = n.tag == "ASSIGNMENT"_ ? 2 : 0;
        for (size_t i = first + 1; i < n.nodes.size(); i++)
          if (n.nodes[i]->original_tag == "INDEX"_ ||
              n.nodes[i]->tag == "INDEX"_ ||
              n.nodes[i]->original_tag == "SAFE_INDEX"_) {
            if (n.nodes[first]->token == "self" ||
                n.nodes[first]->token == "@")
              dynamic = true;
          }
      }
      if (n.tag == "CALL"_ && n.nodes.size() >= 2 &&
          (n.nodes[0]->token == "self" || n.nodes[0]->token == "@") &&
          is_member(*n.nodes[1]) && n.nodes[1]->token == "get_or_put")
        dynamic = true;
      for (const auto& c : n.nodes) self(self, *c);
    };
    walk(walk, decl);
    return !dynamic;
  }

  // The members an instance of `decl` is declared with.
  static NameSet instance_names(const peg::Ast& decl) {
    NameSet out;
    for (size_t j = first_non_decorator_index(decl) + 1; j < decl.nodes.size(); j++) {
      const peg::Ast& m = *decl.nodes[j];
      if (m.tag != "METHOD"_) continue;
      auto mv = view_method(m);
      if (mv.is_static) continue;
      out.emplace(mv.name);
      if (mv.name == "new" && mv.params)
        for (const auto& p : mv.params->nodes) {
          auto pv = view_parameter(*p);
          if (pv.is_field) out.emplace(pv.name);
        }
    }
    return out;
  }

  void check(const Recv& r, const peg::Ast& member, bool called) {
    std::string_view name = member.token;
    switch (r.shape) {
      case Shape::Value: {
        if (!called || value_has(r.type, name) || ufcs_.contains(name)) return;
        if (object_type(r.type) && trait_method(name)) return;
        report(member, missing_method_text(name, r.type), value_names(r.type));
        return;
      }
      case Shape::Object: {
        if (!called || canon_object_sigs().contains(name) || ufcs_.contains(name))
          return;
        NameSet keys;
        for (const auto& p : r.node->nodes)
          keys.emplace(view_object_property(*p).key->token);
        if (keys.contains(name)) return;
        if (sequence_shaped(keys) && canon_iterator_sigs().contains(name)) return;
        add_object_builtins(keys);
        report(member, missing_method_text(name, "Object"), keys);
        return;
      }
      case Shape::Instance: {
        if (!called) return;
        const NameSet& own = class_facts(*r.node).names;
        if (own.contains(name) || canon_object_sigs().contains(name) ||
            runtime_instance_member(name) || ufcs_.contains(name) ||
            trait_method(name) || member_names().contains(name))
          return;
        // A field the program assigns (`self.next = ...`) counts toward the
        // protocol as a declared method does.
        if ((sequence_shaped(own) || sequence_shaped(member_names())) &&
            canon_iterator_sigs().contains(name))
          return;
        NameSet candidates = own;
        add_object_builtins(candidates);
        report(member, missing_method_text(name, r.type), candidates);
        return;
      }
      case Shape::Namespace: {
        // A name with a leading underscore is the library's own, which the
        // catalog leaves out.
        const NamespaceNames* ns = namespace_names(r.type);
        if (!ns || !ns->complete || name.starts_with("_") ||
            canon_object_sigs().contains(name) || ns->names.contains(name))
          return;
        report(member, namespace_missing_member_text(r.type, name), ns->names);
        return;
      }
      case Shape::Module: {
        if (r.module->exports.contains(name) || canon_object_sigs().contains(name))
          return;
        if (called && ufcs_.contains(name)) return;
        report(member,
               std::format("module '{}' does not export '{}'", r.type, name),
               r.module->exports);
        return;
      }
      default:
        return;
    }
  }

  void report(const peg::Ast& at, std::string text, const NameSet& candidates) {
    if (auto s = nearest(at.token, candidates))
      text += std::format("; did you mean `{}`?", *s);
    out_.push_back(lint::Diagnostic{"UnknownMember", std::move(text),
                                    static_cast<int64_t>(at.line),
                                    static_cast<int64_t>(at.column),
                                    lint::Severity::Warning});
  }

  const peg::Ast& root_;
  const resolve::Resolution& res_;
  std::filesystem::path dir_;
  ModuleReader& reader_;
  std::vector<lint::Diagnostic>& out_;
  NameSet ufcs_;            // names a free function may answer a call by
  bool absorbed_ = false;   // absorb_program has run
  NameSet trait_methods_;   // the program's traits' methods
  NameSet member_names_;    // what the program may give an instance
  std::map<size_t, std::vector<const peg::Ast*>> reads_;  // symbol -> its name nodes
  std::map<size_t, Recv> lets_;                    // let_value, per symbol
  std::map<const peg::Ast*, ClassFacts> classes_;  // class_facts, per declaration
};

}  // namespace _detail

// Append the member check's warnings for the module `authored` (the source
// as written) at `path`.
inline void analyze_module(const peg::Ast& authored, const std::string& path,
                           ModuleReader& reader,
                           std::vector<lint::Diagnostic>& diags) {
  // Without the stdlib's global names no call can be told from UFCS.
  if (!lint::builtin_names()) return;
  auto res = resolve::resolve_module(authored, {}, lint::resolve_options());
  std::error_code ec;
  auto abs = std::filesystem::weakly_canonical(path, ec);
  if (ec) abs = std::filesystem::absolute(path);
  _detail::Checker(authored, res, abs, reader, diags).run();
}

}  // namespace culebra::lint_members
