// What lowering a body to a state class is made of.
//
// The effects pass (effects_transform.h) rewrites an `effect fn` or a
// `handle` body, in source, into a class whose methods are the body's states,
// and re-parses the result. This header holds the parts of that which are not
// about effects: the line markers and anchors that lead a re-parsed
// fragment's positions back to the source it was written in, the locals a
// suspension splits moved onto the instance (PromotedLocals, read off
// resolve.h), the names visible around a body (Surroundings), and the loop
// bookkeeping of a state machine.
//
// Generators were lowered with the same parts until they kept their frames
// (generator_rules.h, docs/internals/vm.md §5.7), which is why they stand
// apart from the pass that uses them.

#pragma once

#include "frontend/fragments.h"
#include "frontend/generator_rules.h"
#include "frontend/lint.h"
#include "frontend/parser.h"
#include "frontend/resolve.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <charconv>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace culebra {

// Slice the source range an AST node spans. peg::Ast carries
// `position` + `length` in bytes; safe so long as `src` is the same
// buffer that produced `node`.
inline std::string_view ast_source_slice(const peg::Ast& node,
                                          const std::string& src) {
  if (node.position + node.length > src.size()) return {};
  return std::string_view(src.data() + node.position, node.length);
}

// --- Source-text helpers -------------------------------------------------

// The code of `s`, as [begin, end) spans offset by `base`: everything but the
// literal content of string constants and comments (line `#`/`//`, block
// `/* … */`), so an identifier that happens to appear as literal text is never
// taken for code. Interpolation `{expr}` inside a `"…"` / `"""…"""` string IS
// code (recursively, as an expr may embed further strings). Only the
// double-quoted forms interpolate; `'…'` / `` `…` `` are fully raw.
inline std::vector<std::pair<size_t, size_t>> code_spans(std::string_view s,
                                                         size_t base = 0) {
  std::vector<std::pair<size_t, size_t>> out;
  size_t i = 0, n = s.size(), code0 = 0;
  auto flush = [&](size_t end) {
    if (end > code0) out.push_back({base + code0, base + end});
  };
  while (i < n) {
    char c = s[i];
    bool line_comment = c == '#' || (c == '/' && i + 1 < n && s[i + 1] == '/');
    if (line_comment) {
      flush(i);
      while (i < n && s[i] != '\n') i++;
      code0 = i;
    } else if (c == '/' && i + 1 < n && s[i + 1] == '*') {  // block comment
      flush(i);
      size_t j = i + 2;
      while (j + 1 < n && !(s[j] == '*' && s[j + 1] == '/')) j++;
      i = code0 = j + 1 < n ? j + 2 : n;
    } else if (c == '\'' || c == '`') {  // raw string, no interpolation
      flush(i);
      i = code0 = skip_string_literal(s, i);
    } else if (c == '"') {  // interpolated (or triple) string
      flush(i);
      bool triple = is_triple_quote(s, i);
      i += triple ? 3 : 1;
      while (i < n) {
        if (!triple && s[i] == '"') { i++; break; }
        if (triple && is_triple_quote(s, i)) { i += 3; break; }
        if (s[i] == '\\' && i + 1 < n) { i += 2; continue; }
        if (s[i] == '{') {  // interpolation expr — code, may embed strings
          size_t k = i + 1, depth = 1;
          while (k < n && depth > 0) {
            char d = s[k];
            if (d == '{') { depth++; k++; }
            else if (d == '}') { if (--depth == 0) break; k++; }
            else if (d == '"' || d == '\'' || d == '`') k = skip_string_literal(s, k);
            else k++;
          }
          auto hole = code_spans(s.substr(i + 1, k - (i + 1)), base + i + 1);
          out.insert(out.end(), hole.begin(), hole.end());
          i = k < n ? k + 1 : k;
        } else {
          i++;
        }
      }
      code0 = i;
    } else {
      i++;
    }
  }
  flush(n);
  return out;
}

// --- line-provenance markers ---------------------------------------------
//
// The effects transform rewrites body SOURCE TEXT and re-parses it,
// so the re-parsed AST's line numbers are fragment-relative and every error
// reported through them used to point nowhere near the user's code. The fix is
// a `#line`-style provenance marker: each user code line gets a trailing
// ` #@culebra:<original-line>` comment when the body is first sliced out of
// the real file. Being a comment, the marker survives every later text stage
// (the effects for-in desugar, ANF hoisting, CPS state emission, nested
// re-lowering) for free —
// verbatim slices carry it, synthesized lines simply lack one. After the FINAL
// fragment parse, `marker_line_map` reads the markers back and
// `reposition_ast` rebuilds the AST with original line numbers. A node copied
// from user code gets its exact line and column from the anchors instead
// (fragments.h); the markers serve the machinery nodes around it, and those
// on a synthesized line fall back to the construct's declaration line.

// The marker token. Deliberately verbose so a user comment ending in a bare
// `#@123` can't be mistaken for provenance.
inline constexpr std::string_view kLineMarker = "#@culebra:";

// The ` #@culebra:N` suffix for a line whose original line is `n` — the one
// writer of the format `line_has_marker` / `marker_line_map` read back.
inline std::string line_marker(int64_t n) {
  return std::format(" {}{}", kLineMarker, n);
}

// 1-based line number of byte offset `pos` in `s`.
inline int64_t line_of_offset(std::string_view s, size_t pos) {
  int64_t line = 1;
  for (size_t i = 0; i < pos && i < s.size(); i++) {
    if (s[i] == '\n') line++;
  }
  return line;
}

// For each line of `s` (1-based; index 0 unused), whether its END (the `\n`,
// or EOF for the last line) sits in code / comment context — i.e. a trailing
// `#@culebra:N` marker comment may be placed or read there. A line ending inside a
// string literal (multi-line triple string) or an interpolation hole is
// unsafe. This walk mirrors `code_spans`' lane logic at line granularity; the
// two are kept as documented twins.
inline std::vector<bool> safe_line_ends(std::string_view s) {
  std::vector<bool> safe;
  safe.push_back(false);  // index 0 unused
  size_t i = 0, n = s.size();
  auto endline = [&](bool ok) { safe.push_back(ok); };
  while (i < n) {
    char c = s[i];
    if (c == '\n') { endline(true); i++; continue; }
    if (c == '#' || (c == '/' && i + 1 < n && s[i + 1] == '/')) {
      while (i < n && s[i] != '\n') i++;   // comment tail: its EOL is safe
      continue;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '*') {  // block comment
      i += 2;
      while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) {
        if (s[i] == '\n') endline(true);   // marker inside a comment is fine
        i++;
      }
      i = (i + 1 < n) ? i + 2 : n;
      continue;
    }
    if (c == '\'' || c == '`') {  // raw string: interior EOLs unsafe
      size_t j = skip_string_literal(s, i);
      for (size_t k = i; k < j; k++) {
        if (s[k] == '\n') endline(false);
      }
      i = j;
      continue;
    }
    if (c == '"') {  // interpolated / triple string; holes conservatively unsafe
      size_t j = skip_string_literal(s, i);
      for (size_t k = i; k < j; k++) {
        if (s[k] == '\n') endline(false);
      }
      i = j;
      continue;
    }
    i++;
  }
  endline(true);  // last line (no trailing newline): EOF in code context
  return safe;
}

// True when the line already carries a trailing `#@culebra:N` marker.
inline bool line_has_marker(std::string_view line) {
  size_t e = line.size();
  size_t d = e;
  while (d > 0 && std::isdigit(static_cast<unsigned char>(line[d - 1]))) d--;
  return d < e && d >= kLineMarker.size() &&
         line.substr(d - kLineMarker.size(), kLineMarker.size()) == kLineMarker;
}

// The edits that append ` #@culebra:<line>` to each marker-safe line of
// bytes [begin, end) of `src` — the entry-point annotation for a body sliced
// out of the ORIGINAL file, so `line` is the line in `src`. Lines that already
// carry a marker (a body re-sliced from an annotated fragment never reaches
// here, but a user comment could imitate one) keep the existing value.
inline std::vector<SourceEdit> line_marker_edits(const std::string& src,
                                                 size_t begin, size_t end) {
  auto text = std::string_view(src).substr(begin, end - begin);
  auto first_line = line_of_offset(src, begin);
  auto safe = safe_line_ends(text);
  std::vector<SourceEdit> out;
  size_t start = 0, idx = 0;
  while (start <= text.size()) {
    size_t nl = text.find('\n', start);
    size_t stop = (nl == std::string_view::npos) ? text.size() : nl;
    std::string_view line = text.substr(start, stop - start);
    bool ok = (idx + 1) < safe.size() && safe[idx + 1];
    if (ok && !line.empty() && !line_has_marker(line)) {
      out.push_back({begin + stop, 0,
                     line_marker(first_line + static_cast<long>(idx))});
    }
    if (nl == std::string_view::npos) break;
    start = nl + 1;
    idx++;
  }
  return out;
}

// Read the markers back: for each 1-based line of `text`, its original line,
// or 0 when the line carries none (synthesized machinery).
inline std::vector<int64_t> marker_line_map(std::string_view text) {
  auto safe = safe_line_ends(text);
  std::vector<int64_t> map;
  map.push_back(0);  // index 0 unused
  size_t start = 0, idx = 0;
  while (start <= text.size()) {
    size_t nl = text.find('\n', start);
    size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    std::string_view line = text.substr(start, end - start);
    int64_t v = 0;
    if ((idx + 1) < safe.size() && safe[idx + 1] && line_has_marker(line)) {
      size_t d = line.size();
      while (d > 0 && std::isdigit(static_cast<unsigned char>(line[d - 1]))) d--;
      // A user comment can imitate a marker with an absurd number — treat an
      // unparseable value as "no marker" rather than aborting the compile.
      auto digits = line.substr(d);
      if (std::from_chars(digits.data(), digits.data() + digits.size(), v)
              .ec != std::errc{}) {
        v = 0;
      }
    }
    map.push_back(v);
    if (nl == std::string_view::npos) break;
    start = nl + 1;
    idx++;
  }
  return map;
}

// Cached `#@culebra:N` marker lookup over one fragment's source.
// `src_is_original` makes an unmarked line fall back to its own (identity)
// line; otherwise it has no provenance.
struct LineMarkers {
  std::string_view src;
  bool src_is_original = false;
  std::vector<int64_t> cache;
  bool built = false;
  int64_t orig_line(const peg::Ast& n) {
    if (!built) {
      cache = marker_line_map(src);
      built = true;
    }
    int64_t m = (n.line < cache.size()) ? cache[n.line] : 0;
    if (m) return m;
    return src_is_original ? static_cast<long>(n.line) : 0;
  }
  // Marker suffix to re-attach when emitting `n`'s source onto a fresh line (a
  // single-line statement's trailing marker sits outside its node span, so a
  // plain slice loses it).
  std::string mk(const peg::Ast& n) {
    int64_t p = orig_line(n);
    return p ? line_marker(p) : "";
  }
};

// Rebuild `n`'s subtree with original positions. A node copied from user code
// takes the line and column its anchor leads back to; any other maps its line
// through `map`, or `fallback` (the construct's declaration line) when its
// line is synthesized. Subtrees spliced in from other fragments — identified by
// a different parse `path` label — are already repositioned and returned
// as-is. peg::Ast's line is const, so nodes are recreated via the two-step
// ctor pair (full ctor sets name; the copy ctor restores original_name /
// original_tag).
inline std::shared_ptr<peg::Ast> reposition_ast(
    const std::shared_ptr<peg::Ast>& n, const std::string& text,
    const std::vector<int64_t>& map, int64_t fallback,
    const std::string& label, SourceResolver& resolver) {
  if (n->path != label) return n;
  size_t line = static_cast<size_t>(
      (n->line < map.size() && map[n->line]) ? map[n->line] : fallback);
  size_t column = n->column;
  if (auto at = resolver.resolve(text, *n)) {
    line = static_cast<size_t>(at->line);
    column = static_cast<size_t>(at->col);
  }
  std::shared_ptr<peg::Ast> out;
  if (n->is_token) {
    peg::Ast tmp(n->path.c_str(), line, column,
                 n->name.c_str(), n->token, n->position, n->length,
                 n->choice_count, n->choice, n->preserve_position);
    out = std::make_shared<peg::Ast>(tmp, n->original_name.c_str(),
                                     n->position, n->length,
                                     n->original_choice_count,
                                     n->original_choice);
  } else {
    std::vector<std::shared_ptr<peg::Ast>> kids;
    kids.reserve(n->nodes.size());
    for (auto& c : n->nodes) {
      kids.push_back(reposition_ast(c, text, map, fallback, label, resolver));
    }
    peg::Ast tmp(n->path.c_str(), line, column,
                 n->name.c_str(), kids, n->position, n->length,
                 n->choice_count, n->choice, n->preserve_position);
    out = std::make_shared<peg::Ast>(tmp, n->original_name.c_str(),
                                     n->position, n->length,
                                     n->original_choice_count,
                                     n->original_choice);
  }
  for (auto& c : out->nodes) c->parent = out;
  return out;
}

// Reposition a fragment's final parse, `n` being parsed from `text` under
// `label`.
inline std::shared_ptr<peg::Ast> reposition_fragment(
    const std::shared_ptr<peg::Ast>& n, const std::string& text,
    int64_t fallback, const std::string& label) {
  SourceResolver resolver;
  return reposition_ast(n, text, marker_line_map(text), fallback, label,
                        resolver);
}

// Unique per-fragment parse label, so `reposition_ast` can tell this
// fragment's nodes from subtrees spliced in by nested lowering.
inline std::string next_fragment_label(const char* stem) {
  // Atomic: concurrent isolates lower bodies at the same time, and two
  // fragments sharing a label would resolve to each other's buffer.
  static std::atomic<int> counter{0};
  return std::format("<{}#{}>", stem,
                     counter.fetch_add(1, std::memory_order_relaxed));
}

// A plain-identifier child that is a label, not a reference: OBJECT_PROPERTY
// `{name: v}` (key at 1, after MUTABLE; the 2-child shorthand `{name}` IS a
// reference and falls through), KWARG `f(name: v)` (key at 0) and
// OBJECT_PAT_ENTRY `{name: pat}` (key at 0; the bare `{name}` collapses to its
// IDENTIFIER, a binding), and the operation a PERFORM or a HANDLE_CLAUSE names
// (at 0), which meets its handler by name and is never read as a value. Every
// walk that asks "is this name read here" has to skip these.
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

// Where a node sits, as far as appending to it goes: a statement can be
// followed by `; <stmt>`, an init-clause binding by `, <binding>`, and an
// expression by nothing. A statement that is its block's last is the block's
// value as well (Tail).
enum class EditSite { Expr, Stmt, Tail, InitBinding };

inline bool is_statement_site(EditSite site) {
  return site == EditSite::Stmt || site == EditSite::Tail;
}

inline bool holds_statements(unsigned int tag) {
  using namespace peg::udl;
  return tag == "STATEMENTS"_ || tag == "BLOCK"_ || tag == "LEXICAL_SCOPE"_;
}

// Where the `i`th child of `n`, which sits at `site`, sits. A block collapsed
// into its lone statement keeps the block's tag in original_tag, and a
// statement's wrapper hands its place to the statement.
inline EditSite child_site(const peg::Ast& n, size_t i, EditSite site) {
  using namespace peg::udl;
  const auto& c = *n.nodes[i];
  if (holds_statements(c.original_tag) ||
      (holds_statements(n.tag) && i + 1 == n.nodes.size()))
    return EditSite::Tail;
  if (n.tag == "STATEMENT"_ && i == 0)
    return site == EditSite::Tail ? EditSite::Tail : EditSite::Stmt;
  if (holds_statements(n.tag) || c.original_tag == "STATEMENT"_)
    return EditSite::Stmt;
  return n.tag == "INIT_CLAUSE"_ ? EditSite::InitBinding : EditSite::Expr;
}

// The locals a lowered body moves onto its state instance, by variable. The
// body is resolved (resolve.h) under the names visible around it, and a
// variable gets a slot when the machine enters the scope that holds it
// (promote): a scope whose statements end up in different states. A scope no
// suspension splits is emitted as it was written, and its variables stay the
// locals they were, but for the ones a closure writes: a fork is to have those
// for itself, so each lives in a box that is a local of the scope
// (find_scope_boxes).
//
// A name declared again in its scope is a variable of its own there, as the
// compiler gives it a binding of its own (split_redeclared).
//
// A slotted variable some closure written in the body reads lives in a
// one-field box: the instance holds the box and the closure captures the box,
// so neither reaches the other. Unboxed, the closure would read the local
// through `self` while the instance held the closure back (`let h = fn …` is
// a local too) — a reference cycle for a body that never wrote one. A closure
// is any function scope of the resolution, a `defer` among them though these
// transforms inline one they run themselves: an extra box costs one object, a
// missing one restores the cycle. A nested `handle`'s body is one here too: it
// runs as a computation of its own, which a kept `resume` may run again after
// the scope the variable is in is left. A box is an instance of a class the lowering
// declares (box_class_decl), marked like the state class, so its `v` is
// storage too (culebra::is_lowered_state_class): a function read out of it is
// that function, not one bound to the box.
//
// A slotted variable that may be read before a declaration of it has run
// holds the unbound sentinel until one has, as a plain fn's lazy binding does
// (vm.h, Compiler::Binding::lazy), and is given it again whenever its scope is
// left. Such a read asks the slot whether a declaration ran, through the
// compiler's lowering intrinsics (Compiler::compile_lowering_intrinsic). One
// an expression declares is a conditional binding there, and the body's own
// frame names it by what it is (`variable`), so the compiler reads and writes
// it as it does that binding.
class PromotedLocals {
 public:
  struct Slot {
    std::string field;  // on the instance; empty while the variable has none
    bool local = false;  // the box is a local of the scope, which has no field
    bool exists() const { return local || !field.empty(); }
    std::string box;    // the plain local its box is reached through, if boxed
    // On the instance (in a box of its own beside a `local` one), for a
    // variable an expression declares: whether the declaration that ran was a
    // `mut` (Compiler::Binding::mut_slot).
    std::string mut_field;
    std::string mut_place() const {
      return local ? mut_field + ".v" : "self." + mut_field;
    }
    // Where the variable lives, as source: `holder.member`. Each piece of
    // emitted code binds the box locals it names on entry (box_prologue), so
    // one spelling serves both inside a closure (which captures the local)
    // and outside it.
    std::string holder() const { return box.empty() ? "self" : box; }
    std::string member() const { return box.empty() ? field : "v"; }
    std::string place() const { return holder() + "." + member(); }
  };

  // An operand an effect body's lowering evaluates ahead of a suspension
  // (EffectsLowerer::anf) is named so and read at most once, by the expression
  // it is an operand of. That read takes it: the value goes when the expression
  // is done with it, as a plain fn's temporary does. One a chained comparison
  // stops short of is never read, and goes as its scope is left.
  static constexpr std::string_view kOperandPrefix = "_eff_anf_";

  PromotedLocals() = default;  // of no body: nothing has a slot
  // `body` under parameters named `params` (`mut_params` those declared
  // `mut`), where `around` are the names visible around the function, its
  // boxes instances of `box_class`. The body's own level is entered.
  PromotedLocals(const peg::Ast& body, std::span<const std::string_view> params,
                 std::span<const std::string> around,
                 std::span<const std::string_view> mut_params,
                 std::string box_class)
      : box_class_(std::move(box_class)),
        res_(resolve::resolve_body(body, params, lint::resolve_options(around))),
        body_(res_.body_scope.at(&body)) {
    find_handle_bodies(body);
    std::vector<const peg::Ast*> destructures;
    find_expression_declarations(body, EditSite::Stmt, destructures);
    split_redeclared(body);
    size_t n = res_.symbols.size();
    slots_.resize(n);
    for (auto* flags : {&captured_, &closure_writes_, &mut_param_,
                        &in_expression_, &lazy_})
      flags->resize(n);
    first_outliving_.resize(n);
    declared_.resize(n);
    for (const auto& [node, use] : res_.uses)
      if (use.symbol != resolve::kNone && res_.frame_of(use.symbol) == body_ &&
          outlives_scope(use) && !own_name(use)) {
        captured_[use.symbol] = true;
        if (use.role == resolve::Role::Write) closure_writes_[use.symbol] = true;
        const char*& first = first_outliving_[use.symbol];
        if (!first || node->token.data() < first) first = node->token.data();
      }
    using resolve::Form;
    for (const auto& m : res_.method_calls)
      if (m.symbol != resolve::kNone)
        method_calls_[m.node] = {m.symbol, m.scope, resolve::Role::Read};
    for (const auto& d : res_.declarations) {
      if (in_expressions_.contains(d.node)) in_expression_[d.symbol] = true;
      declared_[d.symbol].push_back(
          {d.node->token.data(),
           d.form == Form::Mut || d.form == Form::Pattern ||
               d.form == Form::Catch,
           d.form == Form::Let || d.form == Form::Mut});
    }
    for (auto& ds : declared_)
      std::sort(ds.begin(), ds.end(),
                [](const auto& a, const auto& b) { return a.at < b.at; });
    order_variables();
    for (const auto* d : destructures) box_leaves_together(*d);
    for (auto name : mut_params)
      if (auto it = res_.scopes[body_].names.find(name);
          it != res_.scopes[body_].names.end())
        mut_param_[it->second] = true;
    for (size_t sym = 0; sym < lazy_.size(); sym++) {
      const auto& s = res_.symbols[sym];
      lazy_[sym] = (captured_[sym] || in_expression_[sym]) &&
                   !s.declared_as(Form::Parameter) && !is_machinery(s.name);
    }
    find_scope_boxes(body, {});
    promote(body_);
  }

  // The scope the body's own statements are on, and the one `block` opens
  // when it is a scope of its own (resolve::Resolution::block_scope).
  size_t body_scope() const { return body_; }
  std::optional<size_t> scope_of(const peg::Ast& block) const {
    auto it = res_.block_scope.find(&block);
    if (it == res_.block_scope.end()) return std::nullopt;
    return it->second;
  }

  // Give every variable of `scope` a slot. A user's local gets a namespace
  // of its own, apart from the state class's methods (`_step`), its
  // machinery fields and the names the runtime reads off an
  // object (`drop`); the second variable of a name gets a numbered one. The
  // machinery's own names (`_g_*`, `_eff_*`, like the `_eff_outer` a nested
  // handle is handed) are read back by their spelling and keep it.
  void promote(size_t scope) {
    for (size_t sym : variables(scope)) {
      const auto& name = res_.symbols[sym].name;
      Slot& s = slots_[sym];
      if (!s.field.empty()) continue;
      int k = spelled_[name]++;
      auto spelled = [&](std::string_view prefix) {
        return k ? std::format("{}{}_{}", prefix, k, name)
                 : std::format("{}_{}", prefix, name);
      };
      if (is_machinery(name)) {
        if (k)
          throw CulebraError("InternalError",
                             "a lowering declared `" + name + "` twice", 0, 0);
        s.field = name;
      } else {
        s.field = spelled("_l");
      }
      s.local = false;
      if (captured_[sym]) s.box = spelled("_bx");
      if (conditional(sym)) s.mut_field = spelled("_m");
      order_.push_back(sym);
    }
  }

  // The slot of the variable `name` names, or nullptr when it has none: a
  // name the body does not declare, a variable of a scope emitted as
  // written that no closure writes, a named fn's own name inside it.
  const Slot* slot(const peg::Ast& name) const {
    auto it = res_.uses.find(&name);
    if (it == res_.uses.end() || it->second.symbol == resolve::kNone)
      return nullptr;
    const Slot& s = slots_[it->second.symbol];
    return !s.exists() || own_name(it->second) ||
                   (s.local && ahead_of_box_.contains(&name))
               ? nullptr
               : &s;
  }

  // The slot of what `member`, the name of a call `v.name(…)`, resolves to
  // where the call is written (resolve::MethodCall), or nullptr.
  const Slot* method_slot(const peg::Ast& member) const {
    auto it = method_calls_.find(&member);
    if (it == method_calls_.end()) return nullptr;
    const Slot& s = slots_[it->second.symbol];
    return !s.exists() || own_name(it->second) ? nullptr : &s;
  }

  // `name`, a slotted variable, as source. A read asks the place first
  // whether a declaration of it has run, when one may not have: until one
  // has, a closure's read is the NameError a plain fn's is. A write is to its
  // place, or to what the variable is, which the compiler checks it against:
  // in the body's own frame a variable an expression declares (`variable`,
  // and `__declare` for a `let` / `mut` of it), and `__let(p, "x")` for one
  // that refuses the store.
  std::string reference(const peg::Ast& name) const {
    const auto& use = res_.uses.at(&name);
    const char* at = name.token.data();
    if (use.role == resolve::Role::Read) return read_at(use, at);
    const Slot& s = slots_[use.symbol];
    if (read_check(use) == Check::Shadowed) {
      for (const auto& d : declared_[use.symbol])
        if (d.at == at && d.keyword)
          return std::format("__declare({}, {}, {})", s.place(), s.mut_place(),
                             d.mut);
      return variable(use, at);
    }
    if (immutable_write(name))
      return std::format("__let({}, \"{}\")", s.place(), name.token);
    return s.place();
  }

  // `name` read where it is written, whatever the occurrence is: the value a
  // compound assignment to it steps from.
  std::string read(const peg::Ast& name) const {
    return read_at(res_.uses.at(&name), name.token.data());
  }

  // Whether that read raises the NameError while no declaration of `name`
  // has run, rather than reading what the name meant above it.
  bool read_raises(const peg::Ast& name) const {
    return read_check(res_.uses.at(&name)) == Check::Raise;
  }

  // The target of a compound assignment `name op= e`. A closure's is a place
  // asked first whether a declaration of it has run: after the right-hand
  // side and before the step reads it, which is when a plain fn's compound
  // assignment reads, and until one has the step raises the NameError.
  std::string compound_target(const peg::Ast& name) const {
    const auto& use = res_.uses.at(&name);
    const Slot& s = slots_[use.symbol];
    switch (read_check(use)) {
      case Check::None:
        return s.place();
      case Check::Shadowed:
        return variable(use, name.token.data());
      case Check::Raise:
        break;
    }
    return std::format("(__bound_in({}, {}, \"{}\")).{}", s.holder(), s.place(),
                       name.token, s.member());
  }

  // Whether `name` is named by what it is (`variable`), which the compiler
  // checks a write to when it runs.
  bool named_as_variable(const peg::Ast& name) const {
    return slot(name) && read_check(res_.uses.at(&name)) == Check::Shadowed;
  }

  // Whether `target`, a name written to, is a slotted variable that refuses
  // the store: the declaration written last before it made the variable
  // immutable, as the compiler has it for a local. A name that declares is
  // no such store, and one with no slot, or one named as a variable, is the
  // compiler's to refuse.
  bool immutable_write(const peg::Ast& target) const {
    if (!slot(target) || declaring_.contains(&target) ||
        named_as_variable(target))
      return false;
    return immutable_at(res_.uses.at(&target).symbol, target.token.data());
  }

  // Whether the declaration of `sym` written last before `at` made it
  // immutable.
  bool immutable_at(size_t sym, const char* at) const {
    const auto& ds = declared_[sym];
    // A parameter is declared by its list, ahead of everything.
    std::optional<bool> mut;
    if (res_.symbols[sym].declared_as(resolve::Form::Parameter))
      mut = mut_param_[sym];
    for (const auto& d : ds)
      if (d.at < at) mut = d.mut;
    // A store written above every declaration (in a loop, in a closure made
    // first) is refused when no declaration lets it through.
    if (!mut)
      mut = std::any_of(ds.begin(), ds.end(),
                        [](const auto& d) { return d.mut; });
    return !*mut;
  }

  // Whether `name` names a variable of the body's own, slotted or not.
  bool declares(const peg::Ast& name) const {
    size_t sym = res_.symbol_of(name);
    return sym != resolve::kNone && res_.frame_of(sym) == body_;
  }

  // Source for leaving `scope`: each of its variables let go of, the last
  // declared first, by giving its slot back what `new` gave it. So a scope
  // entered again starts afresh: a closure made on an earlier pass keeps that
  // pass's box, and a declaration skipped on this pass is not taken for one
  // an earlier pass ran.
  std::string leave(size_t scope) const {
    std::string out;
    for (size_t sym : variables(scope) | std::views::reverse)
      out += set_slot(sym, initial(sym)) + set_immutable(sym);
    return out;
  }

  // The same for every scope inside the body's own, the innermost first.
  std::string leave_inner() const {
    std::string out;
    for (size_t sym : order_ | std::views::reverse)
      if (res_.symbols[sym].scope != body_)
        out += set_slot(sym, initial(sym)) + set_immutable(sym);
    return out;
  }

  // Bind the boxes `body` names, for prepending to it. Every emitted method
  // that carries body source needs this — the box is reached as a plain
  // local, so without the binding the lowered source names a free one.
  // Taking the body rather than a flag is what keeps that rule from being
  // re-decided per method: a method that mentions no box gets no prologue,
  // and one that mentions a box cannot be given the wrong set.
  std::string box_prologue(std::string_view body) const {
    std::string out;
    for (size_t sym : order_) {
      const Slot& s = slots_[sym];
      if (s.box.empty() || !names(body, s.box)) continue;
      out += std::format("      let {} = self.{}\n", s.box, s.field);
    }
    return out;
  }

  // The declaration of the class the boxes are instances of, to go beside
  // the state class; empty when no variable got a box.
  std::string box_class_decl() const {
    if (!has_boxes()) return {};
    return std::format(
        "  @__lowered_storage\n  class {} {{\n    new(@v) {{}}\n  }}\n",
        box_class_);
  }

  // The class the boxes are instances of, as source: what a fork tells the
  // computation's own by (the driver's `_fork`). `nil` when there are none.
  std::string box_class() const { return has_boxes() ? box_class_ : "nil"; }

  // Source making the boxes that are locals of a scope run as written, where
  // `n` is the node they are made at (BoxesAt): `open` goes ahead of it and
  // `close` after it. Both empty anywhere else.
  struct ScopeBoxes {
    std::string open, close;
  };
  ScopeBoxes scope_boxes(const peg::Ast& n) const {
    auto it = boxes_at_.find(&n);
    if (it == boxes_at_.end()) return {};
    const auto& at = it->second;
    std::string made;
    auto add = [&](std::string binding) {
      made += at.place == BoxPlace::AfterBinding ? ", " + binding
                                                 : binding + "; ";
    };
    for (const auto& b : at.boxes) {
      const Slot& s = slots_[b.sym];
      if (!s.local) continue;
      const auto& name = res_.symbols[b.sym].name;
      add(std::format("let {} = {}", s.box,
                      new_box(b.from == From::Nothing ? initial(b.sym) : name)));
      if (b.from == From::Mutable) add("let _ = (" + name + " = nil)");
      if (!s.mut_field.empty())
        add(std::format("let {} = {}", s.mut_field, new_box("false")));
    }
    if (made.empty()) return {};
    switch (at.place) {
      case BoxPlace::AheadOfStatement:
        return {made, ""};
      case BoxPlace::AfterBinding:
        return {"", made};
      case BoxPlace::AroundExpression:
        break;
    }
    return {"(if true { " + made, " })"};
  }

  // The state class's `new`: its slot list `_p0, _p1, ...` for `params`, the
  // arguments its call passes, and after `ctor_inits` the initializer of
  // every slot the body got: a parameter's from its `_pN`, any other its
  // `initial`. A boxed slot holds the box, made once here; every later store
  // goes into its `v` field, so the box the closures captured stays the live
  // one. The slots are made last variable first: an instance drops its fields
  // in the order they were made, and a frame its variables from the last.
  void emit_ctor(std::span<const std::string_view> params,
                 std::string& ctor_params, std::string& ctor_call_args,
                 std::string& ctor_inits) const {
    std::vector<std::string> value(slots_.size());
    for (size_t sym = 0; sym < slots_.size(); sym++) value[sym] = initial(sym);
    for (size_t j = 0; j < params.size(); j++) {
      auto arg = std::format("_p{}", j);
      if (j > 0) {
        ctor_params += ", ";
        ctor_call_args += ", ";
      }
      ctor_params += arg;
      ctor_call_args += std::string(params[j]);
      const auto& names = res_.scopes[body_].names;
      if (auto it = names.find(params[j]); it != names.end())
        value[it->second] = arg;
    }
    for (size_t sym : order_ | std::views::reverse)
      ctor_inits += set_slot(sym, value[sym]) + set_immutable(sym);
  }

  // Whether `n`, on the level of `scope`, holds a `defer` of that scope: one
  // reached through no scope of its own. A defer anywhere deeper sits in a
  // scope the machine enters by itself, or in one that runs start to finish
  // inside one state, where the backends' own defer does the work.
  bool has_defer_of(const peg::Ast& n, size_t scope) const {
    using namespace peg::udl;
    if (n.tag == "DEFER"_) {
      if (n.nodes.empty()) return false;
      auto it = res_.body_scope.find(n.nodes[0].get());
      return it != res_.body_scope.end() &&
             res_.scopes[it->second].parent == scope;
    }
    if (is_fn_boundary(n.tag)) return false;
    // Nothing under a block of another scope is this scope's.
    if (auto it = res_.block_scope.find(&n);
        it != res_.block_scope.end() && it->second != scope)
      return false;
    for (const auto& c : n.nodes)
      if (has_defer_of(*c, scope)) return true;
    return false;
  }

 private:
  bool has_boxes() const {
    return std::any_of(slots_.begin(), slots_.end(), [](const Slot& s) {
      return s.exists() && !s.box.empty();
    });
  }

  // Give a box to each variable of the scopes under `n`, in its own frame,
  // that a closure writes: a local of the scope, made where the variable is,
  // so that it goes when the variable would. A scope the machine enters later
  // gives its own slots instead (promote). `heads` are the nodes ahead of `n`
  // that are on its scope: what binds a loop's, an arm's or a `catch`'s
  // variables, and a guard. The scopes of a nested `handle` are that
  // computation's to box.
  void find_scope_boxes(const peg::Ast& n,
                        const std::vector<const peg::Ast*>& heads) {
    using namespace peg::udl;
    // A block of one statement is that statement, whatever it is.
    if (n.tag != "MATCH_ARM"_)
      if (auto scope = scope_of(n)) box_scope(*scope, n, heads);
    if (is_fn_boundary(n.tag) || n.tag == "HANDLE"_) return;
    for (const auto& c : n.nodes) {
      std::vector<const peg::Ast*> ahead;
      if (n.tag == "FOR"_ && c.get() == view_for(n).body) {
        ahead = {view_for(n).binding};
      } else if ((n.tag == "CATCH_CLAUSE"_ || n.tag == "MATCH_ARM"_) &&
                 c.get() == view_arm(n).body) {
        auto av = view_arm(n);
        ahead = {av.pattern};
        if (av.guard) ahead.push_back(av.guard);
        if (n.tag == "MATCH_ARM"_) box_scope(*scope_of(n), *c, ahead);
      }
      find_scope_boxes(*c, ahead);
    }
  }

  // Box the variables of `scope`, the one `block` is the statements of, or
  // the init clause. What binds a variable ahead of its box (`heads`, or its
  // init binding) is left as written, and the box takes its value.
  void box_scope(size_t scope, const peg::Ast& block,
                 const std::vector<const peg::Ast*>& heads) {
    using namespace peg::udl;
    struct Home {
      const peg::Ast* node = nullptr;      // where the box is made
      size_t from = 0;                     // the first part that has it
      std::vector<const peg::Ast*> ahead;  // the names before that
    };
    std::map<size_t, Home> homes;
    if (!block.nodes.empty())
      for (size_t sym : variables(scope))
        if (boxable(sym)) homes[sym];
    if (homes.empty()) return;
    bool in_init = block.tag == "INIT_CLAUSE"_;
    std::vector<const peg::Ast*> parts;  // the statements, or the bindings
    if (in_init || block.tag == "STATEMENTS"_)
      for (const auto& c : block.nodes) parts.push_back(c.get());
    else
      parts.push_back(&block);
    auto place = in_init ? BoxPlace::AfterBinding
                 : parts[0] == &block && !holds_statements(block.original_tag)
                     ? BoxPlace::AroundExpression
                     : BoxPlace::AheadOfStatement;
    auto each_name = [&](const peg::Ast& n, auto&& f) {
      for_each_name(n, [&](const peg::Ast& id, size_t sym) {
        if (auto it = homes.find(sym); it != homes.end()) f(it->second, sym, id);
      });
    };
    for (const auto* h : heads)
      each_name(*h, [&](Home& home, size_t, const peg::Ast& id) {
        home.node = parts[0];
        home.ahead.push_back(&id);
      });
    // A variable bound by now is boxed at its last declaration, where the
    // box lets go in the variable's turn, unless a closure comes first.
    for (size_t i = 0; i < parts.size() && (in_init || !heads.empty()); i++)
      each_name(*parts[i], [&](Home& h, size_t sym, const peg::Ast& id) {
        if (declaring_.contains(&id) &&
            (in_init ||
             (h.node && declared_[sym].back().at < first_outliving_[sym]))) {
          h.node = parts[i];
          h.from = in_init ? i + 1 : i;
        }
      });
    for (size_t i = 0; i < parts.size(); i++)
      each_name(*parts[i], [&](Home& h, size_t, const peg::Ast& id) {
        if (!h.node) {
          h.node = parts[i];
          h.from = i;
        } else if (i < h.from) {
          h.ahead.push_back(&id);
        }
      });
    for (size_t sym : variables(scope)) {  // boxes let go in this order too
      auto home = homes.find(sym);
      if (home == homes.end()) continue;
      const Home& h = home->second;
      // A closure made ahead of the box has the variable itself for good, and
      // one an expression declares there may have no value to take.
      if (!h.node ||
          std::any_of(h.ahead.begin(), h.ahead.end(), [&](const auto* id) {
            auto it = res_.uses.find(id);
            return conditional(sym) || it == res_.uses.end() ||
                   outlives_scope(it->second);
          }))
        continue;
      From from = From::Nothing;
      for (const auto& d : declared_[sym])
        if (std::any_of(h.ahead.begin(), h.ahead.end(), [&](const auto* id) {
              return id->token.data() == d.at;
            }))
          from = d.mut ? From::Mutable : From::Immutable;
      Slot& s = slots_[sym];
      const auto& name = res_.symbols[sym].name;
      s.local = true;
      s.box = std::format("_bs{}_{}", sym, name);
      if (conditional(sym)) s.mut_field = std::format("_ms{}_{}", sym, name);
      ahead_of_box_.insert(h.ahead.begin(), h.ahead.end());
      auto& at = boxes_at_[h.node];
      at.place = place;
      at.boxes.push_back({sym, from});
    }
  }

  // Whether `sym` is to live in a box: a closure writes it, and takes the
  // store. One whose declarations differ in `mut` is, past the last of them,
  // what that one made it.
  bool boxable(size_t sym) const {
    const auto& ds = declared_[sym];
    if (!closure_writes_[sym] || ds.empty() ||
        is_machinery(res_.symbols[sym].name))
      return false;
    return std::all_of(ds.begin(), ds.end(),
                       [](const Declared& d) { return d.mut; }) ||
           (ds.back().mut && ds.back().at < first_outliving_[sym]);
  }

  // `f(id, sym)` for each name under `n`, a method call's among them, and the
  // variable it names.
  template <typename F>
  void for_each_name(const peg::Ast& n, F&& f) const {
    if (auto it = res_.uses.find(&n); it != res_.uses.end())
      f(n, it->second.symbol);
    else if (auto m = method_calls_.find(&n); m != method_calls_.end())
      f(n, m->second.symbol);
    for (const auto& c : n.nodes) for_each_name(*c, f);
  }

  // Fill handle_bodies_ with those under `n`, in its own frame.
  void find_handle_bodies(const peg::Ast& n) {
    using namespace peg::udl;
    if (is_fn_boundary(n.tag)) return;
    if (n.tag == "HANDLE"_ && !n.nodes.empty())
      if (auto s = scope_of(*n.nodes[0])) handle_bodies_.insert(*s);
    for (const auto& c : n.nodes) find_handle_bodies(*c);
  }

  // Whether the code `use` is in may run after its variable's scope is left:
  // a closure's, or a `handle` body's the variable is outside of.
  bool outlives_scope(const resolve::Use& use) const {
    for (size_t s = use.scope;
         s != resolve::kNone && s != res_.symbols[use.symbol].scope;
         s = res_.scopes[s].parent)
      if (res_.scopes[s].function || handle_bodies_.contains(s)) return true;
    return false;
  }

  // Whether `code` names `local`, rather than a name that holds it.
  static bool names(std::string_view code, std::string_view local) {
    auto in_name = [&](size_t i) {
      if (i >= code.size()) return false;
      auto c = static_cast<unsigned char>(code[i]);
      return std::isalnum(c) || c == '_' || c >= 0x80;
    };
    for (size_t at = code.find(local); at != std::string_view::npos;
         at = code.find(local, at + 1))
      if (!(at > 0 && in_name(at - 1)) && !in_name(at + local.size()))
        return true;
    return false;
  }

  // The variables of `scope`, in the order they are declared.
  const std::vector<size_t>& variables(size_t scope) const {
    return variables_[scope];
  }

  // Fill variables_. One declared again and still the same variable
  // (split_redeclared) moves to where that is, as the compiler's slot_rank_
  // has it.
  void order_variables() {
    variables_.resize(res_.scopes.size());
    for (size_t sym = 0; sym < res_.symbols.size(); sym++)
      variables_[res_.symbols[sym].scope].push_back(sym);
    std::vector<size_t> at(res_.symbols.size());  // none: a parameter
    for (size_t i = 0; i < res_.declarations.size(); i++)
      at[res_.declarations[i].symbol] = i + 1;
    for (auto& syms : variables_)
      std::sort(syms.begin(), syms.end(), [&](size_t a, size_t b) {
        return std::pair(at[a], a) < std::pair(at[b], b);
      });
  }

  // The machinery's own names, which a lowering declares before any use.
  static bool is_machinery(std::string_view name) {
    return name.starts_with("_g_") || name.starts_with("_eff_");
  }

  // What a slot holds before a declaration of its variable has run.
  std::string initial(size_t sym) const {
    return lazy_[sym] ? "__unbound()" : "nil";
  }

  // A box holding `value`.
  std::string new_box(std::string_view value) const {
    return std::format("{}({})", box_class_, value);
  }

  // Source setting `sym`'s slot to `value`, in a fresh box when it is boxed.
  std::string set_slot(size_t sym, const std::string& value) const {
    const Slot& s = slots_[sym];
    if (s.box.empty()) return std::format("      self.{} = {}\n", s.field, value);
    return std::format("      self.{} = {}\n", s.field, new_box(value));
  }

  // Source resetting the `mut` of a conditional variable to what it is
  // before any of its declarations has run: none, or a parameter's own, as a
  // plain fn's pre-declaration has it (empty for any other variable).
  std::string set_immutable(size_t sym) const {
    const Slot& s = slots_[sym];
    if (s.mut_field.empty()) return {};
    return std::format("      self.{} = {}\n", s.mut_field,
                       static_cast<bool>(mut_param_[sym]));
  }

  // A variable an expression declares, whose `mut` is that of the
  // declaration that ran (Compiler::Binding::conditional). Unless it is a
  // parameter, which its list declares first, it may also be read or
  // written before any has.
  bool conditional(size_t sym) const {
    return in_expression_[sym] &&
           (lazy_[sym] || res_.symbols[sym].declared_as(resolve::Form::Parameter));
  }

  // What a read at `use` asks of the slot before taking its value. Nothing
  // when a declaration has surely run: for a variable no closure reads and no
  // expression declares, and for a read in the body's own frame of one only
  // statements declare, which run ahead of every read they reach. The body's
  // own frame names a conditional variable by what it is.
  enum class Check { None, Raise, Shadowed };
  Check read_check(const resolve::Use& use) const {
    bool in_body = !outlives_scope(use);
    if (in_body && conditional(use.symbol)) return Check::Shadowed;
    if (!in_body && lazy_[use.symbol]) return Check::Raise;
    return Check::None;
  }

  // Parenthesized, so a call or a member written after the read applies to
  // what it reads (`(__bound(…))()`), not to the intrinsic's own name.
  std::string read_at(const resolve::Use& use, const char* at) const {
    const auto& name = res_.symbols[use.symbol].name;
    std::string place = slots_[use.symbol].place();
    switch (read_check(use)) {
      case Check::None:
        if (name.starts_with(kOperandPrefix)) return "__take(" + place + ")";
        break;
      case Check::Raise:
        return std::format("(__bound({}, \"{}\"))", place, name);
      case Check::Shadowed:
        return "(" + variable(use, at) + ")";
    }
    return place;
  }

  // `__var(p, "x", m, o)`: the variable `use` names, written at `at` in the
  // body's own frame, which an expression declares. The compiler reads and
  // writes it as the conditional binding it would be in a plain fn
  // (Compiler::store_lowered): until a declaration of it has run its slot
  // `p` holds the unbound sentinel and the name means `o`, and once one has,
  // a write takes the `mut` that declaration wrote into `m`.
  std::string variable(const resolve::Use& use, const char* at) const {
    const Slot& s = slots_[use.symbol];
    return std::format("__var({}, \"{}\", {}, {})", s.place(),
                       res_.symbols[use.symbol].name, s.mut_place(),
                       shadowed_source(use, at));
  }

  // What the name of the one `use` names meant above its declaration, as an
  // occurrence at `at`: a slotted variable of the body declared ahead of it
  // (`__let(p, "x")` where it refuses a write there), or the name itself,
  // which the compiler resolves around the body to a variable there, a
  // stdlib global, or nothing.
  std::string shadowed_source(const resolve::Use& use, const char* at) const {
    const auto& name = res_.symbols[use.symbol].name;
    size_t outer = before_[use.symbol];
    if (outer == resolve::kNone || !slots_[outer].exists()) return name;
    resolve::Use above{outer, use.scope, resolve::Role::Read};
    if (read_check(above) == Check::Shadowed) return variable(above, at);
    std::string place = slots_[outer].place();
    if (immutable_at(outer, at))
      return std::format("__let({}, \"{}\")", place, name);
    return place;
  }

  // The value an assignment gives its target, or nullptr for anything else.
  static const peg::Ast* assigned_value(const peg::Ast& n) {
    using namespace peg::udl;
    if (n.tag == "ASSIGNMENT"_) return view_assignment(n).rhs;
    if (n.tag == "DESTRUCTURE_ASSIGN"_) return view_destructure(n).rhs;
    return n.tag == "PLACE_ASSIGN"_ ? n.nodes.back().get() : nullptr;
  }

  // Every name declared inside an expression rather than by a statement
  // of its own (`c && (let h = 1)`, `if (let m = f())`): such a declaration
  // may be skipped. One that always runs is caught too, which costs its reads
  // a check that always passes. `destructures` gets every destructuring.
  void find_expression_declarations(
      const peg::Ast& n, EditSite site,
      std::vector<const peg::Ast*>& destructures) {
    using namespace peg::udl;
    if (is_fn_boundary(n.tag)) return;
    if (n.tag == "DESTRUCTURE_ASSIGN"_) destructures.push_back(&n);
    const peg::Ast* rhs = assigned_value(n);
    for (size_t i = 0; i < n.nodes.size(); i++) {
      const auto& c = *n.nodes[i];
      if (rhs && site == EditSite::Expr && &c != rhs)
        for_each_name(c, [&](const peg::Ast& id, size_t) {
          in_expressions_.insert(&id);
        });
      find_expression_declarations(c, child_site(n, i, site), destructures);
    }
  }

  // Give a name its scope declares again a variable of its own from there on:
  // the value it shadows stays until the scope ends, behind the variables
  // declared since. What a plain fn has only one variable for stays one: a
  // `fn`'s; a class's or an enum's, from its declaration on; one of a name
  // that code outliving its scope holds anywhere in the body, which the
  // compiler keeps in a cell (FuncInfo::captured_locals,
  // Compiler::redeclare_held); and one an expression declares, since whether
  // it has is known only when it runs (Compiler::conditional_here).
  void split_redeclared(const peg::Ast& body) {
    using namespace peg::udl;
    using resolve::Form;
    before_.resize(res_.symbols.size(), resolve::kNone);
    for (const auto& d : res_.declarations) {
      declaring_.insert(d.node);
      if (d.shadows != d.symbol) before_[d.symbol] = d.shadows;
    }
    if (std::none_of(res_.symbols.begin(), res_.symbols.end(),
                     [](const auto& s) { return s.declarations > 1; }))
      return;
    std::unordered_map<const peg::Ast*, resolve::Declaration*> declarations;
    for (auto& d : res_.declarations) declarations[d.node] = &d;
    std::unordered_map<const peg::Ast*, resolve::MethodCall*> method_calls;
    for (auto& m : res_.method_calls) method_calls[m.node] = &m;
    // By symbol: the variable its name means at this point of the walk, and
    // whether that is the last it gets.
    struct Now {
      size_t variable;
      bool declared, last;
    };
    std::set<std::string_view> held;
    auto hold = [&](const resolve::Use& use) {
      if (use.symbol != resolve::kNone && res_.frame_of(use.symbol) == body_ &&
          outlives_scope(use))
        held.insert(res_.symbols[use.symbol].name);
    };
    for (const auto& [node, use] : res_.uses) hold(use);
    for (const auto& m : res_.method_calls)
      hold({m.symbol, m.scope, resolve::Role::Read});
    std::vector<Now> now;
    for (size_t sym = 0; sym < res_.symbols.size(); sym++) {
      const auto& s = res_.symbols[sym];
      now.push_back({sym, s.declared_as(Form::Parameter),
                     res_.frame_of(sym) != body_ || held.contains(s.name) ||
                         s.declared_as(Form::Function)});
    }
    auto declare = [&](const peg::Ast& n, resolve::Declaration& d) {
      const size_t sym = d.symbol;
      Now& v = now[sym];
      if (size_t& outer = before_[sym]; !v.declared && outer != resolve::kNone)
        outer = now[outer].variable;
      if (v.declared && !v.last &&
          (d.form == Form::Let || d.form == Form::Mut ||
           d.form == Form::Class || d.form == Form::Enum)) {
        auto again = res_.symbols[sym];
        again.forms = static_cast<uint16_t>(1u << static_cast<int>(d.form));
        before_.push_back(v.variable);
        v.variable = res_.symbols.size();
        res_.symbols.push_back(std::move(again));
      }
      v.declared = true;
      v.last = v.last || d.form == Form::Class || d.form == Form::Enum ||
               in_expressions_.contains(&n);
      d.symbol = v.variable;
    };
    std::function<void(const peg::Ast&)> walk = [&](const peg::Ast& n) {
      // What a declaration is given still reads the variable before it.
      const peg::Ast* rhs = assigned_value(n);
      if (rhs) walk(*rhs);
      for (const auto& c : n.nodes)
        if (c.get() != rhs) walk(*c);
      if (auto d = declarations.find(&n); d != declarations.end())
        declare(n, *d->second);
      if (auto it = res_.uses.find(&n);
          it != res_.uses.end() && it->second.symbol != resolve::kNone)
        it->second.symbol = now[it->second.symbol].variable;
      if (auto m = method_calls.find(&n);
          m != method_calls.end() && m->second->symbol != resolve::kNone)
        m->second->symbol = now[m->second->symbol].variable;
    };
    walk(body);
  }

  // The variables one destructuring declares go last first, so a box for one
  // (boxable) is a box for each: made ahead of it, the boxes keep that order.
  void box_leaves_together(const peg::Ast& destructure) {
    std::vector<size_t> leaves;
    for_each_pattern_leaf(*view_destructure(destructure).pattern,
                          [&](const peg::Ast& id, bool) {
                            if (declaring_.contains(&id))
                              leaves.push_back(res_.uses.at(&id).symbol);
                          });
    if (std::any_of(leaves.begin(), leaves.end(),
                    [&](size_t sym) { return closure_writes_[sym]; }))
      for (size_t sym : leaves) closure_writes_[sym] = true;
  }

  // A name its own declaration reads binds to the declaration itself, not to
  // the slot the declaration is stored in: a named fn's inside its body, a
  // class's inside its members, which read it off their receiver. Through
  // the slot a member would capture the box that holds its own class — a
  // cycle the body never wrote.
  bool own_name(const resolve::Use& use) const {
    bool fn = res_.symbols[use.symbol].declared_as(resolve::Form::Function);
    for (size_t s = use.scope; s != resolve::kNone; s = res_.scopes[s].parent) {
      const auto& scope = res_.scopes[s];
      if ((fn && scope.owner == use.symbol) || scope.member_of == use.symbol)
        return true;
    }
    return false;
  }

  std::string box_class_;  // the class every box is an instance of
  resolve::Resolution res_;
  size_t body_ = resolve::kNone;
  std::vector<Slot> slots_;     // by symbol
  std::set<size_t> handle_bodies_;  // the scopes of the body's `handle`s' own
  std::vector<char> captured_;  // by symbol: outlives_scope of some use
  // By symbol: some such use writes it, or a variable declared beside it
  // (box_leaves_together).
  std::vector<char> closure_writes_;
  std::vector<const char*> first_outliving_;  // by symbol: the first such use
  // The boxes that are locals of a scope, by the node they are made at, and
  // the names ahead of a variable's box, which are still the variable's own.
  // What opens the scope may bind the variable: the box starts from its value,
  // which the name then lets go of where it can be written.
  enum class From { Nothing, Immutable, Mutable };
  enum class BoxPlace { AheadOfStatement, AfterBinding, AroundExpression };
  struct BoxesAt {
    struct Box {
      size_t sym;
      From from;
    };
    std::vector<Box> boxes;
    BoxPlace place = BoxPlace::AheadOfStatement;
  };
  std::map<const peg::Ast*, BoxesAt> boxes_at_;
  std::set<const peg::Ast*> ahead_of_box_;
  // By symbol, its declarations in the order they are written: where,
  // whether one leaves the variable reassignable, and whether it is a `let`
  // or a `mut` (rather than a bare write). A parameter's is its list.
  struct Declared {
    const char* at;
    bool mut;
    bool keyword;
  };
  std::vector<std::vector<Declared>> declared_;
  std::vector<char> mut_param_;
  std::vector<char> in_expression_;  // by symbol: an expression declares it
  std::set<const peg::Ast*> in_expressions_;  // ... and the nodes that do
  // By symbol: the variable its name meant until it was declared, or none.
  std::vector<size_t> before_;
  std::vector<std::vector<size_t>> variables_;  // by scope (order_variables)
  std::vector<char> lazy_;  // by symbol: may be read before it is declared
  std::set<const peg::Ast*> declaring_;  // the name nodes that declare
  // A method call's name node, and what its name resolves to there
  // (resolve::MethodCall), for the calls whose name resolves.
  std::map<const peg::Ast*, resolve::Use> method_calls_;
  std::vector<size_t> order_;   // the slotted symbols, as they got one
  std::map<std::string, int, std::less<>> spelled_;  // slotted per name
};

// `(a, b, _)`: every leaf a plain name — the one destructuring shape that
// also reads as a PLACE_ASSIGN once its leaves are spelled `self.<name>`.
inline bool is_flat_tuple_pattern(const peg::Ast& pattern) {
  using namespace peg::udl;
  if (pattern.tag != "TUPLE_PATTERN"_) return false;
  for (const auto& leaf : pattern.nodes) {
    if (leaf->tag != "IDENTIFIER"_) return false;
  }
  return true;
}

// The plain local a promoted leaf of a destructuring pattern binds first, to
// be copied into its slot (only a flat tuple can bind slots directly). Named
// for the pattern's position as well, so two destructurings in one scope each
// declare their own: the binding is a declaration, which a second
// destructuring of the same leaf would otherwise repeat.
inline std::string destructure_temp(const peg::Ast& pat, std::string_view name) {
  return std::format("_g_d{}_{}", pat.position, name);
}

// The byte of `src` a token was written at. Only a token the parse took from
// `src` has one: a desugaring's own (`self` for `@`, the names `{*}` stands
// for) is placed by its node, never here.
inline size_t source_offset(const peg::Ast& token, const std::string& src) {
  assert(token.token.data() >= src.data() &&
         token.token.data() + token.token.size() <= src.data() + src.size() &&
         "a token the source does not hold has no offset in it");
  return static_cast<size_t>(token.token.data() - src.data());
}

// Bind `pat`'s promoted leaves to temporaries (destructure_temp): push the
// edits that rename them, and return the copies through their targets
// (PromotedLocals::reference), each after `sep`, left to right as a plain
// fn's leaves bind. A copy that refuses raises at `stmt_at`, the statement,
// where a plain fn's leaf does.
inline MappedSource rename_pattern_leaves(const peg::Ast& pat,
                                         const std::string& src,
                                         const PromotedLocals& promoted,
                                         std::vector<SourceEdit>& out,
                                         std::string_view sep, size_t stmt_at) {
  MappedSource copies;
  // `{*}` wrote none of the leaves desugar_wildcard_imports names, so the
  // pattern is written out whole over the `{*}` it stands for.
  const bool whole = is_wildcard_pattern(pat);
  std::string spelled;
  bool renamed = false;
  for_each_pattern_leaf(pat, [&](const peg::Ast& id, bool shorthand) {
    const auto* slot = promoted.slot(id);
    auto name = std::string(id.token);
    auto temp = destructure_temp(pat, name);
    if (whole)
      spelled += (spelled.empty() ? "" : ", ") +
                 (slot ? std::format("{}: {}", name, temp) : name);
    if (!slot) return;
    renamed = true;
    if (!whole)
      out.push_back({source_offset(id, src), id.token.size(),
                     shorthand ? std::format("{}: {}", name, temp) : temp});
    copies += std::format("{} ", sep);
    copies += MappedSource::standing_for(
        std::format("{} = {}", promoted.reference(id), temp), src, stmt_at);
  });
  if (whole && renamed)
    out.push_back({pat.position, pat.length, "{" + spelled + "}"});
  return copies;
}

// The byte of `src` where `node` was written: its line and column, not its
// position (a collapsed node keeps its parent's position but takes its
// child's column).
inline size_t written_at(const peg::Ast& node, const std::string& src) {
  return offset_at(src, node.line, node.column).value_or(node.position);
}

// `text` a lowering writes for `node`, standing where the node was written:
// whatever it raises reports there, as diagnostics do.
inline MappedSource standing_at(std::string text, const peg::Ast& node,
                                const std::string& src) {
  return MappedSource::standing_for(std::move(text), src, written_at(node, src));
}

// The byte just past where `node` itself was written, for an edit that
// replaces it. A node a block collapsed onto keeps the block's range, braces
// and all, so it ends where the last of its children does: a child's range is
// its own (a synthesized one, unless's `!`, has none, so its children answer).
inline size_t written_end(const peg::Ast& node) {
  if (node.nodes.empty()) return node.position + node.length;
  size_t e = 0;
  for (auto& c : node.nodes)
    e = std::max(e, c->length ? c->position + c->length : written_end(*c));
  return e;
}

// Defined below; collect_promoted_edits writes a condition through it.
inline MappedSource rewrite_locals_to_self(const peg::Ast& n,
                                           const std::string& src,
                                           const PromotedLocals& promoted,
                                           EditSite site = EditSite::Expr,
                                           std::vector<SourceEdit> edits = {});

// The edits that move every promoted local under `n` to where it lives
// (PromotedLocals::Slot::place). Only references are touched — a member name (`o.x`) and a
// label (`{x: v}`, `f(x: v)`) are not the local — and a shorthand `{x}` is
// both, so it keeps its key and gains the value (`{x: <slot>}`). A `let` /
// `mut` in front of a promoted target goes: that declaration is now a store
// into a slot the ctor made.
//
// Offsets come from the token views, not from `position`: a node the
// AstOptimizer collapsed into its lone child keeps the parent's span (`{ x }`
// read as an IDENTIFIER spans the braces). They index the one buffer `n` was
// parsed from, so every node below must come from that parse. A lowering
// always rewrites a body before any nested construct in it is lowered
// (EffectsLowerer::transform is top-down), so a subtree spliced in from
// another fragment here is a broken invariant, not a shape to tolerate.
//
// Any other destructuring pattern binds its promoted leaves to temporaries
// (destructure_temp) and is followed by the copies into their slots, so the
// pattern keeps its own matching and errors. That needs somewhere to put the
// copies: a statement (one with a trailing `if` / `unless` is wrapped in the
// `if` it means) or an init-clause binding.
inline void collect_node_edits(const peg::Ast& n, const std::string& src,
                               const PromotedLocals& promoted,
                               std::vector<SourceEdit>& out, EditSite site);

inline void collect_promoted_edits(const peg::Ast& n, const std::string& src,
                                   const PromotedLocals& promoted,
                                   std::vector<SourceEdit>& out,
                                   EditSite site) {
  auto boxes = promoted.scope_boxes(n);
  if (!boxes.open.empty())
    out.push_back({boxes.close.empty() ? written_at(n, src) : n.position, 0,
                   standing_at(std::move(boxes.open), n, src)});
  collect_node_edits(n, src, promoted, out, site);
  if (!boxes.close.empty())
    out.push_back({n.position + n.length, 0, std::move(boxes.close)});
}

// The edits under `n` itself.
inline void collect_node_edits(const peg::Ast& n, const std::string& src,
                               const PromotedLocals& promoted,
                               std::vector<SourceEdit>& out, EditSite site) {
  using namespace peg::udl;
  auto at = [&](const peg::Ast& t) {
    return source_offset(t, src);
  };
  auto is_promoted = [&](const peg::Ast& id) {
    return id.tag == "IDENTIFIER"_ && id.is_token && promoted.slot(id);
  };
  // A declaration's keywords go, up to `first`, its first target's first
  // byte, which becomes `text` standing where the declaration was written:
  // what the declaration raises (its annotation's check, a test's truthiness,
  // a pattern's mismatch) reports at its `let`, as a plain fn's does.
  auto drop_keywords = [&](const peg::Ast& decl, size_t first, size_t len,
                           std::string text) {
    const auto& kw = decl.nodes[0]->token.empty() ? *decl.nodes[1]
                                                  : *decl.nodes[0];
    out.push_back({at(kw), first + len - at(kw), std::move(text)});
  };
  // A store a slotted variable refuses (PromotedLocals::immutable_write) is
  // left to the compiler. The store `stmt` runs in a block where each slotted
  // name among `targets` is a local of that name again: a `let` for one that
  // refuses, so the store raises as in any fn (after the right-hand side, at
  // the target, under the same message), a `mut` copied back on the way out
  // for one that takes it. Where the store is an expression the block is an
  // `if`'s arm, which has its value. A compound store reads its target, so the
  // local starts from that read (PromotedLocals::read), standing at the
  // statement. Called once the edits under `stmt` are in: a store in its
  // right-hand side ends where it does, and closes first.
  auto as_locals = [&](const peg::Ast& stmt,
                       const std::vector<const peg::Ast*>& targets,
                       const peg::Ast& rhs, bool compound = false) {
    bool is_stmt = is_statement_site(site);
    std::string head = is_stmt ? "{ " : "(if true { ";
    std::set<const PromotedLocals::Slot*> seen;
    for (const auto* t : targets) {
      const auto* s = promoted.slot(*t);
      if (!s || !seen.insert(s).second) continue;
      head += promoted.immutable_write(*t)
                  ? std::format("let {} = {}; ", t->token,
                                compound ? promoted.read(*t) : s->place())
                  : std::format("mut {0} = {1}; defer {{ {1} = {0} }}; ",
                                t->token, s->place());
    }
    size_t at_stmt = written_at(stmt, src);
    out.push_back({at_stmt, 0, MappedSource::standing_for(head, src, at_stmt)});
    out.push_back({rhs.position + rhs.length, 0, is_stmt ? " }" : " })"});
  };
  auto refuses = [&](const std::vector<const peg::Ast*>& targets) {
    return std::any_of(targets.begin(), targets.end(), [&](const peg::Ast* t) {
      return promoted.immutable_write(*t);
    });
  };
  // Everything under `stmt` but `targets` moves to its slot.
  auto rewrite_but = [&](const peg::Ast& stmt,
                         const std::vector<const peg::Ast*>& targets) {
    for (const auto& c : stmt.nodes)
      if (std::find(targets.begin(), targets.end(), c.get()) == targets.end())
        collect_promoted_edits(*c, src, promoted, out, EditSite::Expr);
  };
  if (n.tag == "IDENTIFIER"_) {
    if (n.original_tag != "DOT"_ && n.original_tag != "SAFE_DOT"_ &&
        is_promoted(n))
      out.push_back({at(n), n.token.size(), promoted.reference(n)});
    return;
  }
  if (n.tag == "ASSIGNMENT"_) {
    auto av = view_assignment(n);
    const auto* t = assign_name_target(n, av);
    if ((av.is_let || av.is_mut) && t && is_promoted(*t)) {
      drop_keywords(n, at(*t), t->token.size(), promoted.reference(*t));
      rewrite_but(n, {t});
      return;
    }
    if (t && refuses({t})) {
      // A compound store a closure makes asks after its right-hand side
      // whether the target is declared, as a plain fn's does: the right-hand
      // side passes through the check (`??=` reads first, as it is written).
      bool ask_after = av.compound && av.op_base != "??" &&
                       promoted.read_raises(*t);
      if (ask_after)
        out.push_back({av.rhs->position, 0,
                       MappedSource::standing_for("__bound_in((", src, at(*t))});
      rewrite_but(n, {t});
      if (ask_after)
        out.push_back({av.rhs->position + av.rhs->length, 0,
                       std::format("), {}, \"{}\")",
                                   promoted.slot(*t)->place(), t->token)});
      as_locals(n, {t}, *av.rhs, av.compound && !ask_after);
      return;
    }
    if (av.compound && t && is_promoted(*t)) {
      out.push_back({at(*t), t->token.size(), promoted.compound_target(*t)});
      rewrite_but(n, {t});
      return;
    }
  } else if (n.tag == "PLACE_ASSIGN"_) {
    // A name named as a variable is written as one, and checks itself.
    std::vector<const peg::Ast*> names;
    for_each_place_target(
        n, [](const peg::Ast&) {}, [&](const peg::Ast& name) {
          if (!promoted.named_as_variable(name)) names.push_back(&name);
        });
    if (refuses(names)) {
      rewrite_but(n, names);
      as_locals(n, names, *n.nodes.back());
      return;
    }
  } else if (n.tag == "DESTRUCTURE_ASSIGN"_) {
    auto dv = view_destructure(n);
    const auto& pat = *dv.pattern;
    bool any = false, all = true;
    std::vector<const peg::Ast*> leaves;
    for_each_pattern_leaf(pat, [&](const peg::Ast& id, bool) {
      bool moved = is_promoted(id);
      any = any || moved;
      all = all && moved;
      leaves.push_back(&id);
    });
    // Each leaf is written through its target (PromotedLocals::reference),
    // which refuses a store the variable does: a flat tuple's directly, any
    // other pattern's by a copy after it.
    bool flat = all && is_flat_tuple_pattern(pat);
    if (any && flat) {
      // Dropping the keyword leaves the PLACE_ASSIGN `(<slot>, <slot>) = …`.
      if (dv.declares) drop_keywords(n, pat.position, 1, "(");
    } else if (any) {
      // A destructuring is worth its right-hand side, which the copies after
      // it would replace as the block's value where it is the block's last
      // statement: there the side is held in a temporary that is named last.
      // Anywhere else nothing reads the value, and the side goes when the
      // statement ends, as a plain fn's does. One inside an expression is the
      // last of a block written for it, an `if`'s arm. The right-hand side's
      // own edits go in first, so a store in it closes before the copies open.
      MappedSource tail;
      std::string held;
      if (site == EditSite::Expr)
        out.push_back({written_at(n, src), 0, "(if true { "});
      if (site == EditSite::Expr || site == EditSite::Tail) {
        held = std::format("_g_dv{}", pat.position);
        out.push_back({dv.rhs->position, 0, std::format("({} = ", held)});
        tail += ")";
      }
      collect_promoted_edits(*dv.rhs, src, promoted, out, EditSite::Expr);
      tail += rename_pattern_leaves(pat, src, promoted, out,
                                    site == EditSite::InitBinding ? "," : ";",
                                    written_at(n, src));
      if (!held.empty()) tail += "; " + held;
      if (site == EditSite::Expr) tail += " })";
      out.push_back({dv.rhs->position + dv.rhs->length, 0, std::move(tail)});
      return;
    }
  } else if (n.tag == "OBJECT_PROPERTY"_ && n.nodes.size() == 2 &&
             is_promoted(*n.nodes[1])) {
    const auto& key = *n.nodes[1];
    out.push_back({at(key) + key.token.size(), 0,
                   MappedSource::standing_for(": " + promoted.reference(key),
                                              src, at(key))});
    return;
  } else if (n.tag == "KWARG"_ && is_promoted(*n.nodes[1]) &&
             n.nodes[0]->token.data() == n.nodes[1]->token.data()) {
    // `f(x:)` (desugar_kwarg_shorthand): the value is the label's own token,
    // so like `{x}` it keeps its key and gains the value, after the `:` the
    // node's span ends on.
    const auto& key = *n.nodes[1];
    out.push_back({n.position + n.length, 0,
                   MappedSource::standing_for(" " + promoted.reference(key), src,
                                              at(key))});
    return;
  } else if (auto pv = view_postfix_if(n);
             pv && pv->stmt->tag == "DESTRUCTURE_ASSIGN"_) {
    // `<destructure> if c`, whose source still reads that way: the copies
    // must stay under the condition, so it is written as the IF it is.
    const auto& base = *pv->stmt;
    std::vector<SourceEdit> inner;
    collect_promoted_edits(
        base, src, promoted, inner,
        site == EditSite::Tail ? EditSite::Tail : EditSite::Stmt);
    if (!inner.empty()) {
      out.push_back({base.position, 0,
                     "if " + rewrite_locals_to_self(*n.nodes[0], src, promoted) +
                         " { "});
      out.insert(out.end(), inner.begin(), inner.end());
      size_t base_end = base.position + base.length;
      out.push_back({base_end, written_end(n) - base_end, " }"});
      return;
    }
  }
  // UFCS looks a call's method name up where the call is written, so a call
  // naming a slotted `f` runs where `f` is a local again (its slot's value
  // unchecked: a candidate that is not there yet is no candidate).
  std::string binds;
  if (n.tag == "CALL"_) {
    std::set<std::string_view> seen;
    for (const auto& m : n.nodes)
      if (const auto* s = promoted.method_slot(*m);
          s && seen.insert(m->token).second)
        binds += std::format("let {} = {}; ", m->token, s->place());
    if (!binds.empty())  // the receiver opens it: a CALL is written at `(`
      out.push_back({n.nodes.front()->position, 0,
                     standing_at("(if true { " + binds, n, src)});
  }
  for (size_t i = 0; i < n.nodes.size(); i++) {
    const auto& c = *n.nodes[i];
    if (c.path != n.path) {
      throw CulebraError(
          "InternalError",
          "locals rewrite reached a subtree lowered from another fragment",
          static_cast<long>(c.line), static_cast<long>(c.column));
    }
    if (is_label_position(n, i)) continue;
    collect_promoted_edits(c, src, promoted, out, child_site(n, i, site));
  }
  if (!binds.empty()) out.push_back({written_end(n), 0, " })"});
}

// `n`'s source from `src` with every promoted local moved to its slot (see
// collect_promoted_edits). A promoted local stays a plain variable: reading
// one hands back the value and calling one passes no receiver, though both are
// spelled `self.<name>` now — both backends check the slot's owner
// (culebra::is_lowered_state_class), the one place that sees every spelling.
// `site` is where `n` itself sits (see EditSite); `edits` are the caller's
// own, applied along with the rewrite (ahead of any at the same offset).
inline MappedSource rewrite_locals_to_self(const peg::Ast& n,
                                           const std::string& src,
                                           const PromotedLocals& promoted,
                                           EditSite site,
                                           std::vector<SourceEdit> edits) {
  using namespace peg::udl;
  // The `!c` that `unless c` runs has no source of its own (see
  // make_postfix_if): it is written around `c`, standing where the
  // synthesized `!` does.
  if (n.original_tag == "STMT_MODIFIER_UNLESS"_) {
    const auto& c = *n.nodes[1];
    return standing_at("!(", n, src) +
           rewrite_locals_to_self(c, src, promoted, EditSite::Expr,
                                  std::move(edits)) +
           ")";
  }
  if (ast_source_slice(n, src).empty()) return {};
  collect_promoted_edits(n, src, promoted, edits, site);
  return rewrite_edits(n, src, std::move(edits));
}

// The [begin, end) offsets of a block's statements in `src`: its span inside
// the braces, or the whole span of a node without them (a STATEMENTS list).
inline std::pair<size_t, size_t> block_inner_span(const peg::Ast& block,
                                                  const std::string& src) {
  auto whole = ast_source_slice(block, src);
  size_t trim = whole.size() >= 2 && whole.front() == '{' && whole.back() == '}';
  return {block.position + trim, block.position + block.length - trim};
}

// The same over a block's statements: its source inside the braces.
inline MappedSource rewrite_block_inner(const peg::Ast& block,
                                        const std::string& src,
                                        const PromotedLocals& promoted,
                                        std::vector<SourceEdit> edits = {}) {
  collect_promoted_edits(block, src, promoted, edits, EditSite::Stmt);
  auto [begin, end] = block_inner_span(block, src);
  return splice_source(src, begin, end, std::move(edits),
                       static_cast<long>(block.line),
                       static_cast<long>(block.column));
}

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

// The parameters of a PARAMETERS node declared `mut`.
inline std::vector<std::string_view> collect_mut_param_names(
    const peg::Ast& params_ast) {
  std::vector<std::string_view> names;
  for (const auto& pn : params_ast.nodes) {
    if (is_kw_only_sep(*pn) || is_kwargs_rest(*pn)) continue;
    if (auto pv = view_parameter(*pn); pv.is_mut) names.push_back(pv.name);
  }
  return names;
}

// Where a lowering walks: the root, the nodes from it down to the one being
// walked, and the names visible around the root. A body to lower is resolved
// under the names visible where it stands (PromotedLocals), which the root's
// own resolution says; the root is resolved the first time one is asked for,
// so a program with no effect pays nothing.
struct Surroundings {
  const peg::Ast* root = nullptr;
  std::vector<std::string> around;
  std::vector<const peg::Ast*> path;
  // The root's resolution, shared by the copies of one walk (a lowerer handed
  // a subtree of another buffer walks on with a copy).
  std::shared_ptr<std::optional<resolve::Resolution>> resolved =
      std::make_shared<std::optional<resolve::Resolution>>();

  // `ast`'s children, each replaced by `f` of it, with `ast` on the path
  // meanwhile.
  template <typename F>
  void walk_children(peg::Ast& ast, F&& f) {
    path.push_back(&ast);
    for (auto& c : ast.nodes) c = f(c);
    path.pop_back();
  }

  // The names visible where the walk stands: those of the innermost scope
  // the path is in, and of every scope around it.
  std::vector<std::string> visible() const {
    std::vector<std::string> out;
    for_each_scope([&](const resolve::Scope& s) {
      for (const auto& [name, sym] : s.names) out.push_back(name);
      return false;
    });
    return out;
  }
  // Whether `name` is among them.
  bool sees(std::string_view name) const {
    return for_each_scope(
        [&](const resolve::Scope& s) { return s.names.contains(name); });
  }

 private:
  // `f` over the scopes the walk stands in, innermost first, until it
  // returns true (and then this does).
  template <typename F>
  bool for_each_scope(F&& f) const {
    if (!root)
      throw CulebraError("InternalError",
                         "a lowering asked what is visible without a root", 0, 0);
    if (!*resolved)
      resolved->emplace(
          resolve::resolve_module(*root, {}, lint::resolve_options(around)));
    const resolve::Resolution* res = &**resolved;
    size_t scope = 0;
    for (size_t i = path.size(); i-- > 0;) {
      auto it = res->body_scope.find(path[i]);
      if (it == res->body_scope.end()) {
        it = res->block_scope.find(path[i]);
        if (it == res->block_scope.end()) continue;
      }
      scope = it->second;
      break;
    }
    for (size_t s = scope; s != resolve::kNone; s = res->scopes[s].parent)
      if (f(res->scopes[s])) return true;
    return false;
  }
};

// Unwrap a STATEMENT wrapper down to the concrete tag (CLASS_DECL,
// WHILE, ASSIGNMENT, ...). AstOptimizer collapses most STATEMENTs
// already, but the wrapper survives for the choice-tagged variants.
inline const peg::Ast* unwrap_stmt(const peg::Ast* s) {
  using namespace peg::udl;
  if (s && s->tag == "STATEMENT"_ && !s->nodes.empty()) {
    return s->nodes[0].get();
  }
  return s;
}

// View the children of a fn body (BLOCK / STATEMENTS / single stmt) as
// a flat vector of statement-shaped nodes.
inline std::vector<const peg::Ast*> body_stmts(const peg::Ast& body) {
  using namespace peg::udl;
  std::vector<const peg::Ast*> out;
  if (body.tag == "STATEMENTS"_) {
    for (auto& c : body.nodes) out.push_back(c.get());
  } else {
    out.push_back(&body);
  }
  return out;
}

// Re-parse a `fn __wrapper__(...) { ... }` source fragment (registered for
// lifetime, see parse_registered_source) under `label` and return its
// MULTIFN_DECL.
inline std::shared_ptr<peg::Ast> parse_wrapper_fn(
    std::shared_ptr<std::string> synthesized, const char* label) {
  using namespace peg::udl;
  auto sub_ast = parse_registered_source(label, synthesized);
  if (!sub_ast) return nullptr;
  std::shared_ptr<peg::Ast> wrapper_fn;
  std::function<void(std::shared_ptr<peg::Ast>)> walk =
      [&](std::shared_ptr<peg::Ast> n) {
        if (wrapper_fn) return;
        if (n->tag == "MULTIFN_DECL"_) { wrapper_fn = n; return; }
        for (auto& c : n->nodes) walk(c);
      };
  walk(sub_ast);
  return wrapper_fn;
}

// The first break/continue in `node` that targets an *enclosing* loop (i.e.
// not nested inside a while/for within `node`), or the first return, else
// nullptr. Such statements can't be emitted verbatim into the dispatch loop —
// break/continue/return must become state jumps. A self-contained inner loop
// with its own internal break stays verbatim-safe (the break binds to that
// real inner loop). Stops where control has a frame of its own: a function or
// a method (opens_own_body), a nested `handle` (its body a computation of its
// own, its clauses functions) and a `defer` (whose `return` ends the defer).
//
// `open` is the labels of the loops within `node` that enclose the walk,
// innermost last (empty for an unlabelled one), so a labelled break escapes
// exactly when no loop inside `node` carries its label — `break outer` inside
// a nested loop is escaping even though its depth is not 0.
inline const peg::Ast* escaping_loop_ctrl(const peg::Ast& node,
                                          std::vector<std::string_view>& open) {
  using namespace peg::udl;
  if (opens_own_body(node) || node.tag == "HANDLE"_ || node.tag == "DEFER"_)
    return nullptr;
  if (node.tag == "RETURN"_) return &node;
  if (node.tag == "BREAK"_ || node.tag == "CONTINUE"_) {
    auto label = culebra::break_label_of(node);
    bool escapes = label.empty()
                       ? open.empty()
                       : std::find(open.begin(), open.end(), label) == open.end();
    return escapes ? &node : nullptr;
  }
  bool is_loop = node.tag == "WHILE"_ || node.tag == "FOR"_;
  const peg::Ast* label = is_loop ? culebra::loop_label_of(node) : nullptr;
  for (auto& c : node.nodes) {
    // A loop body is one level deeper (its break/continue are bound here); but
    // a trailing `nobreak { … }` runs *outside* the loop, so its break/continue
    // escape to an enclosing loop — walk it at the current depth.
    if (!is_loop || c->tag == "NOBREAK_CLAUSE"_) {
      if (const auto* e = escaping_loop_ctrl(*c, open)) return e;
      continue;
    }
    open.push_back(label ? label->token : std::string_view{});
    const auto* escapes = escaping_loop_ctrl(*c, open);
    open.pop_back();
    if (escapes) return escapes;
  }
  return nullptr;
}

inline const peg::Ast* first_escaping_loop_ctrl(const peg::Ast& node) {
  std::vector<std::string_view> open;
  return escaping_loop_ctrl(node, open);
}
// The keyword of a statement first_escaping_loop_ctrl found.
inline std::string_view loop_ctrl_keyword(const peg::Ast& ctrl) {
  using namespace peg::udl;
  return ctrl.tag == "RETURN"_  ? "return"
         : ctrl.tag == "BREAK"_ ? "break"
                                : "continue";
}
inline bool has_escaping_loop_ctrl(const peg::Ast& node) {
  return first_escaping_loop_ctrl(node) != nullptr;
}

// One enclosing CPS-managed loop: its header and exit states, how many scopes
// are open at both, and the label it carries (empty when unlabelled).
struct CpsLoop {
  int header;
  int exit;
  size_t scopes;
  std::string label;
};

// The enclosing loop a break/continue targets, innermost last, or nullptr
// when its label names none (which `has_escaping_loop_ctrl` should already
// have kept out of a CPS-managed body — failing closed rather than
// mis-jumping).
inline const CpsLoop* target_loop(const std::vector<CpsLoop>& stack,
                                  const peg::Ast& node) {
  if (stack.empty()) return nullptr;
  auto label = culebra::break_label_of(node);
  if (label.empty()) return &stack.back();
  for (auto it = stack.rbegin(); it != stack.rend(); ++it)
    if (it->label == label) return &*it;
  return nullptr;
}

}  // namespace culebra
