#pragma once

// The members of an imported module a module reads, bound once at the import
// (docs/language.md §24, "A module's members"). `m.f`, where `m` is an import
// and `f` a name the module exports, reads a binding the import declares
// beside `m`, named `m.f` (no identifier the grammar admits holds a dot),
// rather than reading `f` out of the namespace each time. The namespace is
// frozen (module_register), so the two read the same value, and the same
// wrapper for a member that reads `self` (`m.f == m.f`); what changes is
// what a function closes over: the members it reads, not the whole module
// and every value the module's own functions hold (an isolate is sent only
// those, docs/stdlib.md "Sendable").
//
// The loader runs this on each module once the modules it imports are
// loaded, after the lowerings, before any backend resolves it: each
// IMPORT_STMT gains, after its path, one IDENTIFIER per member the module
// reads, which the resolver declares and the compiler binds; each read chain
// `m.f...` then starts at that IDENTIFIER. A chain is a read wherever it is a
// CALL node: an assignment's target is spelled inside the ASSIGNMENT itself
// (`m.f = v` stays a write to the namespace, which refuses it).

#include "frontend/lint.h"
#include "frontend/parser.h"
#include "frontend/resolve.h"

#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace culebra {

// A synthesized name's storage: an AST token views its bytes, and an AST
// can outlive the module's source buffer. A few names a program.
inline std::string_view intern_module_member_name(std::string name) {
  static std::mutex mu;
  static std::unordered_set<std::string> names;  // nodes stay put
  std::lock_guard lock(mu);
  return *names.insert(std::move(name)).first;
}

// The member the binding `m.f` reads: `f`.
inline std::string_view module_member_of(std::string_view bound) {
  return bound.substr(bound.find('.') + 1);
}

// `exports_of(import)` is what the module an IMPORT_STMT names exports, or
// nullptr when the loader does not know it: a module imported back while it
// loads (a circular import), whose members are read where they are used,
// as it gains them.
inline void bind_module_members(
    peg::Ast& module, std::string_view source,
    const std::function<const std::set<std::string, std::less<>>*(
        const peg::Ast& import)>& exports_of) {
  using namespace peg::udl;
  // A module that imports nothing is left as it is, unresolved.
  bool imports_any = module.tag == "IMPORT_STMT"_;
  for (const auto& s : module.nodes)
    imports_any = imports_any || s->tag == "IMPORT_STMT"_;
  if (!imports_any) return;
  auto res = resolve::resolve_module(module, source, lint::resolve_options());
  // Each import's statement, by its alias's symbol, and the members it binds.
  struct Bound {
    peg::Ast* stmt = nullptr;
    const std::set<std::string, std::less<>>* exports = nullptr;
    std::map<std::string, std::string_view, std::less<>> members;
  };
  std::unordered_map<size_t, Bound> imports;
  for (const auto& d : res.declarations) {
    if (d.form != resolve::Form::Import) continue;
    auto stmt = d.node->parent.lock();
    if (!stmt || stmt->tag != "IMPORT_STMT"_) continue;
    imports[d.symbol] = {stmt.get(), exports_of(*stmt), {}};
  }
  if (imports.empty()) return;

  // The binding a read chain's head and its first member name, if they are
  // an import's and one of the names its module exports.
  auto bound_name = [&](const peg::Ast& call) -> std::string_view {
    if (call.nodes.size() < 2) return {};
    const peg::Ast& head = *call.nodes[0];
    const peg::Ast& member = *call.nodes[1];
    if (head.tag != "IDENTIFIER"_ || head.original_tag == "DOT"_ ||
        head.original_tag == "SAFE_DOT"_ || member.tag != "IDENTIFIER"_ ||
        member.original_tag != "DOT"_)
      return {};
    auto use = res.uses.find(&head);
    if (use == res.uses.end() || use->second.role != resolve::Role::Read)
      return {};
    auto it = imports.find(use->second.symbol);
    if (it == imports.end() || !it->second.exports ||
        !it->second.exports->contains(member.token))
      return {};
    auto& members = it->second.members;
    auto found = members.find(member.token);
    if (found == members.end())
      found = members
                  .emplace(std::string(member.token),
                           intern_module_member_name(std::format(
                               "{}.{}", head.token, member.token)))
                  .first;
    return found->second;
  };

  std::function<void(std::shared_ptr<peg::Ast>&)> walk =
      [&](std::shared_ptr<peg::Ast>& slot) {
        peg::Ast& n = *slot;
        if (n.tag == "CALL"_) {
          if (auto name = bound_name(n); !name.empty()) {
            // The chain keeps its own place and the name its head's, which
            // is where a read or a call of `m.f` reports what goes wrong.
            SynthNode synth{n.path.c_str(), n.line, n.column};
            const peg::Ast& head = *n.nodes[0];
            auto ident = [&](const char* orig) {
              return synth.tok("IDENTIFIER", orig, name, head.line,
                               head.column, head.position, head.length);
            };
            std::shared_ptr<peg::Ast> next;
            if (n.nodes.size() == 2) {
              // The chain is the member alone: the name stands where it stood.
              next = ident(n.original_name.c_str());
            } else {
              std::vector<std::shared_ptr<peg::Ast>> kids{ident("PRIMARY")};
              kids.insert(kids.end(), n.nodes.begin() + 2, n.nodes.end());
              next = synth.replacing(n, "CALL", "CALL", std::move(kids));
              for (auto& k : next->nodes) k->parent = next;
            }
            next->parent = n.parent;
            slot = next;
          }
        }
        for (auto& c : slot->nodes) walk(c);
      };
  for (auto& c : module.nodes) walk(c);

  for (auto& [_, b] : imports) {
    for (const auto& [member, name] : b.members) {
      auto alias = b.stmt->nodes[0];
      SynthNode synth{alias->path.c_str(), alias->line, alias->column};
      auto ident = synth.tok("IDENTIFIER", "IDENTIFIER", name, alias->line,
                             alias->column, alias->position, alias->length);
      ident->parent = alias->parent;
      b.stmt->nodes.push_back(std::move(ident));
    }
  }
}

}  // namespace culebra
