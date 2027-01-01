// Algebraic-effects AST transformation pass.
//
// `effect fn` / `perform` / `handle … with` are rewritten, at parse time,
// into plain culebra source (synthesized classes + calls into the `__Eff`
// runtime preamble), then re-parsed — the interp / JIT / AOT backends run
// the lowered code with no effects-specific support of their own, so the
// three backends stay symmetric for free.
//
// Design (dynamic scope, one-shot resume):
//   * An `effect fn f(...) { BODY }` (with body) lowers to a normal fn that
//     RETURNS a *computation object* — a flat-dispatch state machine whose
//     `_step()` runs the body until the next suspension point, then hands
//     control back to the driver. A signature-only `effect fn op(...)`
//     declares an operation and lowers to a throwing stub.
//   * A suspension point is a statement-level `perform op(args)` (SUSPEND) or
//     a statement-level call to another effect fn (DELEGATE). The body may use
//     arbitrary control flow — if / while / for (desugared to while) with
//     break / continue / return — lowered by a flat-dispatch CPS builder (see
//     `build_dispatch`). An
//     expression-nested `perform` is first hoisted to statement level by an
//     A-normalization pre-pass (`anf_program`), so the CPS layer only ever
//     sees statement-level suspensions. A `perform` in a control-flow
//     condition / iterable, or a nested `handle` that captures an enclosing
//     binding, is rejected symmetrically.
//   * `handle { BODY } with op(params, resume) { H }` lowers to
//     `__Eff.handle(<BODY as a computation>, "op", <handler adapter>)`. The
//     driver (`__Eff.drive`, in src/preambles/effects.cul) walks the
//     dynamically-scoped handler stack; `resume` is the one-shot continuation
//     (an ordinary RC value, so leak-safety is inherited from ordinary RC).
//     Handles may nest.
//
// Built from the source-slice / local-rewrite helpers of state_lowering.h:
// everything here is "splice verbatim source between suspension points,
// rebuild only the seams".

#pragma once

#include "frontend/state_lowering.h"
#include "frontend/parser.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace culebra {

// Return-tag protocol shared with the `__Eff` driver (effects.cul):
//   0 = DONE     — `self._eff_val` holds the computation's result
//   1 = SUSPEND  — `self._eff_op` / `self._eff_args` describe a perform
//   2 = DELEGATE — `self._eff_delegate` is a sub-computation to drive
inline constexpr int EFF_DONE = 0;
inline constexpr int EFF_SUSPEND = 1;
inline constexpr int EFF_DELEGATE = 2;

// `effect_fn_has_body` (EFFECT_FN_DECL shape) lives in parser.h alongside the
// other AST-layout helpers, shared with the lint pass.

// Where a walk over an effect body stops: at a body of its own
// (opens_own_body), whose code runs when it is called, as ordinary code, and
// at a nested `handle`, a computation of its own. What lies past either is
// none of this body's — not its suspensions, its defers, its named fns.
inline bool ends_effect_body(const peg::Ast& n) {
  using namespace peg::udl;
  return opens_own_body(n) || n.tag == "HANDLE"_;
}

// The declared name, its Generic parameters aside.
inline std::string effect_fn_name(const peg::Ast& decl) {
  return std::string(type_decl_name(decl));
}

// CULEBRA_TRANSFORM_STATS: 0 unset, 1 the sizes the lowering synthesized,
// 2 the fragments too (apply_transforms).
inline int transform_stats_level() {
  const char* s = std::getenv("CULEBRA_TRANSFORM_STATS");
  return !s ? 0 : std::string_view(s) == "2" ? 2 : 1;
}

// The program's `effect fn` declarations by name: the effect fns (with a
// body), the operations (without) with the argument counts they pass, and the
// names one of them gives a `-> T`.
struct EffectDecls {
  std::set<std::string, std::less<>> fns;
  std::map<std::string, std::set<size_t>, std::less<>> ops;
  std::set<std::string, std::less<>> typed;
};

inline EffectDecls collect_effect_decls(const peg::Ast& root) {
  using namespace peg::udl;
  EffectDecls out;
  std::function<void(const peg::Ast&)> walk = [&](const peg::Ast& n) {
    if (n.tag == "EFFECT_FN_DECL"_) {
      auto name = effect_fn_name(n);
      if (effect_fn_has_body(n))
        out.fns.insert(name);
      else
        out.ops[name].insert(collect_bound_param_names(*n.nodes[1]).size());
      if (effect_fn_return_type(n)) out.typed.insert(name);
    }
    for (auto& c : n.nodes) walk(*c);
  };
  walk(root);
  return out;
}

// A statement-level suspension point discovered by the splitter.
struct EffSuspension {
  enum Kind { Perform, Delegate } kind;
  const peg::Ast* target = nullptr;  // the name bound to the result, if any
  bool binds = false;      // true when the statement was `let target = …`
  std::string type;        // the `T` of a `let target: T = …`, or empty
  const peg::Ast* stmt = nullptr;  // that `let`, where a wrong type is refused
  std::string op;          // Perform: operation name
  std::string args_array;  // Perform: `[a, b, …]` source (rewritten, anchored)
  std::string call_src;    // Delegate: the effect-fn call source (rewritten, anchored)
  std::string check;       // what the resumed value passes through (resume_check)
  std::string prov;        // ` #@culebra:N` marker for the emitted line ("" = none)
  int64_t at = 0;          // Perform: original position, packed (for EffectError)
};

// Classification of a leaf body statement: a statement-level suspension
// (`perform` / effect-fn call, possibly bound by `let`) or a plain Verbatim
// statement. Reached only after A-normalization, so a suspension still hidden
// in an expression is rejected — keeping interp and JIT honestly in step.
struct EffStmtClass {
  enum Kind { Verbatim, Suspend } kind;
  EffSuspension susp;  // when kind == Suspend
};

// Each bare `self` reference under `node` that is the body's own, in source
// order, until `f(ref, shorthand)` returns true (and then this does);
// `shorthand` says the ref is an object literal's `{self}`, its key too. An
// effect fn's body may not hold one (reject_self_in_body); in a handle body,
// each is the instance the handle sits in (EffectsLowerer::captures_outer).
// Nested functions are searched too: a closure defined in the body reads the
// body's own `self`.
//
// Two things stop the walk. A function WRITTEN as an object-literal property
// (`{m: fn () { self.x }}`) takes its `self` from whatever object it is
// called on — ordinary code. A class/trait declaration has a `self` of its
// own in its methods. Non-reference identifiers are skipped too: member
// names (`x.self`, `x?.self`) and the label positions `is_label_position`
// names.
template <class F>
inline bool for_each_self_ref(const peg::Ast& node, F&& f,
                              bool shorthand = false) {
  using namespace peg::udl;
  if (node.tag == "CLASS_DECL"_ || node.tag == "TRAIT_DECL"_) return false;
  if (node.tag == "IDENTIFIER"_ && node.original_tag != "DOT"_ &&
      node.original_tag != "SAFE_DOT"_ && node.token == "self")
    return f(node, shorthand);
  for (size_t i = 0; i < node.nodes.size(); i++) {
    const auto& c = *node.nodes[i];
    if (is_label_position(node, i)) continue;
    if (node.tag == "OBJECT_PROPERTY"_ && is_fn_boundary(c.tag)) continue;
    bool key_too = node.tag == "OBJECT_PROPERTY"_ && node.nodes.size() == 2;
    if (for_each_self_ref(c, f, key_too)) return true;
  }
  return false;
}

// The first of them, or null.
inline const peg::Ast* find_self_ref_in_fn_body(const peg::Ast& node) {
  const peg::Ast* first = nullptr;
  for_each_self_ref(node, [&](const peg::Ast& s, bool) {
    first = &s;
    return true;
  });
  return first;
}

// The refusal of `self` in a body. `what` names the body in the message; the
// rest of the sentence — and so the workaround a user is told — is one
// string. `body` is parsed from `src`.
inline void reject_self_in_body(const peg::Ast& body, const std::string& src,
                                std::string_view what) {
  if (auto* s = find_self_ref_in_fn_body(body)) {
    auto p = source_pos(*s, src);
    throw CulebraError(
        "SyntaxError",
        std::format("self is not available inside {} — bind it outside first "
                    "(let me = self) and use that variable, or pass it as a "
                    "parameter.", what),
        p.line, p.col);
  }
}

// Locate the first named function definition (`fn name(...) { ... }`, a
// MULTIFN_DECL) in `body`, however deep in control flow (if / for / while /
// block / try), but NOT inside a nested fn VALUE (an anonymous
// `fn (...) {...}` / `|x| ...`, which opens its own scope and binds fine).
// Returns nullptr if none. An effect body is refused one nested in control
// flow: its lowering has no state to bind such a definition in.
inline const peg::Ast* find_nested_fndef(const peg::Ast& body) {
  using namespace peg::udl;
  const peg::Ast* found = nullptr;
  std::function<void(const peg::Ast&)> walk = [&](const peg::Ast& n) {
    for (auto& c : n.nodes) {
      if (found) return;
      if (c->tag == "MULTIFN_DECL"_) {
        found = c.get();
        return;
      }
      // A nested fn VALUE or a class or trait member keeps its own scope, and
      // a nested `handle` opens its own computation scope (the effects pass
      // validates fns inside it) — leave them (and their inner defs) alone.
      if (ends_effect_body(*c)) continue;
      walk(*c);
    }
  };
  walk(body);
  return found;
}

class EffectsLowerer {
 public:
  // `src_is_original` marks the one lowerer bound to the user's real file (set
  // by transform_effects_in); its body slices get `#@culebra:<line>` provenance
  // markers on entry, which every later text stage carries as comments so the
  // final fragment parse can restore original line numbers (see the marker
  // helpers in state_lowering.h).
  // `path` names the parse label `src` belongs to (the file path for the
  // original, a fragment label for re-parses); the transform() walk uses it to
  // notice subtrees spliced in from other fragments.
  EffectsLowerer(const std::string& src, const EffectDecls& decls,
                 bool src_is_original = false, std::string path = "")
      : src_(src), decls_(decls),
        src_is_original_(src_is_original), path_(std::move(path)),
        markers_{src, src_is_original} {}

  // The program the walk starts at: what says which names are visible
  // around a lowered body, so whether a bare `x = …` in it declares or
  // reassigns.
  void set_scope_root(const peg::Ast* root) { names_.root = root; }

  // --- entry: rebuild the tree, lowering effect constructs -------------
  std::shared_ptr<peg::Ast> transform(std::shared_ptr<peg::Ast> ast) {
    using namespace peg::udl;
    // A subtree from another fragment (e.g. a body spliced in by a nested
    // lowering) indexes that fragment's buffer, not ours — hand the walk to a
    // lowerer over the right slice base.
    if (!path_.empty() && ast->path != path_) {
      if (auto src = fragment_source_for(ast->path)) {
        return sub_lowerer(*src, false, ast->path).transform(ast);
      }
    }
    if (ast->tag == "EFFECT_FN_DECL"_) return lower_effect_fn_decl(ast);
    if (ast->tag == "HANDLE"_) return lower_handle(ast);
    if (ast->tag == "PERFORM"_) {
      // Reached through the generic walk => not consumed by an effect fn /
      // handle body, i.e. a `perform` in ordinary (non-effect) code. No
      // suspension is possible here (the native stack is the continuation),
      // so lower it to a direct dispatch off the dynamic handler stack —
      // tail/abort clauses serve it; a full-control clause raises at runtime.
      // The sub-lower inside reparse_expr recursively handles effect
      // constructs nested in the argument expressions.
      std::string op = std::string(ast->nodes[0]->token);
      auto parts = perform_parts(*ast, {});
      int64_t line = err_line(*ast);
      auto synth = std::make_shared<std::string>(std::format(
          "fn __eff_perform_wrapper__() {{\n"
          "  {}({}(\"{}\", {}, {}))\n"
          "}}\n",
          parts.check, driver_call("perform_direct", *ast),
          op, parts.args, err_at(*ast)));
      return reparse_expr(synth, line, names_.visible());
    }
    std::optional<InEffectFn> frame;
    if (auto own = frame_effect_fn(*ast)) frame.emplace(*this, std::move(*own));
    return transform_children(ast);
  }

 private:
  std::shared_ptr<peg::Ast> transform_children(std::shared_ptr<peg::Ast> ast) {
    names_.walk_children(*ast, [&](std::shared_ptr<peg::Ast>& child) {
      return transform(child);
    });
    return ast;
  }

  // While a body is lowered, which effect fn it is (own_effect_fn_).
  struct InEffectFn {
    EffectsLowerer& l;
    std::string saved;
    InEffectFn(EffectsLowerer& l_, std::string name)
        : l(l_), saved(std::exchange(l_.own_effect_fn_, std::move(name))) {}
    ~InEffectFn() { l.own_effect_fn_ = std::move(saved); }
    InEffectFn(const InEffectFn&) = delete;
    InEffectFn& operator=(const InEffectFn&) = delete;
  };
  // What own_effect_fn_ becomes inside `n`, when `n` is a function: a frame
  // the lowering wrote around user code keeps it (an effect fn's maker names
  // it), and a function the user wrote has a `fn` of its own.
  static std::optional<std::string> frame_effect_fn(const peg::Ast& n) {
    using namespace peg::udl;
    if (!opens_own_body(n)) return std::nullopt;
    const peg::Ast* marker =
        n.nodes.empty() ? nullptr : lowered_frame_marker(*n.nodes.back());
    if (!marker) return std::string();
    if (auto f = lowered_frame_fn_from(*marker); !f.empty())
      return std::string(f);
    return std::nullopt;
  }

  const std::string& src_;
  const EffectDecls& decls_;
  bool src_is_original_ = false;
  std::string path_;
  Surroundings names_;
  mutable LineMarkers markers_;
  mutable SourceResolver resolver_;

  // The effect fn whose body is being lowered, where `fn` is that effect
  // fn: a `fn(…)` there delegates as a call by its name does. Empty outside
  // one, and inside a function the user wrote in one (transform()).
  std::string own_effect_fn_;

  // The operations whose declaration the walk has already lowered, shared by
  // every lowerer of one program. The helpers lowered beside a declaration
  // (`__eff_args_op`) are plain `fn`s spliced where it stands, which code
  // written ahead of it cannot reach (the same order an effect fn is called
  // in), so a `perform` binds through one only after it.
  std::shared_ptr<std::set<std::string, std::less<>>> lowered_ops_ =
      std::make_shared<std::set<std::string, std::less<>>>();

  // A lowerer over another buffer for the same body: every lowerer this one
  // makes comes from here, so each knows which effect fn it is in. It starts
  // with no names around it (names_); sub_lowerer also hands it this one's.
  EffectsLowerer lowerer_over(const std::string& src,
                              bool src_is_original = false,
                              std::string path = "") const {
    EffectsLowerer sub(src, decls_, src_is_original, std::move(path));
    sub.own_effect_fn_ = own_effect_fn_;
    sub.lowered_ops_ = lowered_ops_;
    return sub;
  }
  // lowerer_over, at the same place in the program (names_ too).
  EffectsLowerer sub_lowerer(const std::string& src, bool src_is_original = false,
                             std::string path = "") const {
    EffectsLowerer sub = lowerer_over(src, src_is_original, std::move(path));
    sub.names_ = names_;
    return sub;
  }

  // Error position: where the node was written when it was copied from user
  // code, else its line's provenance marker (or its raw fragment line) and its
  // fragment column.
  SourcePos err_pos(const peg::Ast& n) const {
    if (auto p = resolver_.resolve(src_, n)) return *p;
    long m = static_cast<long>(markers_.orig_line(n));
    return {m ? m : static_cast<long>(n.line), static_cast<long>(n.column)};
  }
  int64_t err_line(const peg::Ast& n) const { return err_pos(n).line; }
  // The position `__raise_at` reads.
  int64_t err_at(const peg::Ast& n) const {
    auto p = err_pos(n);
    return culebra::pack_pos(p.line, p.col);
  }
  // The driver's `__Eff.<fn>`, to be called in the place of `n`: a trace
  // names the position of `n`, not one of the synthesized text.
  std::string driver_call(std::string_view fn, const peg::Ast& n) const {
    return anchored(standing_at("__Eff." + std::string(fn), n, src_));
  }
  std::string mk(const peg::Ast& n) const { return markers_.mk(n); }
  // Re-attach `n`'s marker when `x` is a single-line slice (the trailing
  // marker sits outside the node span, so the slice dropped it).
  void reattach_marker(MappedSource& x, const peg::Ast& n) const {
    if (x.text().find('\n') == std::string::npos) x += mk(n);
  }

  std::string_view slice(const peg::Ast& n) const {
    return ast_source_slice(n, src_);
  }
  // `n`'s source, to emit (see MappedSource).
  MappedSource source_of(const peg::Ast& n) const {
    return node_source(n, src_);
  }
  // A block's statements (block_inner_span), with `edits`.
  MappedSource inner_source(const peg::Ast& block,
                            std::vector<SourceEdit> edits = {}) const {
    auto [begin, end] = block_inner_span(block, src_);
    return splice_source(src_, begin, end, std::move(edits));
  }

  // First CLASS_DECL anywhere under `n`, nested fn values included. nullptr
  // when absent.
  static const peg::Ast* find_class_decl(const peg::Ast& n) {
    using namespace peg::udl;
    if (n.tag == "CLASS_DECL"_) return &n;
    for (auto& c : n.nodes) {
      if (auto* d = find_class_decl(*c)) return d;
    }
    return nullptr;
  }

  // Detect `f(args)` where f is a known effect fn (a Delegate suspension).
  // Requires the plain call shape [IDENTIFIER, ARGUMENTS]; a method chain or
  // indexed callee is left verbatim (and, if it hides a perform, rejected
  // elsewhere).
  bool is_effect_call(const peg::Ast& n) const {
    using namespace peg::udl;
    // A plain `name(args)` call is a CALL with exactly two children: the
    // callee IDENTIFIER and its argument list (ARGUMENTS collapses to ARG_LIST
    // after optimization). A method chain / indexed callee has more children,
    // and `name.member` / `name[i]` have the same two with another postfix,
    // which reads the effect fn rather than calling it.
    if (n.tag != "CALL"_ || n.nodes.size() != 2) return false;
    if (n.nodes[0]->tag != "IDENTIFIER"_) return false;
    if (n.nodes[1]->original_tag != "ARGUMENTS"_) return false;
    return !effect_callee(*n.nodes[0]).empty();
  }
  // The effect fn a call's head names: itself, or for `fn` the effect fn
  // whose body this is. Empty for anything else.
  std::string effect_callee(const peg::Ast& head) const {
    std::string name(head.token);
    if (name == "fn") return own_effect_fn_;
    return decls_.fns.count(name) ? name : std::string();
  }

  // True if a perform/effect-call is reachable inside `n` (used to reject
  // suspensions the thin slice can't lower — e.g. buried in an if/while body
  // or a compound expression). Stops at fn boundaries and at HANDLE (a nested
  // handle re-establishes its own effect scope).
  bool has_suspension(const peg::Ast& n) const {
    using namespace peg::udl;
    if (ends_effect_body(n)) return false;
    if (n.tag == "PERFORM"_) return true;
    if (is_effect_call(n)) return true;
    for (auto& c : n.nodes)
      if (has_suspension(*c)) return true;
    return false;
  }

  // Whether the operation `op` names is declared around the body being
  // lowered, so the helpers lowered next to it are in reach. A body's own
  // declaration is one of its slots, which the lowering's text cannot name.
  bool sees_operation(const peg::Ast& op, const PromotedLocals& rewrite) const {
    return decls_.ops.contains(op.token) && !rewrite.slot(op) &&
           names_.sees(op.token);
  }
  // sees_operation, and its lowered helpers already stand ahead of here.
  bool reaches_operation(const peg::Ast& op,
                         const PromotedLocals& rewrite) const {
    return sees_operation(op, rewrite) && lowered_ops_->contains(op.token);
  }

  // A `perform`'s arguments, as source, and the check its resumed value
  // passes through (resume_check).
  struct PerformParts {
    std::string args;
    std::string check;
  };
  // Where the perform sees its declaration, the arguments go through its
  // binder (`__eff_args_op(…)`, standing at the perform, so a call it does
  // not take is refused there as `op`'s); else as written, positional only.
  PerformParts perform_parts(const peg::Ast& perform,
                             const PromotedLocals& rewrite) const {
    using namespace peg::udl;
    const auto& op = *perform.nodes[0];
    const auto& arguments = *perform.nodes[1];
    bool bound = reaches_operation(op, rewrite);
    MappedSource out =
        bound ? standing_at("__eff_args_" + std::string(op.token) + "(",
                            perform, src_)
              : MappedSource("[");
    for (size_t i = 0; i < arguments.nodes.size(); i++) {
      const auto& item = *arguments.nodes[i];
      if (!bound && (item.tag == "KWARG"_ || item.tag == "KWARG_SPLAT"_)) {
        throw CulebraError(
            "SyntaxError",
            std::format("keyword and `**` arguments to `perform {}` need its "
                        "`effect fn` declaration in scope.",
                        op.token),
            err_pos(item).line, err_pos(item).col);
      }
      if (i > 0) out += ", ";
      // Unbound, the arguments are an Array literal, which spells a spread
      // `...`; bound, they stay a call's.
      if (!bound && item.tag == "ARG_SPLAT"_) {
        out += "...";
        out += as_written(*item.nodes[0], rewrite);
        continue;
      }
      out += as_written(item, rewrite);
    }
    out += bound ? ")" : "]";
    return {anchored(out), bound ? resume_check(op.token, perform) : ""};
  }

  // The head of the call a resumed value of `name` passes through, standing
  // at `site` as a plain fn's return check stands at its call; empty when no
  // declaration of `name` has a `-> T`.
  std::string resume_check(std::string_view name, const peg::Ast& site) const {
    if (!decls_.typed.contains(name)) return {};
    return anchored(standing_at("__eff_ret_" + std::string(name), site, src_));
  }

  // Classify a body statement. `rewrite` is the promoted names (params + body
  // locals) and which of them are boxed.
  EffStmtClass classify(const peg::Ast* stmt,
                        const PromotedLocals& rewrite) const {
    using namespace peg::udl;
    const auto* s = unwrap_stmt(stmt);

    // `let x = perform …` / `let x = effectfn(…)`
    if (s->tag == "ASSIGNMENT"_) {
      auto av = view_assignment(*s);
      const peg::Ast* rhs = av.rhs;
      bool bind = av.is_let && av.lvalcnt == 1 && !av.compound;
      const peg::Ast* target = nullptr;
      if (bind) {
        const auto& lval = *s->nodes[av.lvaloff];
        if (lval.tag == "IDENTIFIER"_) target = &lval;
        else bind = false;
      }
      auto binding = [&](EffSuspension su) {
        su.type = av.type_annotation;
        su.stmt = s;
        return EffStmtClass{EffStmtClass::Suspend, std::move(su)};
      };
      if (rhs->tag == "PERFORM"_) {
        if (!bind) {
          throw CulebraError(
              "SyntaxError",
              "`perform` can only bind to a fresh `let x = perform …` in this "
              "slice (no compound / destructuring / re-assignment targets).",
              err_pos(*s).line, err_pos(*s).col);
        }
        return binding(make_perform(*rhs, target, /*binds=*/true, rewrite));
      }
      if (is_effect_call(*rhs)) {
        if (!bind) {
          throw CulebraError(
              "SyntaxError",
              "an effect-fn call can only bind to a fresh `let x = f(…)` in "
              "this slice.",
              err_pos(*s).line, err_pos(*s).col);
        }
        return binding(make_delegate(*rhs, target, /*binds=*/true, rewrite));
      }
      // Plain assignment: verbatim, but must not hide a suspension.
      if (has_suspension(*s)) reject_hidden(*s);
      return EffStmtClass{EffStmtClass::Verbatim, {}};
    }

    // bare `perform …`
    if (s->tag == "PERFORM"_) {
      return EffStmtClass{EffStmtClass::Suspend,
                          make_perform(*s, nullptr, /*binds=*/false, rewrite)};
    }
    // bare `effectfn(…)`
    if (is_effect_call(*s)) {
      return EffStmtClass{EffStmtClass::Suspend,
                          make_delegate(*s, nullptr, /*binds=*/false, rewrite)};
    }

    // Any other statement is verbatim — as long as no suspension hides in it.
    if (has_suspension(*s)) reject_hidden(*s);
    return EffStmtClass{EffStmtClass::Verbatim, {}};
  }

  void reject_hidden(const peg::Ast& s) const {
    throw CulebraError(
        "SyntaxError",
        "a `perform` / effect-fn call is only supported at statement level "
        "here — bind it first (`let x = perform …`).",
        err_pos(s).line, err_pos(s).col);
  }

  EffSuspension make_perform(const peg::Ast& perform, const peg::Ast* target,
                             bool binds,
                             const PromotedLocals& rewrite) const {
    EffSuspension su;
    su.kind = EffSuspension::Perform;
    su.target = target;
    su.binds = binds;
    su.op = std::string(perform.nodes[0]->token);
    auto parts = perform_parts(perform, rewrite);
    su.args_array = std::move(parts.args);
    su.check = std::move(parts.check);
    su.prov = mk(perform);
    su.at = err_at(perform);
    return su;
  }

  EffSuspension make_delegate(const peg::Ast& call, const peg::Ast* target,
                              bool binds,
                              const PromotedLocals& rewrite) const {
    EffSuspension su;
    su.kind = EffSuspension::Delegate;
    su.target = target;
    su.binds = binds;
    // A delegate site needs the un-driven computation, not a driven result:
    // route to the maker half of the decl pair (`f(…)` -> `__eff_comp_f(…)`).
    // The maker is declared right next to `f`, so it is visible wherever `f`
    // is. A local binding shadowing the effect-fn name
    // must not be silently redirected to the global maker (`is_effect_call`
    // is name-set based), so reject the shadow at lower time.
    std::string callee = effect_callee(*call.nodes[0]);
    if (rewrite.declares(*call.nodes[0])) {
      throw CulebraError(
          "SyntaxError",
          std::format("a local binding shadows effect fn '{}' at a call site "
                      "inside an effect body.",
                      callee),
          err_pos(call).line, err_pos(call).col);
    }
    // From the callee on, which is renamed in place, to where the call itself
    // ends: one a block collapsed onto has the block's range.
    reject_exit_from(call);
    std::vector<SourceEdit> edits;
    collect_promoted_edits(call, src_, rewrite, edits, EditSite::Expr);
    auto name_at = source_offset(*call.nodes[0], src_);
    edits.push_back(
        {name_at, call.nodes[0]->token.size(), "__eff_comp_" + callee});
    su.call_src = anchored(
        splice_source(src_, name_at, written_end(call), std::move(edits)));
    su.check = resume_check(callee, call);
    su.prov = mk(call);
    return su;
  }

  // --- A-normalization (expression-nested perform) ---------------------
  //
  // The straight-line splitter (`build_step`) only lowers a suspension that
  // sits at statement level (`let x = perform …` / a bare `perform …`). A
  // `perform` buried in a larger expression (`let x = f(perform a()) + 1`)
  // is first hoisted, here, into a sequence of statement-level bindings —
  // ANF (administrative-normal form) — so the splitter then handles it with
  // no changes. This is a source pre-pass over the (already re-parsed) body:
  // every `perform` / effect-fn call in an expression position is bound to a
  // fresh `_eff_anf_N` temp, in left-to-right evaluation order, and operands to
  // the left of a suspension are frozen into temps so their evaluation order
  // (and side effects) are preserved across the suspension.
  //
  // Scope of this slice (matching the thin-slice's "reject, don't guess"
  // stance): only *unconditionally-evaluated* positions are hoisted —
  // arithmetic / comparison / bitwise chains, unary operators, positional
  // call arguments, subscripts, and array elements. A `perform` in a
  // conditionally-evaluated position (`&&` / `||` / `??` right arm, a
  // ternary arm, `??=`'s right side, past the second operand of a chained
  // comparison) or behind a non-trivial callee (a method chain whose
  // receiver would need freezing) is rejected with a symmetric SyntaxError —
  // generated-`if` guards and receiver freezing are the next sub-cycle.
  // Because this is a parse-time rewrite, interp / JIT / AOT stay in step
  // for free, rejections included.

  static bool is_operator_node(const peg::Ast& n) {
    // Operator leaves in the precedence chain are named `*_OPERATOR`
    // (ADDITIVE_OPERATOR, MULTIPLICATIVE_OPERATOR, CONDITION_OPERATOR, …);
    // everything else at a chain node's children is an operand.
    static const std::string suffix = "_OPERATOR";
    const std::string& s = n.name;
    return s.size() >= suffix.size() &&
           std::equal(suffix.rbegin(), suffix.rend(), s.rbegin());
  }

  // A re-evaluable leaf: a literal. Freezing one before a suspension is
  // unnecessary, having no side effect and no state. An identifier is NOT
  // one: a `mut` the handler (or any closure it runs) also captures can
  // change across the suspension, and `n + perform ask()` must have read
  // `n` first.
  static bool is_atom(const peg::Ast& n) {
    using namespace peg::udl;
    switch (n.tag) {
      case "NUMBER"_:
      case "FLOAT"_:
      case "STRING"_:
      case "RAW_STRING"_:
      case "BOOLEAN"_:
      case "NIL"_:
        return true;
      default:
        return false;
    }
  }

  // Infix chains whose operands are evaluated left-to-right, so each is a safe
  // hoist site. Of a comparison's only the first two are, and `anf` refuses a
  // suspension past them.
  static bool is_eager_chain(unsigned int tag) {
    using namespace peg::udl;
    return tag == "ADDITIVE"_ || tag == "MULTIPLICATIVE"_ || tag == "POWER"_ ||
           tag == "CONDITION"_ || tag == "BIT_OR"_ || tag == "BIT_XOR"_ ||
           tag == "BIT_AND"_ || tag == "SHIFT"_ || tag == "RANGE"_;
  }

  static bool is_unary(unsigned int tag) {
    using namespace peg::udl;
    return tag == "UNARY_PLUS"_ || tag == "UNARY_MINUS"_ ||
           tag == "UNARY_NOT"_ || tag == "UNARY_BNOT"_;
  }

  std::string fresh_temp(int& ctr) const {
    return std::format("{}{}", PromotedLocals::kOperandPrefix, ctr++);
  }

  // The source inside the enclosing `[ … ]` of a (pos/len-polluted)
  // subscript node.
  MappedSource index_source(const peg::Ast& post) const {
    auto s = slice(post);
    size_t lb = s.find('[');
    size_t rb = s.rfind(']');
    if (lb != std::string_view::npos && rb != std::string_view::npos &&
        rb > lb) {
      return splice_source(src_, post.position + lb + 1, post.position + rb,
                           {});
    }
    return source_of(post);
  }

  // ANF an expression given as source text (used to sidestep pos/len
  // pollution): re-parse it, on its own clean buffer, as the RHS of a throwaway
  // `let`, then ANF that clean subtree — hoists and the temp counter thread
  // through the caller's. `context` only supplies a position for a parse-error
  // rejection.
  MappedSource anf_reparsed(const MappedSource& expr_src,
                            const peg::Ast& context, int& ctr,
                            std::vector<MappedSource>& hoists) const {
    using namespace peg::udl;
    auto buf = std::make_shared<std::string>("let __anf_e = " +
                                             anchored(expr_src) + "\n");
    auto prog = parse_registered_source("<eff-anf-expr>", buf);
    const peg::Ast* expr = nullptr;
    if (prog) {
      std::function<void(const peg::Ast&)> walk = [&](const peg::Ast& n) {
        if (expr) return;
        if (n.tag == "ASSIGNMENT"_) {
          expr = view_assignment(n).rhs;
          return;
        }
        for (auto& c : n.nodes) walk(*c);
      };
      walk(*prog);
    }
    if (!expr) reject_unsupported_expr(context);
    EffectsLowerer sub = lowerer_over(*buf);
    return sub.anf(*expr, ctr, hoists);
  }

  [[noreturn]] void reject_conditional(const peg::Ast& n) const {
    throw CulebraError(
        "SyntaxError",
        "a `perform` in a short-circuit (`&&` / `||` / `??` / `?\?=`) or "
        "ternary (`? :`) operand is not supported yet — bind it first "
        "(`let x = perform …`).",
        err_pos(n).line, err_pos(n).col);
  }
  [[noreturn]] void reject_past_link(const peg::Ast& n) const {
    throw CulebraError(
        "SyntaxError",
        "a `perform` past the second operand of a chained comparison "
        "(`a < b < c`) is not supported yet — bind it first "
        "(`let x = perform …`).",
        err_pos(n).line, err_pos(n).col);
  }
  [[noreturn]] void reject_complex_callee(const peg::Ast& n) const {
    throw CulebraError(
        "SyntaxError",
        "a `perform` behind a method chain / computed callee is not supported "
        "yet — bind the receiver or the argument first "
        "(`let r = obj.foo(); let a = perform …`).",
        err_pos(n).line, err_pos(n).col);
  }
  [[noreturn]] void reject_unsupported_expr(const peg::Ast& n) const {
    throw CulebraError(
        "SyntaxError",
        "a `perform` in this expression position is not supported yet — bind "
        "it first (`let x = perform …`).",
        err_pos(n).line, err_pos(n).col);
  }
  [[noreturn]] void reject_control_expr(const peg::Ast& n) const {
    throw CulebraError(
        "SyntaxError",
        "a `perform` in a control-flow condition / iterable is not supported "
        "yet — bind it first (`let c = perform …; while c { … }`).",
        err_pos(n).line, err_pos(n).col);
  }

  // Replace, in `node`'s source, each of `operands`' spans with the aligned
  // residual text, keeping every byte in between (operators, delimiters,
  // parentheses) verbatim. Operands are siblings in source order, so editing
  // right-to-left keeps earlier offsets valid.
  MappedSource splice_operands(
      const peg::Ast& node, const std::vector<const peg::Ast*>& operands,
      const std::vector<MappedSource>& residuals) const {
    std::vector<SourceEdit> edits;
    for (size_t i = 0; i < operands.size(); i++)
      edits.push_back(
          {operands[i]->position, operands[i]->length, residuals[i]});
    return rewrite_edits(node, src_, std::move(edits));
  }

  // Normalize an ordered operand list. Every operand left of the rightmost
  // suspension is fully evaluated now — hoisted (if it suspends) then frozen
  // into a temp (unless it is an atom) — so left-to-right order survives the
  // suspension. The rightmost suspending operand is hoisted but its residual
  // may stay in place; operands to its right are emitted verbatim (nothing
  // after them suspends).
  std::vector<MappedSource> anf_operands(
      const std::vector<const peg::Ast*>& operands, int& ctr,
      std::vector<MappedSource>& hoists) const {
    int k = -1;
    for (int i = 0; i < static_cast<int>(operands.size()); i++) {
      if (has_suspension(*operands[i])) k = i;
    }
    std::vector<MappedSource> out(operands.size());
    for (int i = 0; i < static_cast<int>(operands.size()); i++) {
      const peg::Ast& op = *operands[i];
      if (i < k) {
        MappedSource r = has_suspension(op) ? anf(op, ctr, hoists)
                                            : source_of(op);
        if (is_atom(op) && !has_suspension(op)) {
          out[i] = std::move(r);
        } else {
          std::string t = fresh_temp(ctr);
          hoists.push_back("let " + t + " = (" + r + ")");
          out[i] = std::move(t);
        }
      } else if (i == k) {
        out[i] = anf(op, ctr, hoists);
      } else {
        out[i] = source_of(op);
      }
    }
    return out;
  }

  // Positional-argument nodes of a call/perform ARGUMENTS list. Rejects the
  // whole call if it carries a kwarg / `**` splat while also suspending (the
  // thin slice can't reorder those around a hoist).
  std::vector<const peg::Ast*> call_operands(const peg::Ast& args) const {
    using namespace peg::udl;
    std::vector<const peg::Ast*> ops;
    for (auto& c : args.nodes) {
      if (c->tag == "KWARG"_ || c->tag == "KWARG_SPLAT"_ ||
          c->tag == "ARG_SPLAT"_) {
        throw CulebraError(
            "SyntaxError",
            "keyword / splat arguments are not supported alongside a nested "
            "`perform` yet.",
            err_pos(*c).line, err_pos(*c).col);
      }
      ops.push_back(c.get());
    }
    return ops;
  }

  // Expression-mode ANF: append hoist statements to `hoists`, return the
  // suspension-free residual source for `node`. Any perform / effect-fn call,
  // including the outermost, becomes a fresh temp.
  MappedSource anf(const peg::Ast& node, int& ctr,
                   std::vector<MappedSource>& hoists) const {
    using namespace peg::udl;
    if (!has_suspension(node)) return source_of(node);

    if (node.tag == "PERFORM"_ || is_effect_call(node)) {
      // A suspending call in expression position: normalize its args in place
      // (`anf_keep_call`), then hoist the whole call into a fresh temp.
      MappedSource call = anf_keep_call(node, ctr, hoists);
      std::string t = fresh_temp(ctr);
      hoists.push_back("let " + t + " = " + call);
      return t;
    }
    if (is_eager_chain(node.tag)) {
      std::vector<const peg::Ast*> ops;
      for (auto& c : node.nodes)
        if (!is_operator_node(*c)) ops.push_back(c.get());
      // `a < b < c` skips `c`, and all after it, once a link fails.
      if (node.tag == "CONDITION"_ &&
          std::any_of(ops.begin() + 2, ops.end(),
                      [&](const auto* op) { return has_suspension(*op); }))
        reject_past_link(node);
      auto res = anf_operands(ops, ctr, hoists);
      return splice_operands(node, ops, res);
    }
    if (is_unary(node.tag)) {
      std::vector<const peg::Ast*> ops{node.nodes.back().get()};
      auto res = anf_operands(ops, ctr, hoists);
      return splice_operands(node, ops, res);
    }
    if (node.tag == "CALL"_) {
      // Only a plain `name(args)` or `name[index]` is lowerable: the base is a
      // bare identifier (an atom, no freeze). Anything else (a method chain, a
      // call/index on a call) would need receiver freezing — deferred.
      if (node.nodes.size() != 2 || node.nodes[0]->tag != "IDENTIFIER"_) {
        reject_complex_callee(node);
      }
      // The postfix's original_tag names its kind — INDEX/DOT collapse onto
      // their inner expression, so `tag` alone can't tell a subscript from a
      // member (same mechanism the interpreter dispatches on).
      const peg::Ast& post = *node.nodes[1];
      if (post.original_tag == "ARGUMENTS"_) {
        auto ops = call_operands(post);  // plain call: hoist positional args
        auto res = anf_operands(ops, ctr, hoists);
        return splice_operands(node, ops, res);
      }
      if (post.original_tag == "INDEX"_) {
        // `[ EXPR ]` collapses onto EXPR but leaves its span covering the
        // brackets (the AstOptimizer single-child pos/len trap), so
        // slicing/splicing it directly would
        // eat the brackets. Re-parse the bracket-trimmed index as a
        // standalone expression for clean positions, ANF it, and rebuild
        // `base[<residual>]`.
        MappedSource idx_res =
            anf_reparsed(index_source(post), node, ctr, hoists);
        return source_of(*node.nodes[0]) + "[" + idx_res + "]";
      }
      reject_complex_callee(node);  // member (DOT) / computed callee
    }
    if (node.tag == "ARRAY"_) {
      const peg::Ast& seq = *node.nodes[0];
      std::vector<const peg::Ast*> ops;
      for (auto& c : seq.nodes) {
        if (c->tag == "SPREAD_ELEM"_ && has_suspension(*c)) {
          reject_unsupported_expr(*c);
        }
        ops.push_back(c.get());
      }
      auto res = anf_operands(ops, ctr, hoists);
      return splice_operands(node, ops, res);
    }
    if (node.tag == "LOGICAL_AND"_ || node.tag == "LOGICAL_OR"_ ||
        node.tag == "NIL_COALESCE"_ || node.tag == "CONDITIONAL"_) {
      reject_conditional(node);
    }
    reject_unsupported_expr(node);
  }

  // Statement-mode ANF: like `anf`, but a `perform` / effect-fn call already
  // at statement level (a bare call, or a `let x = perform …` RHS) is KEPT
  // there — only its nested arguments are hoisted — so `build_step` still sees
  // the clean statement-level shape it lowers directly.
  MappedSource anf_keep_call(const peg::Ast& call, int& ctr,
                             std::vector<MappedSource>& hoists) const {
    auto ops = call_operands(*call.nodes[1]);
    auto res = anf_operands(ops, ctr, hoists);
    return splice_operands(call, ops, res);
  }

  // True if a statement-level perform/effect-call carries a suspension inside
  // its arguments (so its args need hoisting even though the call stays put).
  bool args_have_suspension(const peg::Ast& call) const {
    return call.nodes.size() > 1 && has_suspension(*call.nodes[1]);
  }

  // Normalize one body statement. Returns nullopt when nothing needed hoisting
  // (the caller emits the statement verbatim); otherwise the returned source is
  // the hoist lines followed by the residual statement.
  std::optional<MappedSource> anf_statement(const peg::Ast* stmt,
                                            int& ctr) const {
    using namespace peg::udl;
    const peg::Ast* s = unwrap_stmt(stmt);
    std::vector<MappedSource> hoists;
    MappedSource residual_stmt;

    // Control-flow statement carrying a suspension: recurse ANF into each
    // block body (hoists stay inside the block so a loop re-evaluates them),
    // leaving the driving condition / iterable untouched (a `perform` there is
    // rejected — its evaluation order across iterations has no hoist).
    if ((s->tag == "IF"_ || s->tag == "WHILE"_ || s->tag == "FOR"_ ||
         s->tag == "LEXICAL_SCOPE"_) &&
        has_suspension(*s)) {
      return anf_control_flow(s, ctr);
    }

    if (s->tag == "RETURN"_) {
      if (s->nodes.empty() || !has_suspension(*s->nodes[0])) return std::nullopt;
      MappedSource r = anf(*s->nodes[0], ctr, hoists);
      residual_stmt = splice_operands(*s, {s->nodes[0].get()}, {r});
    } else if (s->tag == "ASSIGNMENT"_) {
      auto av = view_assignment(*s);
      const peg::Ast* rhs = av.rhs;
      if (!has_suspension(*rhs)) return std::nullopt;
      if (av.op_base == "??") reject_conditional(*s);
      MappedSource r;
      if (rhs->tag == "PERFORM"_ || is_effect_call(*rhs)) {
        if (!args_have_suspension(*rhs)) return std::nullopt;  // already clean
        r = anf_keep_call(*rhs, ctr, hoists);
      } else {
        r = anf(*rhs, ctr, hoists);
      }
      residual_stmt = splice_operands(*s, {rhs}, {r});
    } else {
      // bare expression statement
      if (!has_suspension(*s)) return std::nullopt;
      if (s->tag == "PERFORM"_ || is_effect_call(*s)) {
        if (!args_have_suspension(*s)) return std::nullopt;
        residual_stmt = anf_keep_call(*s, ctr, hoists);
      } else {
        residual_stmt = anf(*s, ctr, hoists);
      }
    }

    MappedSource out;
    auto prov = mk(*s);
    for (auto& h : hoists) {
      out += h;
      out += prov + "\n";
    }
    out += residual_stmt;
    out += prov;
    return out;
  }

  // ANF a control-flow statement's block bodies in place. `ctr` threads through
  // so hoist temps stay unique across nesting levels (a per-block reset would
  // alias `_eff_anf_0` across blocks, and every temp becomes a shared `self.` field).
  std::optional<MappedSource> anf_control_flow(const peg::Ast* s,
                                               int& ctr) const {
    using namespace peg::udl;
    std::vector<const peg::Ast*> blocks;
    if (s->tag == "WHILE"_) {
      if (s->nodes.size() < 2) reject_unsupported_expr(*s);
      auto wv = culebra::view_while(*s);
      // A `perform` in the init clause or condition is not supported (the
      // condition re-runs each iteration; the init would need a one-time
      // hoist). Reject both with a clear error, like the condition rule.
      if (wv.init)
        for (auto& b : wv.init->nodes)
          if (has_suspension(*b)) reject_control_expr(*b);
      if (has_suspension(*wv.cond)) reject_control_expr(*wv.cond);
      blocks.push_back(wv.body);
      if (wv.nobreak) blocks.push_back(wv.nobreak);
    } else if (s->tag == "FOR"_) {
      if (s->nodes.size() < 3) reject_unsupported_expr(*s);
      auto fv = culebra::view_for(*s);
      if (has_suspension(*fv.iter)) reject_control_expr(*fv.iter);
      blocks.push_back(fv.body);
      if (fv.nobreak) blocks.push_back(fv.nobreak);
    } else if (s->tag == "LEXICAL_SCOPE"_) {  // a bare `{ … }`
      blocks.push_back(s->nodes[0].get());
    } else {  // IF: [(INIT_CLAUSE)?, cond, block, …, (else-block)]
      auto iv = culebra::view_if(*s);
      // A `perform` in the init clause is not supported (it would need a
      // one-time hoist); reject it like the condition rule.
      if (iv.init)
        for (auto& b : iv.init->nodes)
          if (has_suspension(*b)) reject_control_expr(*b);
      size_t off = iv.arm_off;
      size_t n = s->nodes.size();
      size_t pairs = (n - off) / 2;
      for (size_t p = 0; p < pairs; p++) {
        if (has_suspension(*s->nodes[off + 2 * p]))
          reject_control_expr(*s->nodes[off + 2 * p]);
        blocks.push_back(s->nodes[off + 2 * p + 1].get());
      }
      if ((n - off) % 2 == 1) blocks.push_back(s->nodes[n - 1].get());
    }
    std::vector<MappedSource> new_blocks;
    for (auto* b : blocks) new_blocks.push_back(anf_block(*b, ctr));
    return splice_operands(*s, blocks, new_blocks);
  }

  // ANF a `{ … }` block: re-parse its inner (for clean positions), ANF the
  // statements, and re-brace. Returns the block verbatim when nothing hoisted.
  MappedSource anf_block(const peg::Ast& block, int& ctr) const {
    auto inner = inner_source(block);
    auto buf = std::make_shared<std::string>(anchored(inner) + "\n");
    auto prog = parse_registered_source("<eff-anf-block>", buf);
    if (!prog) {
      throw CulebraError("InternalError",
                         "effects ANF could not re-parse a block body", 0, 0);
    }
    EffectsLowerer sub = lowerer_over(*buf);
    auto norm = sub.anf_program(*prog, ctr);
    return "{\n" + (norm ? *norm : inner) + "\n}";
  }

  // Whole-body ANF pass. Returns the rewritten body source when any statement
  // needed hoisting, else nullopt (so the proven straight-line path runs
  // unchanged for bodies with no expression-nested performs). `ctr` threads
  // the fresh-temp counter through nested block recursion.
  std::optional<MappedSource> anf_program(const peg::Ast& program,
                                          int& ctr) const {
    auto stmts = body_stmts(program);
    bool changed = false;
    MappedSource out;
    for (auto* st : stmts) {
      if (auto expanded = anf_statement(st, ctr)) {
        changed = true;
        out += *expanded;
      } else {
        out += source_of(*st);
        out += mk(*st);
      }
      if (out.empty() || out.text().back() != '\n') out += "\n";
    }
    return changed ? std::optional<MappedSource>(std::move(out))
                   : std::nullopt;
  }

  // --- CPS: flat-dispatch state machine over control flow ----------------
  //
  // The body lowers to a flat list of states: each basic block is a state,
  // control flow becomes `_eff_next = K` jumps over one `while true` dispatch
  // loop, and the variables of every scope a suspension splits live on the
  // instance (PromotedLocals, so no liveness analysis). The dispatch tests the
  // states in program order, so a jump forward falls through to its target and
  // only a loop's way back starts the tests over.
  // The transition primitives: a `perform` returns SUSPEND (and
  // on resume binds `_eff_rv` to its target), an effect-fn call returns DELEGATE,
  // and the body's tail expression / a `return` assign `self._eff_val`. A
  // statement-level suspension is all the CPS layer sees; expression-nested
  // performs are hoisted to statement level by the ANF pre-pass first, and
  // `for`-in is desugared to `while` upstream.
  struct CpsState {
    std::vector<std::string> states;
    std::vector<CpsLoop> loop_stack;  // innermost last (state_lowering.h)
    // The scopes inside the body's own that the code being compiled is in,
    // innermost last. Whatever takes control out of one leaves it (cps_leave).
    std::vector<size_t> scopes;
    // The states that only leave scopes (cps_leave): one is written where
    // control goes on to it (cps_then), and is a state for what names it.
    std::set<int> leaves, named;
    // The states a suspension resumes at with a value nothing takes, which
    // drop it first.
    std::set<int> dropping;
    // The states that have their code, in the order it was written: the body
    // compiles back to front, so the last of them is the first to run.
    std::vector<int> written;
    std::vector<std::string> defer_bodies;        // reverse source order (LIFO)
    int terminal = -1;                            // state that returns EFF_DONE
    // The statements a braced block collapsed onto: each keeps the block's
    // range, braces and all, so its own source is what lies inside them.
    std::set<const peg::Ast*> braced;
    bool failed = false;
    int fresh() {
      states.emplace_back();
      return static_cast<int>(states.size()) - 1;
    }
    void write(int s, std::string code) {
      states[s] = std::move(code);
      written.push_back(s);
    }
    // Whether `s` comes later in the dispatch than the code being compiled,
    // which a loop's header does not from inside the loop.
    bool is_ahead(int s) const { return !states[s].empty(); }
  };

  // `n` rewritten and anchored, placed only where a statement or a
  // parenthesized expression starts.
  std::string cps_rw(const peg::Ast& n,
                     PromotedLocals& rw) const {
    return anchored(as_written(n, rw));
  }

  // `n` as it was written, its promoted locals moved to their slots: how a
  // body's code enters a state whole. A state is a stretch of `_step`'s loop,
  // where a `return` or a `break` out of `n` would end the step instead of
  // what it was written to leave, so none may be in it.
  MappedSource as_written(const peg::Ast& n, const PromotedLocals& rw,
                          EditSite site = EditSite::Expr,
                          std::vector<SourceEdit> edits = {}) const {
    reject_exit_from(n);
    return rewrite_locals_to_self(n, src_, rw, site, std::move(edits));
  }
  void reject_exit_from(const peg::Ast& n) const {
    const auto* e = first_escaping_loop_ctrl(n);
    if (!e) return;
    throw CulebraError(
        "SyntaxError",
        std::format("a `{}` out of a `try`, a `match` or an expression is not "
                    "supported in an `effect fn` / `handle` body — only an "
                    "`if` or a loop may stand between it and what it leaves.",
                    loop_ctrl_keyword(*e)),
        err_pos(*e).line, err_pos(*e).col);
  }

  // A named fn declared at statement level in an effect body stays a real
  // `fn name(…)` declaration — it may be a generator (`yield`), whose rules
  // the fragment re-parse checks. It is emitted
  // where it was written and then stored in the name's promoted slot, because
  // each state block is a fresh scope and a plain local decl would not survive
  // the next suspension. Its own name is left out of the locals rewrite, so
  // recursion binds to the declaration itself (the multifn uplink) instead of
  // reading back the slot it was just stored in.
  std::string emit_named_fn_decl(const CpsState& st, const peg::Ast& decl,
                                 PromotedLocals& rw) const {
    size_t k = first_non_decorator_index(decl);
    if (k != 0) {
      throw CulebraError(
          "SyntaxError",
          "a decorated named fn is not supported inside an `effect fn` or "
          "`handle` body — define it outside.",
          err_pos(decl).line, err_pos(decl).col);
    }
    // The locals rewrite below is textual over the whole decl, so a class
    // declared anywhere inside would have its methods' bodies rewritten too —
    // reject it symmetrically instead of silently mis-binding.
    if (auto* cd = find_class_decl(decl)) {
      throw CulebraError(
          "SyntaxError",
          "a class declaration inside a named fn of an `effect fn` / `handle` "
          "body is not supported — define the class outside.",
          err_pos(*cd).line, err_pos(*cd).col);
    }
    std::string head(decl.nodes[k]->token);
    // Rewrite only past the name token so the header keeps a plain inner name
    // (the locals rewrite would turn it into `fn <promoted spelling>(`).
    size_t after = decl.nodes[k]->position + decl.nodes[k]->length;
    std::vector<SourceEdit> edits;
    collect_promoted_edits(decl, src_, rw, edits, EditSite::Stmt);
    std::erase_if(edits, [&](const SourceEdit& e) { return e.pos < after; });
    return anchored("fn " + head +
                    splice_source(src_, after, stmt_span(st, decl).second,
                                  std::move(edits))) +
           store_decl_name(decl, rw);
  }

  // A class or enum declared at the body's statement level binds its name as
  // a named fn does: the declaration stands where it was written (its members
  // read the name off their receiver, PromotedLocals::own_name), and its
  // value is stored into the slot after it, which every later reference — in
  // this state or the next — reads.
  std::string emit_type_decl(const CpsState& st, const peg::Ast& s,
                             const peg::Ast& decl, PromotedLocals& rw) const {
    return anchored(stmt_rewritten(st, s, rw)) + store_decl_name(decl, rw);
  }

  // The store of a declaration's value into its name's slot (none when the
  // name has no slot): each state block is a fresh scope.
  std::string store_decl_name(const peg::Ast& decl,
                              const PromotedLocals& rw) const {
    const auto* slot = rw.slot(*decl.nodes[first_non_decorator_index(decl)]);
    if (!slot) return {};
    return "\n      " + slot->place() + " = " + std::string(type_decl_name(decl));
  }

  // Statement-level emission source: a named fn decl is emitted and stored
  // into its slot, as a class or enum is; a named fn buried in
  // otherwise-verbatim control flow would silently keep state-local scope, so
  // reject it; anything else is the rewritten slice.
  std::string stmt_src(const CpsState& st, const peg::Ast& s,
                       PromotedLocals& rw) const {
    using namespace peg::udl;
    auto* u = unwrap_stmt(&s);
    if (u->tag == "MULTIFN_DECL"_) return emit_named_fn_decl(st, *u, rw);
    if (u->tag == "CLASS_DECL"_ || u->tag == "ENUM_DECL"_)
      return emit_type_decl(st, s, *u, rw);
    if (auto* fd = find_nested_fndef(*u)) {
      throw CulebraError(
          "SyntaxError",
          "a named fn inside nested control flow of an `effect fn` / `handle` "
          "body is not supported — define it at the body's statement level.",
          err_pos(*fd).line, err_pos(*fd).col);
    }
    return anchored(stmt_rewritten(st, s, rw));
  }
  // The [begin, end) statement `s` itself is written in (CpsState::braced).
  std::pair<size_t, size_t> stmt_span(const CpsState& st,
                                      const peg::Ast& s) const {
    if (st.braced.contains(&s)) return block_inner_span(s, src_);
    return {s.position, s.position + s.length};
  }
  // Statement `s` with its promoted locals moved to their slots, and `edits`.
  MappedSource stmt_rewritten(const CpsState& st, const peg::Ast& s,
                              PromotedLocals& rw,
                              std::vector<SourceEdit> edits = {}) const {
    if (st.braced.contains(&s)) {
      reject_exit_from(s);
      return rewrite_block_inner(s, src_, rw, std::move(edits));
    }
    return as_written(s, rw, EditSite::Stmt, std::move(edits));
  }
  // Whether `n` spans states: it suspends, or control leaves it by a jump.
  bool spans_states(const peg::Ast& n) const {
    return has_suspension(n) || has_escaping_loop_ctrl(n);
  }
  bool cps_needs_split(const peg::Ast& s) const {
    using namespace peg::udl;
    // A top-level `defer` must register into the defer list (not run verbatim
    // as a state-scope defer, which would fire at the next suspension).
    return spans_states(s) || unwrap_stmt(&s)->tag == "DEFER"_;
  }

  // The number of state `s`, for code that stores it.
  int cps_name(CpsState& st, int s) const {
    st.named.insert(s);
    return s;
  }

  // Going on at state `s`, to end a state or an arm of the `if` that does.
  std::string cps_goto(CpsState& st, int s) const {
    return std::format("_eff_next = {}{}", cps_name(st, s),
                       st.is_ahead(s) ? "" : "; continue");
  }
  std::string cps_branch(CpsState& st, const peg::Ast& cond, int yes, int no,
                         PromotedLocals& rw) const {
    return std::format("      if {} {{ {} }} else {{ {} }}{}\n",
                       cps_rw(cond, rw), cps_goto(st, yes), cps_goto(st, no),
                       mk(cond));
  }

  // `code`, then going on at state `cont`. A state that only leaves scopes is
  // written out here, unless `code` names a box: the state binds it until its
  // end (build_dispatch), past the leave that is to let go of it.
  int cps_then(CpsState& st, std::string code, int cont,
               const PromotedLocals& rw) const {
    if (st.leaves.contains(cont) && rw.box_prologue(code).empty())
      code += st.states[cont];
    else
      code += "      " + cps_goto(st, cont) + "\n";
    int s = st.fresh();
    st.write(s, std::move(code));
    return s;
  }

  // Leave the scopes open beyond the first `keep`, innermost first, and go on
  // at `cont`. A `return` and a throw end the body instead: what they leave is
  // let go of with the instance, or ahead of the body's defers
  // (build_dispatch).
  int cps_leave(CpsState& st, size_t keep, int cont,
                const PromotedLocals& rw) const {
    std::string code;
    for (size_t i = st.scopes.size(); i-- > keep;)
      code += rw.leave(st.scopes[i]);
    if (code.empty()) return cont;
    int s = cps_then(st, std::move(code), cont, rw);
    st.leaves.insert(s);
    return s;
  }

  // A suspension state (+ resume state when the resumed value is bound, is in
  // tail position or is checked). The driver re-enters `_step` at the state
  // stored here, with the value in `_eff_rv`, which that state empties: the
  // instance does not keep it.
  int cps_emit_suspension(CpsState& st, const EffSuspension& su, int cont,
                          bool tail, PromotedLocals& rw) const {
    // `let _ = …` binds nothing: the resumed value is dropped, once it has
    // passed as the `T` of a `let _: T = …`.
    const auto* slot = su.binds ? rw.slot(*su.target) : nullptr;
    const bool typed = !su.type.empty();
    int after = cont;
    if (slot || tail || typed || !su.check.empty()) {
      std::string into;
      if (slot || typed) {
        into = slot ? rw.reference(*su.target) : "let _";
        if (typed) into += ": " + su.type;
        into += " = ";
        if (typed) into = anchored(standing_at(std::move(into), *su.stmt, src_));
      } else if (tail) {
        into = "self._eff_val = ";
      }
      auto b = std::format("      {}{}(self._eff_rv)\n", into, su.check);
      if (tail && (slot || typed))
        b += std::format("      self._eff_val = {}\n",
                         slot ? slot->place() : "self._eff_rv");
      after = cps_then(st, b + "      self._eff_rv = nil\n", cont, rw);
    } else {
      st.dropping.insert(cont);
    }
    cps_name(st, after);
    int susp = st.fresh();
    if (su.kind == EffSuspension::Perform) {
      st.write(susp, std::format(
          "      self._eff_op = \"{}\"\n      self._eff_args = {}{}\n"
          "      self._eff_at = {}\n"
          "      self._eff_state = {}\n      return {}\n",
          su.op, su.args_array, su.prov, su.at, after, EFF_SUSPEND));
    } else {
      st.write(susp, std::format(
          "      self._eff_delegate = ({}){}\n      self._eff_state = {}\n"
          "      return {}\n",
          su.call_src, su.prov, after, EFF_DELEGATE));
    }
    return susp;
  }

  int cps_return(CpsState& st, const peg::Ast* u,
                 PromotedLocals& rw) const {
    const peg::Ast* e = u->nodes.empty() ? nullptr : u->nodes[0].get();
    if (e && has_suspension(*e)) reject_hidden(*u);  // ANF hoists; defensive
    std::string v = e ? cps_rw(*e, rw) : "nil";
    return cps_then(
        st, std::format("      self._eff_val = ({}){}\n", v, e ? mk(*e) : ""),
        st.terminal, rw);
  }

  // A `throw` is a terminal statement: it never yields a value and never falls
  // through, so — unlike `cps_return` — it neither assigns `_eff_val` nor jumps
  // to the terminal state. The grammar guarantees an operand, thrown verbatim;
  // a suspension in it is defensively rejected (ANF hoists it first).
  int cps_throw(CpsState& st, const peg::Ast* u,
                PromotedLocals& rw) const {
    const peg::Ast& e = *u->nodes[0];
    if (has_suspension(e)) reject_hidden(*u);  // ANF hoists; defensive
    int s = st.fresh();
    st.write(s, std::format("      throw ({}){}\n", cps_rw(e, rw), mk(e)));
    return s;
  }

  // A top-level `defer { B }` registers B into the computation's defer list
  // (locals rewritten) and marks a reach flag; the body runs, LIFO, when
  // the effect body completes or throws (see `build_dispatch`), not when this
  // state's `_step` invocation returns at a suspension. `defer` nested in
  // control flow is rejected upstream (block-scope semantics the flat state
  // machine can't express); a `perform` inside the body is rejected too — it
  // would run at completion, outside the CPS engine.
  int cps_defer(CpsState& st, const peg::Ast* u, int cont,
                PromotedLocals& rw) const {
    const peg::Ast& block = *u->nodes[0];
    if (has_suspension(block))
      throw CulebraError(
          "SyntaxError",
          "a `perform` inside a `defer` of an `effect fn` / `handle` body is "
          "not supported — the deferred body runs outside the effect engine.",
          err_pos(*u).line, err_pos(*u).col);
    int k = static_cast<int>(st.defer_bodies.size());
    auto body_src = rewrite_block_inner(block, src_, rw);
    reattach_marker(body_src, block);  // single-line body: keep provenance
    st.defer_bodies.push_back(anchored(body_src));
    return cps_then(
        st, std::format("      self._eff_defer_{} = true\n", k), cont, rw);
  }

  // A verbatim statement in tail (value) position: a bare expression IS the
  // value; an assignment runs, then its single-ident target is read back as the
  // value (matching culebra's block-value semantics — `let x = e` / `x = e`
  // evaluate to `e`); anything else leaves `_eff_val` nil.
  int cps_tail_value(CpsState& st, const peg::Ast* u,
                     PromotedLocals& rw) const {
    using namespace peg::udl;
    std::string body;
    if (u->tag == "MULTIFN_DECL"_ || u->tag == "CLASS_DECL"_ ||
        u->tag == "ENUM_DECL"_ || u->tag == "TRAIT_DECL"_) {
      // A declaration in tail position: emitted (and stored in its slot) as a
      // statement; the value is nil, as a declaration statement's is in plain
      // culebra.
      body = "      " + stmt_src(st, *u, rw) + mk(*u) + "\n" +
             "      self._eff_val = nil\n";
    } else if (u->tag == "ASSIGNMENT"_) {
      body = "      " + stmt_src(st, *u, rw) + mk(*u) + "\n";
      auto av = view_assignment(*u);
      if (av.lvalcnt == 1) {
        const auto& lval = *u->nodes[av.lvaloff];
        if (lval.tag == "IDENTIFIER"_) {
          // A name around the body has no slot: it is read as it is written.
          body += std::format(
              "      self._eff_val = {}\n",
              rw.slot(lval) ? rw.read(lval) : std::string(lval.token));
        }
      }
    } else if (u->tag == "DESTRUCTURE_ASSIGN"_) {
      // A destructure evaluates to its right-hand side. The statement may end
      // in the copies into the slots, so the value is taken on the way in.
      const auto& rhs = *view_destructure(*u).rhs;
      body = "      " +
             anchored(stmt_rewritten(
                 st, *u, rw,
                 {{rhs.position, 0, "(self._eff_val = "},
                  {rhs.position + rhs.length, 0, ")"}})) +
             mk(*u) + "\n";
    } else {
      body = std::format("      self._eff_val = ({}){}\n", stmt_src(st, *u, rw),
                         mk(*u));
    }
    return cps_then(st, std::move(body), st.terminal, rw);
  }

  // Compile a control-flow block's statements. A single-statement block
  // collapses onto its lone statement, whose span then covers the enclosing
  // braces (the AstOptimizer pos/len trap): it is noted, to be written from
  // inside them (stmt_span).
  int cps_block_seq(CpsState& st, const peg::Ast& block, int cont, bool tail,
                    PromotedLocals& rw) const {
    auto stmts = body_stmts(block);
    if (stmts.size() == 1 && stmts[0] == &block &&
        block_inner_span(block, src_).first != block.position)
      st.braced.insert(&block);
    auto scope = rw.scope_of(block);
    if (!scope) return cps_seq(st, stmts, cont, tail, rw);
    return cps_in_scope(st, *scope, cont, rw, [&](int leave) {
      return cps_seq(st, stmts, leave, tail, rw);
    });
  }

  // What `compile` makes of code in a scope of its own: the variables are on
  // the instance from here on, and the code goes on at the state it is given,
  // which leaves the scope for `cont`.
  template <class Compile>
  int cps_in_scope(CpsState& st, size_t scope, int cont, PromotedLocals& rw,
                   Compile compile) const {
    rw.promote(scope);
    st.scopes.push_back(scope);
    int entry = compile(cps_leave(st, st.scopes.size() - 1, cont, rw));
    st.scopes.pop_back();
    return entry;
  }

  // An init clause's (suspension-free) bindings, run once ahead of `cont`:
  // emitted as written (locals rewritten) in a state that jumps to `cont`.
  int cps_init(CpsState& st, const peg::Ast& init, int cont,
               PromotedLocals& rw) const {
    std::vector<const peg::Ast*> init_stmts;
    for (auto& b : init.nodes) {
      if (has_suspension(*b)) reject_control_expr(*b);
      init_stmts.push_back(b.get());
    }
    return cps_seq(st, init_stmts, cont, /*tail=*/false, rw);
  }

  int cps_while(CpsState& st, const peg::Ast* w, int cont,
                PromotedLocals& rw) const {
    if (w->nodes.size() < 2) { st.failed = true; return -1; }
    auto wv = culebra::view_while(*w);
    if (has_suspension(*wv.cond)) reject_control_expr(*wv.cond);
    if (!wv.init) return cps_loop(st, wv, cont, rw);
    // What the init clause binds is in reach of the condition and the body.
    return cps_in_scope(st, *rw.scope_of(*wv.init), cont, rw, [&](int leave) {
      int h = cps_loop(st, wv, leave, rw);
      // It runs its bindings once, then enters the condition state.
      return st.failed ? -1 : cps_init(st, *wv.init, h, rw);
    });
  }

  int cps_loop(CpsState& st, const culebra::WhileView& wv, int cont,
               PromotedLocals& rw) const {
    int h = st.fresh();
    // break exits to `cont` (skipping nobreak); a condition-false exit runs the
    // nobreak block first, so normal_exit is the loop's fall-through state.
    int normal_exit = cont;
    if (wv.nobreak) {
      normal_exit = cps_block_seq(st, *wv.nobreak, cont, /*tail=*/false, rw);
      if (st.failed) return -1;
    }
    st.loop_stack.push_back(
        {h, cont, st.scopes.size(), loop_label_name(wv.label)});
    int body_entry = cps_block_seq(st, *wv.body, h, /*tail=*/false, rw);
    st.loop_stack.pop_back();
    if (st.failed) return -1;
    st.write(h, cps_branch(st, *wv.cond, body_entry, normal_exit, rw));
    return h;
  }

  // if / else-if / else. IF nodes are [(INIT_CLAUSE)?, cond, block, …,
  // elseblock?]. When `tail`, each arm is compiled in value position; a missing
  // else leaves the value nil. An init clause runs its bindings once first.
  int cps_if(CpsState& st, const peg::Ast* ifn, int cont, bool tail,
             PromotedLocals& rw) const {
    auto iv = culebra::view_if(*ifn);
    if (!iv.init) return cps_arms(st, ifn, iv, cont, tail, rw);
    // What the init clause binds is in reach of every test and arm.
    return cps_in_scope(st, *rw.scope_of(*iv.init), cont, rw, [&](int leave) {
      int chain = cps_arms(st, ifn, iv, leave, tail, rw);
      // It runs its bindings once, then enters the if-chain.
      return st.failed ? -1 : cps_init(st, *iv.init, chain, rw);
    });
  }

  int cps_arms(CpsState& st, const peg::Ast* ifn, const culebra::IfView& iv,
               int cont, bool tail, PromotedLocals& rw) const {
    const auto& nodes = ifn->nodes;
    size_t off = iv.arm_off;
    size_t arm_n = nodes.size() - off;
    int else_entry;
    size_t pairs;
    if (arm_n % 2 == 1) {
      else_entry = cps_block_seq(st, *nodes[nodes.size() - 1], cont, tail, rw);
      if (st.failed) return -1;
      pairs = (arm_n - 1) / 2;
    } else {
      else_entry = cont;
      pairs = arm_n / 2;
    }
    int chain = else_entry;
    for (size_t p = pairs; p-- > 0;) {
      const peg::Ast* condn = nodes[off + 2 * p].get();
      if (has_suspension(*condn)) reject_control_expr(*condn);
      int block_entry =
          cps_block_seq(st, *nodes[off + 2 * p + 1], cont, tail, rw);
      if (st.failed) return -1;
      int s = st.fresh();
      st.write(s, cps_branch(st, *condn, block_entry, chain, rw));
      chain = s;
    }
    return chain;
  }

  int cps_stmt(CpsState& st, const peg::Ast* s, int cont, bool tail,
               PromotedLocals& rw) const {
    using namespace peg::udl;
    auto* u = unwrap_stmt(s);
    if (u->tag == "IF"_) return cps_if(st, u, cont, tail, rw);
    if (u->tag == "WHILE"_) return cps_while(st, u, cont, rw);
    if (u->tag == "RETURN"_) return cps_return(st, u, rw);
    if (u->tag == "THROW"_) return cps_throw(st, u, rw);
    if (u->tag == "DEFER"_) return cps_defer(st, u, cont, rw);
    if (u->tag == "BREAK"_ || u->tag == "CONTINUE"_) {
      const CpsLoop* target = culebra::target_loop(st.loop_stack, *u);
      if (!target) { st.failed = true; return -1; }
      return cps_leave(st, target->scopes,
                       u->tag == "BREAK"_ ? target->exit : target->header, rw);
    }
    if (u->tag == "LEXICAL_SCOPE"_)
      return cps_block_seq(st, *u->nodes[0], cont, tail, rw);
    if (u->tag == "STATEMENTS"_) return cps_block_seq(st, *u, cont, tail, rw);
    // Leaf statement: a statement-level suspension (post-ANF) or a rejected
    // hidden one.
    EffStmtClass c = classify(u, rw);
    if (c.kind == EffStmtClass::Suspend)
      return cps_emit_suspension(st, c.susp, cont, tail, rw);
    reject_exit_from(*u);
    st.failed = true;  // FOR (must be desugared) / anything unexpected
    return -1;
  }

  // The tail statement of a value-producing sequence. Loops and bare blocks
  // carry no value (nil, as in culebra); an `if` recurses per arm; a suspension's resumed value becomes the value; a
  // plain statement is compiled by `cps_tail_value`.
  int cps_tail_stmt(CpsState& st, const peg::Ast* s, int cont,
                    PromotedLocals& rw) const {
    using namespace peg::udl;
    auto* u = unwrap_stmt(s);
    if (u->tag == "IF"_) return cps_if(st, u, cont, /*tail=*/true, rw);
    if (u->tag == "WHILE"_ || u->tag == "RETURN"_ || u->tag == "THROW"_ ||
        u->tag == "DEFER"_ || u->tag == "BREAK"_ || u->tag == "CONTINUE"_ ||
        u->tag == "LEXICAL_SCOPE"_)
      return cps_stmt(st, s, cont, /*tail=*/false, rw);
    if (u->tag == "FOR"_) {
      // A `for` that spans states is desugared to `while` upstream; any other
      // just runs verbatim. Either way a loop yields no value (nil, as in
      // culebra), so tail position adds nothing.
      if (cps_needs_split(*u)) return cps_stmt(st, s, cont, /*tail=*/false, rw);
      return cps_then(st, "      " + stmt_src(st, *u, rw) + mk(*u) + "\n",
                      cont, rw);
    }
    if (u->tag == "STATEMENTS"_) return cps_stmt(st, u, cont, /*tail=*/true, rw);
    if (has_suspension(*u)) {
      EffStmtClass c = classify(u, rw);
      if (c.kind == EffStmtClass::Suspend)
        return cps_emit_suspension(st, c.susp, cont, /*tail=*/true, rw);
      reject_hidden(*u);
    }
    return cps_tail_value(st, u, rw);
  }

  // Linearize a sequence with no value semantics (interior of a body / loop):
  // maximal runs of split-free statements collapse into one state.
  int cps_interior(CpsState& st, const std::vector<const peg::Ast*>& stmts,
                   int cont, PromotedLocals& rw) const {
    int k = cont;
    std::string pending;
    auto flush = [&]() {
      if (pending.empty()) return;
      k = cps_then(st, std::exchange(pending, {}), k, rw);
    };
    for (size_t idx = stmts.size(); idx-- > 0;) {
      const peg::Ast* s = stmts[idx];
      if (!cps_needs_split(*s)) {
        pending = "      " + stmt_src(st, *s, rw) + mk(*s) + "\n" + pending;
      } else {
        flush();
        k = cps_stmt(st, s, k, /*tail=*/false, rw);
        if (st.failed) return -1;
      }
    }
    flush();
    return k;
  }

  // Compile a statement sequence; when `tail`, its final statement is in value
  // position (assigns `self._eff_val`).
  int cps_seq(CpsState& st, const std::vector<const peg::Ast*>& stmts, int cont,
              bool tail, PromotedLocals& rw) const {
    if (tail && !stmts.empty()) {
      std::vector<const peg::Ast*> rest(stmts.begin(), stmts.end() - 1);
      int tail_entry = cps_tail_stmt(st, stmts.back(), cont, rw);
      if (st.failed) return -1;
      return cps_interior(st, rest, tail_entry, rw);
    }
    return cps_interior(st, stmts, cont, rw);
  }

  struct DispatchOut {
    std::string step;           // `_step` body (dispatch, defer-wrapped if any)
    std::string finalize_body;  // `_eff_finalize` body (empty when no defers)
    int entry;                  // initial state index
    int n_defers;               // number of registered `defer` bodies
  };

  // Lower a body into the `_step` dispatch source and its entry state index.
  // `rewrite` = params + body locals, moved onto the instance so they persist
  // across states (the ones a closure reads through their box). Throws
  // SyntaxError for a construct the CPS engine can't lower. A `handle`'s body
  // is a block: its variables go as it ends, ahead of the `return` clause.
  DispatchOut build_dispatch(const peg::Ast& body, PromotedLocals& rewrite,
                             bool of_handle) const {
    reject_nested_defers(body);
    CpsState st;
    st.terminal = st.fresh();
    st.write(st.terminal, std::format("      return {}\n", EFF_DONE));
    int entry = cps_seq(st, body_stmts(body), st.terminal, /*tail=*/true,
                        rewrite);
    if (st.failed || entry < 0) {
      throw CulebraError(
          "SyntaxError",
          "unsupported control flow in an effect body (a `perform` reachable "
          "through a construct the effects transform can't lower).",
          err_pos(body).line, err_pos(body).col);
    }
    cps_name(st, entry);
    int n_defers = static_cast<int>(st.defer_bodies.size());

    // `_eff_finalize()` runs the registered defers LIFO, exactly once. It fires
    // at the body's normal completion (terminal state) and on a throw unwinding
    // out of it (the `_step` dispatch is wrapped in try/catch), and the driver
    // calls it on the abort path — when a handler abandons the suspended
    // computation without resuming — so cleanup runs there too. `defer_bodies`
    // is in reverse source order (statements compile back-to-front), so forward
    // iteration IS the LIFO order; each defer is gated on its reach flag and the
    // whole run on `_eff_finalized` (exactly-once across all three paths).
    // Whatever scope the body ended in is left first, as a frame unwinds.
    std::string finalize_body;
    if (n_defers > 0) {
      finalize_body = "      if !self._eff_finalized {\n"
                      "        self._eff_finalized = true\n" +
                      rewrite.leave_inner();
      for (int k = 0; k < n_defers; k++)
        finalize_body += std::format(
            "        if self._eff_defer_{} {{\n{}\n        }}\n", k,
            st.defer_bodies[k]);
      finalize_body += "      }\n";
    }
    std::string& done = st.states[st.terminal];
    if (of_handle) done.insert(0, rewrite.leave(rewrite.body_scope()));
    if (n_defers > 0) done.insert(0, "      self._eff_finalize()\n");

    // Each state binds the boxes it names on entry, not `_step` once: a scope
    // left swaps its boxes (PromotedLocals::leave), and a closure made in
    // a state keeps the box of the pass that made it.
    std::string dispatch = "      mut _eff_next = self._eff_state\n"
                           "      while true {\n";
    for (auto it = st.written.rbegin(); it != st.written.rend(); ++it) {
      int i = *it;
      if (st.leaves.contains(i) && !st.named.contains(i)) continue;
      dispatch += std::format(
          "        if _eff_next == {} {{\n{}{}{}        }}\n", i,
          st.dropping.contains(i) ? "      self._eff_rv = nil\n" : "",
          rewrite.box_prologue(st.states[i]), st.states[i]);
    }
    dispatch += "      }\n";

    if (n_defers > 0) {
      // A suspension leaves `_step` via `return` (not caught); only a real
      // throw hits the catch, runs the pending defers, and re-raises the same
      // error value (kind/message/position preserved — verified symmetric).
      dispatch = "      try {\n" + dispatch +
                 "      } catch _eff_ex {\n        self._eff_finalize()\n"
                 "        throw _eff_ex\n      }\n";
    }
    return {dispatch, finalize_body, entry, n_defers};
  }

  // A `defer` must sit at the effect body's top statement level: block-scope
  // semantics inside if / while / for can't be expressed by the flat state
  // machine (the flat defer list runs at body exit, not the inner block's).
  // Reject a nested one. Stops at fn / HANDLE boundaries — those open their
  // own scope and are validated on their own.
  void reject_nested_defers(const peg::Ast& body) const {
    using namespace peg::udl;
    for (auto* s : body_stmts(body)) {
      auto* u = unwrap_stmt(s);
      if (u->tag == "DEFER"_) continue;  // top level: allowed
      if (auto* d = find_nested_defer(*u))
        throw CulebraError(
            "SyntaxError",
            "a `defer` nested in control flow of an `effect fn` / `handle` "
            "body is not supported — place it at the body's top level.",
            err_pos(*d).line, err_pos(*d).col);
    }
  }
  const peg::Ast* find_nested_defer(const peg::Ast& n) const {
    using namespace peg::udl;
    if (n.tag == "DEFER"_) return &n;
    if (ends_effect_body(n)) return nullptr;
    for (auto& c : n.nodes)
      if (auto* d = find_nested_defer(*c)) return d;
    return nullptr;
  }

  // Control leaves a handle's body only through its value: a `return`, or a
  // `break`/`continue` to a loop around the handle, would end only the handle.
  void reject_escape_from_handle_body(const peg::Ast& body) const {
    using namespace peg::udl;
    const auto* e = first_escaping_loop_ctrl(body);
    if (!e) return;
    std::string msg =
        e->tag == "RETURN"_
            ? "`return` cannot appear in a `handle` body: it would end only "
              "the handle, not the function around it; give the value as the "
              "body's last expression."
            : std::format("`{}` cannot leave a `handle` body: it would end "
                          "only the handle, not the loop around it.",
                          loop_ctrl_keyword(*e));
    throw CulebraError("SyntaxError", msg, err_pos(*e).line, err_pos(*e).col);
  }

  // A handler clause becomes a function of its own, which a `yield` in it
  // would make a generator handing the `handle` an iterator. The clause is
  // not a place to yield from, whatever generator the `handle` sits in.
  void reject_yield_in_clause(const peg::Ast& clause_body) const {
    if (auto* y = find_yield_in_fn_body(clause_body)) {
      throw CulebraError(
          "SyntaxError",
          "`yield` cannot appear directly in a `handle` clause — wrap it in "
          "a generator fn defined in (or outside) the clause.",
          err_pos(*y).line, err_pos(*y).col);
    }
  }

  // --- for-in desugar (to `while` + iterator) ----------------------------
  // The CPS engine works over `while`, so a `for x in e { … }` that spans
  // states is rewritten to `while let _it = __for_iter(e); _it.has_next() {
  // let x = _it.next(); … }`; any other runs as written, one inside a loop that
  // does too included. A fork knows the iterator by the name of its slot
  // (bindings.h, _ns_global_eff_copy). Only a single loop variable is
  // supported; a destructuring `for k, v in …` that spans states is rejected.
  // Stops at fn / HANDLE boundaries so a nested handle's own for-ins aren't
  // reattributed.
  std::vector<const peg::Ast*> collect_outermost_split_fors(
      const peg::Ast& body) const {
    using namespace peg::udl;
    std::vector<const peg::Ast*> out;
    std::function<void(const peg::Ast&)> walk = [&](const peg::Ast& n) {
      if (ends_effect_body(n) || !spans_states(n)) return;
      if (n.tag == "FOR"_) { out.push_back(&n); return; }
      for (auto& c : n.nodes) walk(*c);
    };
    walk(body);
    return out;
  }
  std::optional<MappedSource> rewrite_split_fors(
      const peg::Ast& body) const {
    using namespace peg::udl;
    auto fors = collect_outermost_split_fors(body);
    if (fors.empty()) return std::nullopt;
    std::vector<SourceEdit> edits;
    for (auto it = fors.rbegin(); it != fors.rend(); ++it) {
      auto* f = *it;
      if (f->nodes.size() < 3) continue;
      auto fv = culebra::view_for(*f);
      const auto& var_node = *fv.binding;
      const auto& expr_node = *fv.iter;
      const auto& blk_node = *fv.body;
      if (var_node.tag != "IDENTIFIER"_) {
        throw CulebraError(
            "SyntaxError",
            "a destructuring `for k, v in …` that holds a `perform`, or a "
            "`return`, `break` or `continue` out of it, is not supported in an "
            "`effect fn` / `handle` body yet — iterate a single value.",
            err_pos(*f).line, err_pos(*f).col);
      }
      if (has_suspension(expr_node)) reject_control_expr(expr_node);
      auto iter_var = std::format("_eff_it_{}", f->position);
      auto prov = mk(*f);
      auto body_text = inner_source(blk_node);
      reattach_marker(body_text, *f);
      // Preserve a trailing `nobreak { … }` (a FOR child inside its span that
      // the whole-node replacement would otherwise drop): re-attach it to the
      // desugared while verbatim.
      MappedSource nobreak_suffix;
      if (const peg::Ast* nc = culebra::nobreak_clause_of(*f)) {
        nobreak_suffix = " " + source_of(*nc);
      }
      MappedSource replacement =
          std::format("{}while let {} = ", loop_label_prefix(fv.label),
                      iter_var) +
          standing_at("__for_iter(", expr_node, src_) + source_of(expr_node) +
          std::format(");{1}\n"
                      "  {0}.has_next() {{{1}\n"
                      "  let {2} = {0}.next(){1}\n"
                      "  ",
                      iter_var, prov, std::string(var_node.token)) +
          body_text + "\n}" + nobreak_suffix;
      auto begin = written_at(*f, src_);
      edits.push_back({begin, written_end(*f) - begin, std::move(replacement)});
    }
    return rewrite_edits(body, src_, std::move(edits));
  }

  // True when the handle reads the instance it sits in, the receiver of the
  // method it is written in. Each of the body's own `self`
  // references (for_each_self_ref) is one. The AST is walked, not the text,
  // so `self` in a string or a comment is none, and an interpolation's
  // `"{self.x}"` is one.
  static bool captures_outer(const peg::Ast& node) {
    return for_each_self_ref(node, [](const peg::Ast&, bool) { return true; });
  }
  // Each of those references under `node` replaced by `to`, how the lowered
  // code reaches that instance (a shorthand `{self}` keeps its key): a
  // nested handle's own computation through the outer instance passed to its
  // ctor (`self._eff_outer`), and a handler clause, a closure inside the
  // `<self>` IIFE, through that plain local, not lexical `self` (both
  // backends; `<self>` is unique per handle so nested handles' IIFE params
  // don't shadow one another). A second pass over `self._eff_outer.x`
  // lengthens the chain (`self._eff_outer._eff_outer.x`), which is exactly
  // the walk a doubly-nested capture needs. The token is replaced, not
  // appended to, so a line marker inserted after a `self` that ends a line
  // stays after the code.
  static std::vector<SourceEdit> redirect_self(const peg::Ast& node,
                                               const std::string& src,
                                               const std::string& to) {
    std::vector<SourceEdit> out;
    for_each_self_ref(node, [&](const peg::Ast& s, bool shorthand) {
      // `@name` is the byte `@` and the DOT that follows, so `to` takes its
      // place with the `.` it lacks; its token is not a view of `src`.
      if (s.original_name == "AT_SELF") {
        out.push_back({written_at(s, src), 1, to + "."});
        return false;
      }
      auto at = source_offset(s, src);
      out.push_back({at, 4, shorthand ? "self: " + to : to});
      return false;
    });
    return out;
  }

  // Build the whole computation class source (ctor + _step), after its box
  // class when the body boxes a variable, for a body node.
  // `param_names` are the enclosing fn's params (empty for a handle body).
  // Two source pre-passes run first over the
  // re-parsed body: `for`-in desugar (to a fixpoint for nested loops), then
  // A-normalization (hoisting expression-nested performs to statement level),
  // so the CPS builder only ever sees statement-level suspensions over
  // if/while. Each pre-pass re-parses into a clean buffer whose slices resolve.
  // `capture_outer` redirects enclosing-instance reads (`self.x`) through the
  // `_eff_outer` ctor param — set when a handle reads the receiver around it.
  // `around` are the names visible around the body.
  std::string build_computation_class(
      const std::string& class_name, const peg::Ast& body_node,
      const std::vector<std::string_view>& param_names,
      const std::vector<std::string>& around,
      bool capture_outer = false,
      const std::vector<std::string_view>& mut_params = {}) const {
    // A bare yield would make the effect body itself a generator, which it is
    // not — reject it symmetrically up front. Yields inside a nested function
    // are fine: the fragment re-parse checks them as generators.
    if (auto* y = find_yield_in_fn_body(body_node)) {
      throw CulebraError(
          "SyntaxError",
          "`yield` cannot appear directly in an `effect fn` or `handle` body "
          "— wrap it in a generator fn defined in (or outside) the body.",
          err_pos(*y).line, err_pos(*y).col);
    }
    // Parse the brace-stripped inner source so a single-statement BLOCK's
    // pos/len doesn't span the enclosing braces (the AstOptimizer trap);
    // uniform for single/multi-statement bodies.
    auto [begin, end] = block_inner_span(body_node, src_);
    std::vector<SourceEdit> edits;
    if (src_is_original_) edits = line_marker_edits(src_, begin, end);
    if (capture_outer) {
      auto redirect = redirect_self(body_node, src_, "self._eff_outer");
      edits.insert(edits.end(), redirect.begin(), redirect.end());
    }
    // The trailing newline ends a line marker comment the body may end in.
    std::shared_ptr<std::string> src = std::make_shared<std::string>(
        anchored(inner_source(body_node, std::move(edits))) + '\n');
    std::shared_ptr<peg::Ast> prog = parse_registered_source("<eff-body>", src);
    if (!prog) {
      throw CulebraError("InternalError",
                         "effects transform could not re-parse a body", 0, 0);
    }

    // for-in desugar to a fixpoint (a nested for-in surfaces as outermost on
    // the next pass).
    while (true) {
      EffectsLowerer fl = lowerer_over(*src);
      auto desugared = fl.rewrite_split_fors(*prog);
      if (!desugared) break;
      src = std::make_shared<std::string>(anchored(*desugared));
      prog = parse_registered_source("<eff-for>", src);
      if (!prog) {
        throw CulebraError(
            "InternalError", "effects for-in desugar produced unparseable "
            "source", 0, 0);
      }
    }

    // A-normalization.
    EffectsLowerer anf_pass = lowerer_over(*src);
    int ctr = 0;
    if (auto normalized = anf_pass.anf_program(*prog, ctr)) {
      auto src2 = std::make_shared<std::string>(anchored(*normalized));
      auto prog2 = parse_registered_source("<eff-anf>", src2);
      if (!prog2) {
        throw CulebraError(
            "InternalError",
            "effects A-normalization produced unparseable source", 0, 0);
      }
      return sub_lowerer(*src2).build_class_from_program(
          class_name, *prog2, param_names, around, mut_params);
    }
    return sub_lowerer(*src).build_class_from_program(
        class_name, *prog, param_names, around, mut_params);
  }

  // The named fn decls of the body (statement level or nested control flow),
  // stopping at fn / member / HANDLE boundaries: each is a local like any other (see
  // `emit_named_fn_decl`), so calls to it from elsewhere in the body read the
  // slot. A second clause of the same name would silently overwrite it (a
  // single value can't hold a multimethod), so it is rejected symmetrically.
  void reject_named_fn_clauses(const peg::Ast& body) const {
    using namespace peg::udl;
    std::set<std::string> out;
    std::function<void(const peg::Ast&)> walk = [&](const peg::Ast& n) {
      if (n.tag == "MULTIFN_DECL"_) {
        // Record the name, but don't descend: fns nested inside it are its own.
        auto name = std::string(n.nodes[first_non_decorator_index(n)]->token);
        if (!out.insert(name).second) {
          throw CulebraError(
              "SyntaxError",
              std::format("multiple clauses of fn `{}` are not supported "
                          "inside an `effect fn` / `handle` body — define the "
                          "multimethod outside.",
                          name),
              err_pos(n).line, err_pos(n).col);
        }
        return;
      }
      if (ends_effect_body(n)) return;
      for (auto& c : n.nodes) walk(*c);
    };
    walk(body);
  }

  std::string build_class_from_program(
      const std::string& class_name, const peg::Ast& program,
      const std::vector<std::string_view>& param_names,
      const std::vector<std::string>& around,
      const std::vector<std::string_view>& mut_params) const {
    reject_named_fn_clauses(program);
    PromotedLocals rewrite(program, param_names, around, mut_params,
                           class_name + "_box");

    auto disp = build_dispatch(
        program, rewrite, class_name.starts_with(culebra::kEffectBodyClassPrefix));

    std::string ctor_params, ctor_call_args;
    std::string ctor_inits = std::format(
        "      self._eff_state = {}\n"
        "      self._eff_val = nil\n"
        "      self._eff_op = nil\n"
        "      self._eff_args = nil\n"
        "      self._eff_at = nil\n"
        "      self._eff_delegate = nil\n"
        "      self._eff_rv = nil\n",
        disp.entry);
    if (disp.n_defers > 0) {
      ctor_inits += "      self._eff_finalized = false\n";
      for (int k = 0; k < disp.n_defers; k++)
        ctor_inits += std::format("      self._eff_defer_{} = false\n", k);
    }
    rewrite.emit_ctor(param_names, ctor_params, ctor_call_args, ctor_inits);

    // _eff_finalize() binds the boxes its defers name (_step's states bind
    // their own).
    auto finalize_body =
        rewrite.box_prologue(disp.finalize_body) + disp.finalize_body;

    // The two methods user code runs in are the frames of the function it was
    // written in (parser.h's lowered-frame marker): `fn` there is that
    // function's. An empty finalizer holds none.
    std::string step_body = "      __lowered_frame()\n" + disp.step;
    if (!disp.finalize_body.empty())
      finalize_body = "      __lowered_frame()\n" + finalize_body;

    // Every computation exposes `_eff_finalize()` so the driver can call it
    // uniformly on the abort path; it is empty when the body has no defers.
    // `_eff_box_class()` is the class of its boxes, for the driver's `_fork`.
    return rewrite.box_class_decl() + std::format(
        "  @__lowered_storage\n"
        "  class {0} {{\n"
        "    new({1}) {{\n{2}    }}\n"
        "    _step() {{\n{3}    }}\n"
        "    _eff_finalize() {{\n{4}    }}\n"
        "    _eff_box_class() {{ {5} }}\n"
        "  }}\n",
        class_name, ctor_params, ctor_inits, step_body,
        finalize_body, rewrite.box_class());
  }

  // Each entry binds by the parameter list as written, as a plain fn does,
  // and hands on the names it bound as plain positionals. Every function here
  // that a type of the declaration's stands in has its Generic parameters.
  std::shared_ptr<peg::Ast> lower_effect_fn_decl(std::shared_ptr<peg::Ast> ast) {
    using namespace peg::udl;
    std::string name = effect_fn_name(*ast);
    lowered_ops_->insert(name);
    std::string generics(ast->nodes[0]->token.substr(name.size()));
    const auto& params_ast = *ast->nodes[1];
    auto params = generics + anchored(source_of(params_ast));
    auto param_names = collect_bound_param_names(params_ast);
    std::string names;
    for (size_t j = 0; j < param_names.size(); j++)
      names += std::format("{}{}", j ? ", " : "", param_names[j]);
    const peg::Ast* ret_ast = effect_fn_return_type(*ast);
    std::string ret = ret_ast ? " " + anchored(source_of(*ret_ast)) : "";
    // resume_check's target; an identity for a declaration without `-> T`.
    std::string ret_check =
        decls_.typed.contains(name)
            ? std::format("fn __eff_ret_{}{}(v){} {{ v }}\n", name, generics, ret)
            : "";

    if (!effect_fn_has_body(*ast)) {
      // An operation: `op` refuses a direct call (at the declaration, where
      // the stub's own text has no column), and `__eff_args_op` binds what a
      // `perform` passes, refusing what `op` would (perform_parts).
      auto synth = std::make_shared<std::string>(std::format(
          "fn __eff_decls__() {{\n"
          "fn {0}{1} {{ __raise_at(\"EffectError\", \"effect "
          "operation '{0}' must be invoked via `perform`\", {2}) }}\n"
          "fn __eff_args_{0}{1} {{\n__lowered_frame('{0}')\n[{3}]\n}}\n"
          "{4}}}\n",
          name, params, err_at(*ast), names, ret_check));
      return reparse_stmts(synth, err_line(*ast), names_.visible());
    }

    auto around = names_.visible();
    const auto& body = *ast->nodes.back();

    // Same rule as a generator body, for the same reason: an effect fn is a
    // named declaration (it cannot be a class member), so no receiver survives
    // the lowering and `self` could only name the computation object. A handle
    // body is deliberately NOT covered — spliced where it was written, it keeps
    // an enclosing method's receiver, and `handle { self.v + perform … }`
    // inside a method is ordinary code. (A handle written INSIDE an effect fn
    // body IS covered, by this walk: no receiver survives there either.)
    reject_self_in_body(body, src_, "an effect fn body");

    // Named from the prefix; both backends recognize the state class by the
    // mark build_computation_class writes (culebra::is_lowered_state_class).
    auto class_name =
        culebra::effect_computation_class_name(name, ast->line, ast->column);
    std::string cls;
    {
      InEffectFn in(*this, name);
      cls = build_computation_class(class_name, body, param_names,
                                    around, /*capture_outer=*/false,
                                    collect_mut_param_names(params_ast));
    }

    // `__eff_make_f` builds the un-driven computation from bound arguments.
    // Two entries bind them: `__eff_comp_f`, which DELEGATE sites compiled
    // into other computation bodies call (static routing — no dynamic
    // in-a-`_step` flag), and `f`, which drives one at its own call site. The
    // caller's native frame is the continuation there (tail/abort dispatch; a
    // full-control clause raises), which is what lets ordinary code call an
    // effect fn — including through first-class uses like `.map(f)`. Each
    // frame's `fn` is the effect fn (parser.h's lowered-frame marker), and `f`
    // returns through `T`'s check, as a plain fn does.
    auto synth = std::make_shared<std::string>(std::format(
        "fn __eff_decls__() {{\n"
        "fn __eff_make_{0}{8}({4}) {{\n__lowered_frame('{0}')\n{2}  {3}.new({4})\n}}\n"
        "fn __eff_comp_{0}{1} {{\n__lowered_frame('{0}')\n__eff_make_{0}({4})\n}}\n"
        "fn {0}{1}{5} {{ {7}(__eff_make_{0}({4})) }}\n"
        "{6}}}\n",
        name, params, cls, class_name, names, ret, ret_check,
        driver_call("run_comp", *ast), generics));
    return reparse_stmts(synth, err_line(*ast), around);
  }

  // Classify a handler clause body against its `resume` parameter: "t" =
  // tail-resumptive (a lone `resume(…)` call as the body's final statement),
  // "a" = abort (the name never appears), "f" = full-control (anything else).
  // Deliberately biased toward "f": a wrong "f" only refuses direct dispatch
  // with a clear EffectError, while a wrong "t"/"a" would be silently wrong
  // semantics. Any other appearance of the name (alias, argument, capture,
  // rebinding, a call in non-tail position or under a loop/if) lands on "f"
  // because the single use is then not the final statement's callee. An
  // early `return` before the tail resume also lands on "f": that path is a
  // dynamic abort, which direct dispatch cannot honor.
  static const char* classify_clause(const peg::Ast& body,
                                     std::string_view resume_name) {
    using namespace peg::udl;
    std::vector<const peg::Ast*> uses;
    bool early_ret = false;
    std::function<void(const peg::Ast&, bool)> walk = [&](const peg::Ast& n,
                                                          bool in_fn) {
      if (n.tag == "IDENTIFIER"_ && n.token == resume_name) uses.push_back(&n);
      if (n.tag == "RETURN"_ && !in_fn) early_ret = true;
      for (auto& c : n.nodes) walk(*c, in_fn || opens_own_body(*c));
    };
    walk(body, false);
    if (uses.empty()) return "a";
    if (uses.size() != 1 || early_ret) return "f";
    const peg::Ast* b = &body;
    while (b->tag == "BLOCK"_ && b->nodes.size() == 1) b = b->nodes[0].get();
    auto stmts = body_stmts(*b);
    if (stmts.empty()) return "f";
    const auto* last = unwrap_stmt(stmts.back());
    return (last->tag == "CALL"_ && last->nodes.size() == 2 &&
            last->nodes[0].get() == uses[0])
               ? "t"
               : "f";
  }

  // A handler clause's statements, anchored, reading the instance the handle
  // sits in through `self_name` (redirect_self).
  std::string clause_source(const peg::Ast& block, bool captures,
                            const std::string& self_name) const {
    using namespace peg::udl;
    // An empty clause is nil, as an empty fn is (else the lets written
    // ahead of it would be its value).
    if (block.tag == "STATEMENTS"_ && block.nodes.empty()) return "nil";
    std::vector<SourceEdit> edits;
    if (captures) edits = redirect_self(block, src_, self_name);
    auto out = inner_source(block, std::move(edits));
    reattach_marker(out, block);
    return anchored(out);
  }

  // The statement that binds `value` to the clause parameter `param`, by what
  // the parameter says: its `mut`, its type, or the pattern it is.
  std::string clause_binding(const peg::Ast& param,
                             const std::string& value) const {
    auto pv = view_parameter(param);
    auto target = standing_at(pv.is_mut ? "mut " : "let ", param, src_);
    if (pv.pattern)
      target += source_of(param);
    else
      target += std::string(pv.name);
    if (!pv.type_annotation.empty())
      target += std::format(": {}", pv.type_annotation);
    return std::format("      {} = {}\n", anchored(target), value);
  }

  // `handle { BODY } with op1(params) { H1 } … with return(v) { R }` ->
  //   __Eff.handle(
  //     (fn() { class _EffBody…; _EffBody….new() })(),
  //     { op1: fn(_eh_args…, _eh_resume…) { <bind op-args>; let <resume> =
  //             _eh_resume…; H1 }, op2: … },
  //     fn(_eh_val…) { let v = _eh_val…; R })  // the return-clause map, or nil
  // Each op `with` clause becomes one entry of the handler frame; `_find` (in
  // effects.cul) looks an operation up in the dynamically-scoped frame stack.
  // The optional `with return` clause maps the normal-completion value. Every
  // name the lowering synthesizes for a handle carries the handle's position
  // in the user's source (`…` above), so a handle written inside another's
  // clause declares its own rather than shadowing the enclosing one's.
  std::shared_ptr<peg::Ast> lower_handle(std::shared_ptr<peg::Ast> ast) {
    using namespace peg::udl;
    const auto& body = *ast->nodes[0];
    auto around = names_.visible();

    // A `handle` whose body / clauses read the instance it sits in (a `self.`
    // access) is lowered to reach it through that instance: the body
    // class takes it as an `_eff_outer` ctor arg, the handler closures capture
    // it as a plain `_eff_self` local, so nothing leans on lexical `self`
    // capture. Only the receiver of the method the handle is written in is
    // reached so: a variable of the body itself is boxed (PromotedLocals), and
    // both the handler closures and the body class capture its box lexically.
    bool captures = captures_outer(*ast);
    // Named for the handle's place in the user's source, not in the fragment
    // it was re-parsed from: a fragment can put a nested handle exactly where
    // the enclosing one sat in its own.
    auto at = err_pos(*ast);
    auto named = [&](std::string_view stem) {
      return std::format("{}{}_{}", stem, at.line, at.col);
    };
    auto self_name = named("_eff_self_");
    auto class_name = named(culebra::kEffectBodyClassPrefix);
    auto args_name = named("_eh_args_");
    auto resume_param = named("_eh_resume_");
    auto val_name = named("_eh_val_");
    std::vector<std::string_view> body_params;
    if (captures) body_params.push_back("_eff_outer");
    reject_escape_from_handle_body(body);
    std::string cls =
        build_computation_class(class_name, body, body_params, around,
                                captures);

    // Build the handler frame `{ op: adapter, … }` over every op `with` clause,
    // plus an optional `with return(v) { … }` that maps the normal-completion
    // value. An adapter binds the operation's args from its args list, then names
    // the last parameter as the one-shot resume continuation.
    std::string frame = "{";
    std::string return_fn = "nil";  // the return-clause adapter, or nil
    std::set<std::string> seen;
    bool first_op = true;
    for (size_t c = 1; c < ast->nodes.size(); c++) {
      const auto& clause = *ast->nodes[c];

      if (clause.tag == "RETURN_CLAUSE"_) {  // [PARAMETERS, BLOCK]
        if (return_fn != "nil") {
          throw CulebraError(
              "SyntaxError",
              "a `handle` may have only one `return` clause.",
              err_pos(clause).line, err_pos(clause).col);
        }
        const auto& params = *clause.nodes[0];
        if (params.nodes.size() != 1) {
          throw CulebraError(
              "SyntaxError",
              "a `return` clause takes exactly one parameter "
              "(`with return(value) { … }`).",
              err_pos(clause).line, err_pos(clause).col);
        }
        reject_yield_in_clause(*clause.nodes[1]);
        std::string ret_src = clause_source(*clause.nodes[1], captures, self_name);
        return_fn = std::format(
            "fn({0}) {{\n      __lowered_frame()\n{1}"
            "      {2}\n    }}",
            val_name, clause_binding(*params.nodes[0], val_name), ret_src);
        continue;
      }

      // [IDENTIFIER, PARAMETERS, BLOCK]
      std::string op = std::string(clause.nodes[0]->token);
      if (!seen.insert(op).second) {
        throw CulebraError(
            "SyntaxError",
            std::format("duplicate handler clause for effect '{}' in one "
                        "`handle`.", op),
            err_pos(clause).line, err_pos(clause).col);
      }
      const auto& params = *clause.nodes[1];
      const auto& handler_body = *clause.nodes[2];
      if (params.nodes.empty()) {
        throw CulebraError(
            "SyntaxError",
            "a handler clause needs a `resume` parameter (`with op(resume) "
            "{ … }`).",
            err_pos(clause).line, err_pos(clause).col);
      }
      // The clause takes one parameter per name its operation's declaration
      // binds: refused here where the handle sees that declaration, and when
      // a perform reaches it with another count (one that saw no declaration
      // passes its arguments as written).
      size_t nparams = params.nodes.size();
      size_t takes = nparams - 1;
      auto arity_words = [&](std::string_view passed) {
        return std::format(
            "handler clause for '{}' takes {} argument{} before `resume`, but "
            "`perform {}` passes {}",
            op, takes, takes == 1 ? "" : "s", op, passed);
      };
      if (sees_operation(*clause.nodes[0], {})) {
        const auto& arities = decls_.ops.at(op);
        if (arities.size() == 1 && *arities.begin() != takes)
          throw CulebraError("SyntaxError",
                             arity_words(std::to_string(*arities.begin())) + ".",
                             err_pos(clause).line, err_pos(clause).col);
      }
      std::string binds = std::format(
          "      if {0}.size() != {1} {{ __raise_at(\"ArityError\", \"{2}\", "
          "{3}) }}\n",
          args_name, takes,
          arity_words(std::format("{{{}.size()}}", args_name)),
          err_at(clause));
      for (size_t i = 0; i + 1 < nparams; i++)
        binds += clause_binding(*params.nodes[i],
                                std::format("{}[{}]", args_name, i));
      binds += clause_binding(*params.nodes[nparams - 1], resume_param);
      auto resume_name = view_parameter(*params.nodes[nparams - 1]).name;
      reject_yield_in_clause(handler_body);
      std::string handler_src = clause_source(handler_body, captures, self_name);
      if (!first_op) frame += ",";
      first_op = false;
      frame += std::format(
          "\n    {0}: {{t: \"{3}\", f: fn({4}, {5}) {{\n"
          "      __lowered_frame()\n{1}      {2}\n    }}}}",
          op, binds, handler_src, classify_clause(handler_body, resume_name),
          args_name, resume_param);
    }
    frame += "}";

    // When the handle captures an enclosing binding, bind the enclosing
    // instance once as `_eff_self` (a plain local the handler closures capture)
    // and hand it to the body computation's ctor as `_eff_outer`.
    const std::string driver = driver_call("handle", *ast);
    std::shared_ptr<std::string> synth;
    if (captures) {
      synth = std::make_shared<std::string>(std::format(
          "fn __eff_handle_wrapper__() {{\n"
          "  (fn({4}) {{\n"
          "    __lowered_frame()\n"
          "    {5}(\n"
          "      (fn() {{\n      __lowered_frame()\n{0}      {1}.new({4})\n"
          "      }})(),\n"
          "      {2},\n"
          "      {3})\n"
          "  }})(self)\n"
          "}}\n",
          cls, class_name, frame, return_fn, self_name, driver));
    } else {
      synth = std::make_shared<std::string>(std::format(
          "fn __eff_handle_wrapper__() {{\n"
          "  {4}(\n"
          "    (fn() {{\n    __lowered_frame()\n{0}    {1}.new()\n    }})(),\n"
          "    {2},\n"
          "    {3})\n"
          "}}\n",
          cls, class_name, frame, return_fn, driver));
    }
    return reparse_expr(synth, err_line(*ast), around);
  }

  // Re-parse a synthesized `fn __wrapper__() { <stmts> }` and return its whole
  // body (to splice, as a statement sequence, in place of an EFFECT_FN_DECL
  // that lowers to more than one declaration), recursively lowering nested
  // effect constructs. Both backends evaluate a nested STATEMENTS node in the
  // enclosing scope, so the spliced decls bind exactly where the original did.
  std::shared_ptr<peg::Ast> reparse_stmts(std::shared_ptr<std::string> synth,
                                          int64_t fallback_line,
                                          std::vector<std::string> around) {
    auto label = next_fragment_label("eff");
    auto fn = parse_wrapper_fn(synth, label.c_str());
    if (!fn) {
      if (transform_stats_level() == 2)
        std::fprintf(stderr, "----8<---- unparseable fragment\n%s\n",
                     synth->c_str());
      throw CulebraError("InternalError",
                         "effects transform produced unparseable source", 0, 0);
    }
    auto out =
        lower_fragment(fn, *synth, label, std::move(around))->nodes.back();
    return reposition_fragment(out, *synth, fallback_line, label);
  }

  // The generator check, then this pass, over a fragment's `fn`, this one
  // under the names visible where the fragment goes.
  std::shared_ptr<peg::Ast> lower_fragment(std::shared_ptr<peg::Ast> fn,
                                           const std::string& synth,
                                           const std::string& label,
                                           std::vector<std::string> around) {
    check_generators_in(*fn, synth);
    auto sub = sub_lowerer(synth, false, label);
    sub.names_ = Surroundings{fn.get(), std::move(around)};
    // The wrapper is no frame: what it holds goes where the construct was.
    return sub.transform_children(fn);
  }

  // Re-parse a synthesized `fn __wrapper__() { <expr> }` and return the single
  // expression node in its body (to splice in place of a HANDLE), recursively
  // lowering nested effect constructs.
  std::shared_ptr<peg::Ast> reparse_expr(std::shared_ptr<std::string> synth,
                                         int64_t fallback_line,
                                         std::vector<std::string> around) {
    using namespace peg::udl;
    auto body = reparse_stmts(synth, fallback_line, std::move(around));
    return (body->tag == "STATEMENTS"_ && !body->nodes.empty())
               ? body->nodes[0]
               : body;
  }
};

// Walk the AST, lowering every effect construct. Yield-free / effect-free
// modules pay one whole-tree pointer pass.
inline std::shared_ptr<peg::Ast> transform_effects_in(
    std::shared_ptr<peg::Ast> ast, const std::string& src) {
  auto decls = collect_effect_decls(*ast);
  EffectsLowerer lowerer(src, decls, /*src_is_original=*/true,
                         ast->path);
  lowerer.set_scope_root(ast.get());
  return lowerer.transform(ast);
}

// The generator check and the effects lowering over a module parsed as
// written (`parse()`), `expr` its source.
inline std::shared_ptr<peg::Ast> apply_transforms(
    std::shared_ptr<peg::Ast> ast, const std::string& path, std::string& expr) {
  check_generators_in(*ast, expr);
  auto out = transform_effects_in(ast, expr);
  reject_orphan_yield(*out);
  reject_sized_spread_mix(*out);
  reject_brace_set(*out);
  reject_or_pattern_binding(*out);
  reject_invalid_new(*out);
  // CULEBRA_TRANSFORM_STATS=1 reports how much culebra source the effects
  // lowering synthesized for this module — the input to every backend's
  // compile, so it bounds what any codegen-side change can save.
  if (int level = transform_stats_level()) {
    auto sources = fragment_sources_snapshot();
    size_t bytes = 0, lines = 0;
    for (auto& s : sources) {
      bytes += s->size();
      lines += static_cast<size_t>(std::count(s->begin(), s->end(), '\n'));
    }
    std::fprintf(stderr,
                 "[transform-stats] %s: source %zu bytes -> synthesized %zu "
                 "fragments, %zu bytes, %zu lines\n",
                 path.c_str(), expr.size(), sources.size(), bytes, lines);
    if (level == 2) {
      for (auto& s : sources)
        std::fprintf(stderr, "----8<---- fragment\n%s\n", s->c_str());
    }
  }
  return out;
}

// Public parse entry: `parse()` plus the generator check and the effects
// lowering. Every caller that wants `yield` / effects support
// (the REPL, an embedder, the stdlib preamble) routes through here; the
// module loader runs the two steps itself, with the load's scope checks
// between them.
inline std::shared_ptr<peg::Ast> parse_with_transforms(
    const std::string& path, std::string& expr,
    std::vector<std::string>& msgs) {
  auto ast = parse(path, expr, msgs);
  return ast ? apply_transforms(ast, path, expr) : ast;
}

// The same, with the fragments the lowering synthesizes owned by `fragments`
// instead of the process. The returned AST views them, so `fragments` must
// outlive it — as `expr` must.
inline std::shared_ptr<peg::Ast> parse_with_transforms(
    const std::string& path, std::string& expr, std::vector<std::string>& msgs,
    FragmentLedger& fragments) {
  struct Scope {
    FragmentLedger* saved;
    explicit Scope(FragmentLedger& l)
        : saved(std::exchange(_scoped_fragment_ledger, &l)) {}
    ~Scope() { _scoped_fragment_ledger = saved; }
  } scope(fragments);
  return parse_with_transforms(path, expr, msgs);
}

}  // namespace culebra
