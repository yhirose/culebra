// The effect lowering: `effect fn` / `perform` / `handle … with` become the
// functions, calls and suspensions the compiler knows, at parse time.
//
//   * `effect fn f(...) { BODY }` is `fn f(...) { BODY }`, and a `handle`'s body
//     a function of no arguments, each marked as what it is (parser.h
//     EffectRole): it runs in a frame that can suspend, as a generator's does
//     (rt/gen.inc.h), and a driver steps it (rt/eff.inc.h).
//   * In such a body — a *computation* — a `perform` and a call of an effect
//     fn are suspensions (the SUSPEND node, Compiler::compile_effect_suspend),
//     wherever an expression can stand. The rest of the body is compiled as
//     written, so its scopes, its `try`s and its `defer`s are a function's.
//   * Anywhere else the native stack is the continuation: a `perform` is the
//     call `__eff_perform(op, args)`, and a call of an effect fn an ordinary
//     one, which runs the computation to its end.
//   * `effect fn op(...)` without a body declares an operation: `op` itself,
//     which refuses a call, and the functions a `perform` goes through
//     (lower_operation).
//   * `handle { BODY } with op(x, k) { H } …` is the call
//     `__eff_handle(body, return clause or nil, op, class, at, clause, …)`.
//
// Every node made here stands where the one it replaces was written, so the
// positions of errors need nothing of their own.

#pragma once

#include "frontend/generator_rules.h"
#include "frontend/lint.h"
#include "frontend/parser.h"
#include "frontend/resolve.h"

#include <format>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace culebra {

// The names a PARAMETERS node binds, in order: a pattern's leaves, `*rest`
// and `**kw` included.
inline std::vector<std::string_view> collect_bound_param_names(
    const peg::Ast& params_ast) {
  std::vector<std::string_view> names;
  for (const auto& pn : params_ast.nodes) {
    if (is_kw_only_sep(*pn)) continue;
    auto pv = view_parameter(*pn);
    if (pv.pattern)
      for_each_pattern_leaf(*pv.pattern, [&](const peg::Ast& id, bool) {
        names.push_back(id.token);
      });
    else
      names.push_back(pv.name);
  }
  return names;
}

// The program's `effect fn` declarations by name: the effect fns (with a
// body), the operations (without) with the argument counts they pass, and the
// operations one of whose declarations has a `-> T`.
struct EffectDecls {
  std::set<std::string_view> fns;
  std::map<std::string_view, std::set<size_t>> ops;
  std::set<std::string_view> typed;
  bool uses = false;  // the program has a `handle` or a `perform`

  explicit EffectDecls(const peg::Ast& root) { walk(root); }
  bool none() const { return fns.empty() && ops.empty() && !uses; }

 private:
  void walk(const peg::Ast& n) {
    using namespace peg::udl;
    if (n.tag == "HANDLE"_ || n.tag == "PERFORM"_) uses = true;
    if (n.tag == "EFFECT_FN_DECL"_) {
      auto name = type_decl_name(n);
      if (effect_fn_has_body(n)) {
        fns.insert(name);
      } else {
        ops[name].insert(collect_bound_param_names(*n.nodes[1]).size());
        if (effect_fn_return_type(n)) typed.insert(name);
      }
    }
    for (auto& c : n.nodes) walk(*c);
  }
};

// The label positions, where an IDENTIFIER names something other than a
// variable: a key, a keyword, and the operation a `perform` or a clause names,
// which meets its handler by name.
inline bool is_label_position(const peg::Ast& parent, size_t i) {
  using namespace peg::udl;
  if (parent.nodes[i]->tag != "IDENTIFIER"_) return false;
  return (parent.tag == "OBJECT_PROPERTY"_ && i == 1 &&
          parent.nodes.size() >= 3) ||
         (parent.tag == "KWARG"_ && i == 0) ||
         (parent.tag == "OBJECT_PAT_ENTRY"_ && i == 0 &&
          parent.nodes.size() >= 2) ||
         ((parent.tag == "PERFORM"_ || parent.tag == "HANDLE_CLAUSE"_) &&
          i == 0);
}

// The first `self` in an effect fn's body that would be the body's own, a
// closure's in it included. A function written as an object-literal property
// takes its `self` from the object it is called on, a class's or a trait's
// methods have one of their own, and a member name (`x.self`) is no read.
inline const peg::Ast* find_self_ref(const peg::Ast& node) {
  using namespace peg::udl;
  if (node.tag == "CLASS_DECL"_ || node.tag == "TRAIT_DECL"_) return nullptr;
  if (node.tag == "IDENTIFIER"_ && node.original_tag != "DOT"_ &&
      node.original_tag != "SAFE_DOT"_ && node.token == "self")
    return &node;
  for (size_t i = 0; i < node.nodes.size(); i++) {
    const auto& c = *node.nodes[i];
    if (is_label_position(node, i)) continue;
    if (node.tag == "OBJECT_PROPERTY"_ && is_fn_boundary(c.tag)) continue;
    if (const auto* s = find_self_ref(c)) return s;
  }
  return nullptr;
}

// The first `return` in `node`, or `break` / `continue` to a loop around it,
// else nullptr. Stops where control has a frame of its own: a function or a
// method, a nested `handle`, a `defer` (whose `return` ends the defer).
//
// `open` is the labels of the loops within `node` that enclose the walk,
// innermost last (empty for an unlabelled one).
inline const peg::Ast* find_exit_from(const peg::Ast& node,
                                      std::vector<std::string_view>& open) {
  using namespace peg::udl;
  if (opens_own_body(node) || node.tag == "HANDLE"_ || node.tag == "DEFER"_)
    return nullptr;
  if (node.tag == "RETURN"_) return &node;
  if (node.tag == "BREAK"_ || node.tag == "CONTINUE"_) {
    auto label = break_label_of(node);
    bool leaves = label.empty() ? open.empty() : !std::ranges::contains(open, label);
    return leaves ? &node : nullptr;
  }
  const bool is_loop = node.tag == "WHILE"_ || node.tag == "FOR"_;
  const peg::Ast* label = is_loop ? loop_label_of(node) : nullptr;
  for (auto& c : node.nodes) {
    // A trailing `nobreak { … }` runs outside the loop.
    const bool inside = is_loop && c->tag != "NOBREAK_CLAUSE"_;
    if (inside) open.push_back(label ? label->token : std::string_view{});
    const auto* e = find_exit_from(*c, open);
    if (inside) open.pop_back();
    if (e) return e;
  }
  return nullptr;
}

class EffectsLowerer {
  using Node = std::shared_ptr<peg::Ast>;

 public:
  EffectsLowerer(const peg::Ast& root, const EffectDecls& decls)
      : decls_(decls),
        names_(resolve::resolve_module(root, {}, lint::resolve_options({}))) {}

  Node lower(Node n) {
    using namespace peg::udl;
    switch (n->tag) {
      case "EFFECT_FN_DECL"_:
        return effect_fn_has_body(*n) ? lower_effect_fn(n) : lower_operation(*n);
      case "HANDLE"_: return lower_handle(*n);
      case "PERFORM"_: return lower_perform(*n);
      case "CALL"_:
        if (in_.computation && calls_effect_fn(*n)) return lower_call(n);
        break;
      case "DEFER"_: {
        In in(*this, {.computation = in_.computation, .fn = in_.fn});
        in_.in_defer = in_.computation;
        return lower_children(n);
      }
      default: break;
    }
    if (!opens_own_body(*n)) return lower_children(n);
    In in(*this, {});
    return lower_children(n);
  }

 private:
  // What the code being walked is part of.
  struct Where {
    bool computation = false;
    bool in_defer = false;   // a `defer`'s, which cannot suspend
    std::string_view fn{};   // the effect fn `fn` names here, or empty
  };
  struct In {
    EffectsLowerer& l;
    Where saved;
    In(EffectsLowerer& l, Where w) : l(l), saved(std::exchange(l.in_, w)) {}
    ~In() { l.in_ = saved; }
    In(const In&) = delete;
    In& operator=(const In&) = delete;
  };

  const EffectDecls& decls_;
  const resolve::Resolution names_;  // of the program as written
  // The operations declared ahead of where the walk is: a `perform` goes
  // through the functions beside its declaration only once those have run.
  std::set<std::string_view> declared_;
  Where in_;

  // --- Nodes ---------------------------------------------------------------

  // Makes nodes that stand where `at` is written.
  struct Make {
    const peg::Ast& at;
    SynthNode nodes{at.path.c_str(), at.line, at.column};

    Node token(const char* tag, std::string_view text,
               const char* orig = "ARG_ITEM") const {
      return nodes.tok(tag, orig, text, at.line, at.column, at.position,
                       at.length);
    }
    Node group(const char* tag, const char* orig, std::vector<Node> kids) const {
      return nodes.grp(tag, orig, std::move(kids), at.position, at.length);
    }
    Node call(std::string_view fn, std::vector<Node> args) const {
      return nodes.replacing(
          at, "CALL", "CALL",
          {token("IDENTIFIER", fn, "PRIMARY"),
           group("ARG_LIST", "ARGUMENTS", std::move(args))});
    }
    Node suspend(std::vector<Node> kids) const {
      return nodes.replacing(at, "SUSPEND", "SUSPEND", std::move(kids));
    }
    Node array(std::vector<Node> elems) const {
      return group("ARRAY", "ARG_ITEM",
                   {group("SEQUENCE", "SEQUENCE", std::move(elems))});
    }
    Node function(EffectRole role, std::vector<Node> params, Node body) const {
      return group("FUNCTION", "ARG_ITEM",
                   {parameters(role, std::move(params)), std::move(body)});
    }
    Node parameters(EffectRole role, std::vector<Node> params) const {
      return group("PARAMETERS", kEffectRoleNames[static_cast<size_t>(role)],
                   std::move(params));
    }
  };
  static Node relabeled(const Node& n, const char* orig) {
    return std::make_shared<peg::Ast>(
        peg::Ast(*n, orig, n->position, n->length));
  }
  static Node copy(const peg::Ast& n) {
    auto out = std::make_shared<peg::Ast>(n);
    for (auto& c : out->nodes) c = copy(*c);
    return out;
  }

  Node lower_children(const Node& n) {
    for (auto& c : n->nodes) c = lower(c);
    return n;
  }

  // --- Suspensions -----------------------------------------------------------

  // `f(…)` or, in an effect fn's own body, `fn(…)`. What the name holds when
  // it runs decides: a value that is no effect fn is called all the same.
  bool calls_effect_fn(const peg::Ast& n) const {
    using namespace peg::udl;
    if (n.nodes.size() < 2 || n.nodes[0]->tag != "IDENTIFIER"_ ||
        n.nodes[1]->original_tag != "ARGUMENTS"_)
      return false;
    auto name = n.nodes[0]->token;
    return decls_.fns.contains(name) || (name == "fn" && !in_.fn.empty());
  }

  void refuse_in_defer(const peg::Ast& at, std::string_view what) const {
    if (in_.in_defer)
      refuse_syntax(at, std::format(
          "{} cannot appear inside a `defer` of an `effect fn` or `handle` "
          "body: a defer runs as its scope is left, so it cannot suspend. Do "
          "it before the scope ends.", what));
  }

  Node lower_call(const Node& n) {
    refuse_in_defer(*n, std::format("a call of effect fn '{}'",
                                    n->nodes[0]->token == "fn"
                                        ? in_.fn
                                        : n->nodes[0]->token));
    lower_children(n);
    const Make make{*n};
    if (n->nodes.size() == 2)
      return make.suspend({relabeled(n, "CALL")});
    // `f(…).x`: the call suspends, and the chain goes on from its value.
    auto call = make.group("CALL", "CALL", {n->nodes[0], n->nodes[1]});
    std::vector<Node> chain{make.group("SUSPEND", "PRIMARY", {call})};
    chain.insert(chain.end(), n->nodes.begin() + 2, n->nodes.end());
    return make.nodes.replacing(*n, "CALL", "CALL", std::move(chain));
  }

  // Whether the operation `op` names is declared around it.
  bool sees_operation(const peg::Ast& op) const {
    return decls_.ops.contains(op.token) && names_.uses.contains(&op);
  }

  // Where the `perform` sees its declaration, the arguments go through its
  // binder (lower_operation), and the value through its `-> T`; else they go
  // as written, positional only.
  Node lower_perform(const peg::Ast& n) {
    using namespace peg::udl;
    const auto op = n.nodes[0]->token;
    const bool bound =
        sees_operation(*n.nodes[0]) && declared_.contains(op);
    refuse_in_defer(n, std::format("`perform {}`", op));
    const Make make{n};
    auto items = n.nodes[1]->nodes;
    for (auto& item : items) {
      if (!bound && (item->tag == "KWARG"_ || item->tag == "KWARG_SPLAT"_))
        refuse_syntax(*item, std::format(
            "keyword and `**` arguments to `perform {}` need its `effect fn` "
            "declaration in scope.", op));
      item = lower(item);
      // An Array literal spells a spread `...`.
      if (!bound)
        item = item->tag == "ARG_SPLAT"_
                   ? Make{*item}.group("SPREAD_ELEM", "SEQ_ELEM", item->nodes)
                   : relabeled(item, "SEQ_ELEM");
    }
    Node args = bound ? relabeled(make.call(hold_text(std::format(
                                                "{}{}", kEffectArgsPrefix, op)),
                                            std::move(items)),
                                  "ARG_ITEM")
                      : make.array(std::move(items));
    std::vector<Node> request{make.token("STRING", op), std::move(args)};
    Node got = in_.computation ? make.suspend(std::move(request))
                               : make.call("__eff_perform", std::move(request));
    if (!bound || !decls_.typed.contains(op)) return got;
    return make.call(hold_text(std::format("{}{}", kEffectRetPrefix, op)),
                     {relabeled(got, "ARG_ITEM")});
  }

  // --- Declarations ------------------------------------------------------------

  static void refuse_yield(const peg::Ast& body, std::string_view place,
                           std::string_view wrap) {
    if (auto* y = find_yield_in_fn_body(body))
      refuse_syntax(*y, std::format(
          "`yield` cannot appear directly in {} — wrap it in a generator fn "
          "defined in (or outside) {}.", place, wrap));
  }
  static void refuse_yield_in_body(const peg::Ast& body) {
    refuse_yield(body, "an `effect fn` or `handle` body", "the body");
  }

  Node lower_effect_fn(const Node& n) {
    const auto& body = *n->nodes.back();
    if (const auto* s = find_self_ref(body))
      refuse_syntax(*s,
          "self is not available inside an effect fn body — bind it outside "
          "first (let me = self) and use that variable, or pass it as a "
          "parameter.");
    refuse_yield_in_body(body);
    auto kids = n->nodes;
    {
      // A default expression runs where the call binds its arguments.
      In in(*this, {});
      lower_children(kids[1]);
    }
    kids[1] = Make{*kids[1]}.parameters(EffectRole::Fn, kids[1]->nodes);
    {
      In in(*this, {.computation = true, .fn = type_decl_name(*n)});
      kids.back() = lower(kids.back());
    }
    return Make{*n}.nodes.replacing(*n, "MULTIFN_DECL", "MULTIFN_DECL",
                                    std::move(kids));
  }

  // An operation is three functions, with its parameters as written: `op`
  // refuses a direct call, at the declaration; `__eff_args_op` binds what a
  // `perform` passes, and is refused what `op` would be; `__eff_ret_op` is the
  // declared `-> T`, for the value a `perform` gets.
  Node lower_operation(const peg::Ast& n) {
    const auto op = type_decl_name(n);
    declared_.insert(op);
    const Make make{n};
    const auto generics = n.nodes[0]->token.substr(op.size());
    auto head = [&](std::string_view prefix) {
      return make.token(
          "CLASS_HEAD", hold_text(std::format("{}{}{}", prefix, op, generics)),
          "CLASS_HEAD");
    };
    auto parameters = [&] { return lower_children(copy(*n.nodes[1])); };
    std::vector<Node> names;
    for (auto name : collect_bound_param_names(*n.nodes[1]))
      names.push_back(make.token("IDENTIFIER", name, "SEQ_ELEM"));
    In in(*this, {});
    std::vector<Node> fns{
        make.group("MULTIFN_DECL", "STATEMENT",
                   {n.nodes[0], parameters(),
                    relabeled(make.call("__eff_refuse",
                                        {make.token("STRING", op)}),
                              "BLOCK")}),
        make.group("MULTIFN_DECL", "STATEMENT",
                   {head(kEffectArgsPrefix), parameters(),
                    relabeled(make.array(std::move(names)), "BLOCK")})};
    if (const auto* ret = effect_fn_return_type(n)) {
      auto v = make.group("PARAMETER", "PARAMETER",
                          {make.token("MUTABLE", "", "MUTABLE"),
                           make.token("IDENTIFIER", "v", "IDENTIFIER")});
      fns.push_back(make.group(
          "MULTIFN_DECL", "STATEMENT",
          {head(kEffectRetPrefix), make.parameters(EffectRole::None, {v}),
           copy(*ret), make.token("IDENTIFIER", "v", "BLOCK")}));
    }
    return make.group("STATEMENTS", "STATEMENT", std::move(fns));
  }

  // --- handle --------------------------------------------------------------

  // What a clause does with its continuation: "t" resumes as its last act (a
  // lone `resume(…)`, its body's final statement), "a" never names it, so the
  // `handle` is left with the clause's value, and "f" is anything else. In
  // doubt "f": it only costs a clear EffectError where no continuation can be
  // had, where a wrong "t" or "a" would be another meaning. An early `return`
  // is a path that does not resume, so it is "f" too.
  static const char* clause_class(const peg::Ast& body, std::string_view resume) {
    using namespace peg::udl;
    std::vector<const peg::Ast*> uses;
    bool returns = false;
    auto walk = [&](const peg::Ast& n, bool in_fn, auto&& self) -> void {
      if (n.tag == "IDENTIFIER"_ && n.token == resume) uses.push_back(&n);
      if (n.tag == "RETURN"_ && !in_fn) returns = true;
      for (auto& c : n.nodes) self(*c, in_fn || opens_own_body(*c), self);
    };
    walk(body, false, walk);
    if (uses.empty()) return "a";
    if (uses.size() != 1 || returns) return "f";
    const auto& last = *body_stmts(body).back();
    return last.tag == "CALL"_ && last.nodes.size() == 2 &&
                   last.nodes[0].get() == uses[0]
               ? "t"
               : "f";
  }

  // A clause as a function: its parameters as written, the code of the
  // function around the `handle`.
  Node lower_clause(const peg::Ast& clause, const Node& params,
                    const Node& body) {
    refuse_yield(*body, "a `handle` clause", "the clause");
    In in(*this, {});
    return Make{clause}.function(EffectRole::Clause, lower_children(params)->nodes,
                                 lower(body));
  }

  Node lower_handle(const peg::Ast& n) {
    using namespace peg::udl;
    const Make make{n};
    const auto& body = *n.nodes[0];
    std::vector<std::string_view> open;
    if (const auto* e = find_exit_from(body, open))
      refuse_syntax(*e,
          e->tag == "RETURN"_
              ? "`return` cannot appear in a `handle` body: it would end only "
                "the handle, not the function around it; give the value as the "
                "body's last expression."
              : std::format("`{}` cannot leave a `handle` body: it would end "
                            "only the handle, not the loop around it.",
                            e->tag == "BREAK"_ ? "break" : "continue"));
    refuse_yield_in_body(body);
    std::vector<Node> args(2);
    {
      In in(*this, {.computation = true, .fn = in_.fn});
      args[0] = make.function(EffectRole::Body, {}, lower(n.nodes[0]));
    }
    std::set<std::string_view> seen;
    for (size_t i = 1; i < n.nodes.size(); i++) {
      const auto& clause = *n.nodes[i];
      if (clause.tag == "RETURN_CLAUSE"_) {  // [PARAMETERS, BLOCK]
        if (args[1])
          refuse_syntax(clause, "a `handle` may have only one `return` clause.");
        if (clause.nodes[0]->nodes.size() != 1)
          refuse_syntax(clause,
                        "a `return` clause takes exactly one parameter "
                        "(`with return(value) { … }`).");
        args[1] = lower_clause(clause, clause.nodes[0], clause.nodes[1]);
        continue;
      }
      // [IDENTIFIER, PARAMETERS, BLOCK]
      const auto op = clause.nodes[0]->token;
      if (!seen.insert(op).second)
        refuse_syntax(clause, std::format(
            "duplicate handler clause for effect '{}' in one `handle`.", op));
      const auto& params = clause.nodes[1]->nodes;
      if (params.empty())
        refuse_syntax(clause,
                      "a handler clause needs a `resume` parameter (`with "
                      "op(resume) { … }`).");
      // One parameter for each name its operation's declaration binds:
      // refused here where the handle sees that declaration, and else when a
      // `perform` reaches it (rt/eff.inc.h).
      const size_t takes = params.size() - 1;
      if (sees_operation(*clause.nodes[0])) {
        const auto& passed = decls_.ops.at(op);
        if (passed.size() == 1 && *passed.begin() != takes)
          refuse_syntax(clause, effect_clause_arity_words(
                                    op, takes,
                                    std::to_string(*passed.begin())) + ".");
      }
      const Make here{clause};
      args.push_back(here.token("STRING", op));
      args.push_back(here.token(
          "STRING",
          clause_class(*clause.nodes[2], view_parameter(*params.back()).name)));
      args.push_back(here.token(
          "NUMBER", hold_text(std::to_string(pack_pos(clause.line,
                                                      clause.column)))));
      args.push_back(lower_clause(clause, clause.nodes[1], clause.nodes[2]));
    }
    if (!args[1]) args[1] = make.token("NIL", "nil");
    return make.call("__eff_handle", std::move(args));
  }
};

// Each node's `parent`, for a tree nodes were moved about in.
inline void link_parents(const std::shared_ptr<peg::Ast>& n) {
  for (auto& c : n->nodes) {
    c->parent = n;
    link_parents(c);
  }
}

// The generator check and the effect lowering over a module parsed as written
// (`parse()`).
inline std::shared_ptr<peg::Ast> apply_transforms(
    std::shared_ptr<peg::Ast> ast) {
  check_generators_in(*ast);
  if (EffectDecls decls(*ast); !decls.none()) {
    ast = EffectsLowerer(*ast, decls).lower(ast);
    link_parents(ast);
  }
  reject_orphan_yield(*ast);
  reject_sized_spread_mix(*ast);
  reject_brace_set(*ast);
  reject_or_pattern_binding(*ast);
  reject_invalid_new(*ast);
  return ast;
}

// Public parse entry: `parse()` plus the generator check and the effect
// lowering. Every caller that wants `yield` / effects support (the REPL, an
// embedder, the stdlib preamble) routes through here; the module loader runs
// the two steps itself, with the load's scope checks between them.
inline std::shared_ptr<peg::Ast> parse_with_transforms(
    const std::string& path, std::string& expr,
    std::vector<std::string>& msgs) {
  auto ast = parse(path, expr, msgs);
  return ast ? apply_transforms(ast) : ast;
}

}  // namespace culebra
