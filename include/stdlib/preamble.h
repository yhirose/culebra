#pragma once

// The lazy-stdlib preamble machinery: the embedded culebra-source modules
// (stdlib_preambles.gen.h), the builder-wrapping that registers them per
// Runtime, the AST token scan that decides which modules a program names,
// and splice_stdlib_preamble — the compiled lanes' way of putting those
// builders ahead of every program. Engine-neutral (pure AST/string work;
// no Value / Environment / JitValue), moved verbatim from the old stdlib
// binding header (Phase 4 B7-b); the engines and vm::Session splice or
// diff the sources from here.

#include <frontend/module_loader.h>  // LoadedModule, kStdlibPreamblePath
#include <frontend/parser.h>         // parse_with_transforms, peg::Ast
#include <base/shared.h>  // LazyFnGroup, BuiltinTraitUnit, trim_ascii
#include <interop/wrap_registry.h>  // wrapped_class_names
#include <stdlib/preamble_ast.h>     // AstData, instantiate_ast

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace culebra {

// Embedded culebra source for stdlib modules that are easier to express
// in culebra than in C++. `environment()` registers each of them lazily;
// the JIT/AOT path registers a builder for it instead (see
// splice_stdlib_preamble).
//
// `Time` — Instant / Duration classes wrapping `_Time` primitives.
// Operator overloads (`__add__` / `__sub__` / `__mul__` / `__div__`
// / `__neg__` / `__lt__` / `__le__` / `__eq__`) give natural
// timestamp arithmetic.
//
// The module bodies live in src/preambles/*.cul (the editable source of
// truth); misc/gen_preambles.sh embeds each as a <NAME>_MODULE_SOURCE
// constant in the generated header below (run `just gen-preambles`; CI
// checks they're in sync). The per-module notes here and below document
// those sources.
#include "stdlib/preambles.gen.h"

// `Term` — terminal-control / TUI primitives layered on the `_Term`
// native helpers (raw mode / size / key read / flush). Provides ANSI
// colour + escape builders (pure strings), a buffered `Screen` for
// flicker-free frames, normalized key names, and `Term.app` — a render
// loop wrapper that enters raw mode + the alternate screen and restores
// the terminal on scope exit (normal return, exception, or Ctrl+C) via
// `defer`. Written as culebra source so it is automatically symmetric
// across interp / JIT / AOT. A C++ raw string so culebra's `\x1b`
// escapes pass through verbatim.

// `Args` — declarative CLI argument parser. Spec is a culebra
// Object listing positionals + options + subcommands; `Args.parse`
// returns an Object with parsed fields, prints help on `--help`,
// and reports errors with `Sys.exit(2)`. `try_parse` raises
// `ArgParseError` (and throws `{kind: "ArgParseHelp", help}` for `--help`)
// for programmatic control.

// Matcher family — `assert_true` / `assert_false` / `assert_eq` /
// `assert_ne` / `assert_lt` / `assert_le` / `assert_gt` / `assert_ge` /
// `assert_throws` / `assert_close`. Authored in culebra so all 3
// backends (interp/JIT/AOT) share one implementation: the `==` / `<`
// operators here dispatch through `__eq__` / `__lt__` on class
// instances, matching the operator semantics each backend already
// implements. `assert` itself is not in culebra — production code uses
// `if (!cond) throw {kind: "AssertionError", ...}` (Go / Ruby style).

// `Regex` — the user-facing object API over the native `_Regex` primitives
// (the `_Time` / `Time` split). `Regex.compile(pat, flags?)` returns a Regex
// instance whose methods delegate to `_Regex`; flags ("i"/"m"/"s") are folded
// into the pattern as an inline `(?…)` group. Patterns are best written as
// single-quoted raw strings ('\d+'). A Match is a data object
// { value, start, end, groups: [Group|nil], named: {name: Group} }; no-match nil.

// `s.replace(pat, repl)` (UFCS over this free function) — replace every
// occurrence and return a new String, so transforms chain:
//   text.replace(re'\s+', " ").replace("，", "、")...
// `pat` String -> literal replace (split/join); `pat` a compiled Regex ->
// regex replace (so `repl` may be a `$1`/`$<name>` template or a
// `fn (Match) -> String` callback, via the Regex's own `replace_all`).
// All-occurrences semantics match Python's `str.replace`.

// `Log` — leveled, structured logging to stderr, built on `_Time` (timestamp),
// `IO.eprint` (sink), `JSON.stringify` (json format), and `Sys.env`. Levels
// debug<info<warn<error; the threshold ($LOG_LEVEL or set_level, default info)
// filters. `Log.{level}(msg, fields={})` emits `msg` plus the structured
// fields; `Log.with(fields)` returns a child logger that binds those fields
// into every record (request-scoped context). Format ($LOG_FORMAT or
// set_format, default "text", or "json" for JSON Lines); the text level is
// colored when stderr is a tty.

// JIT/AOT only: rewrite a lazy source module so the entry module registers a
// captureless builder thunk instead of materializing a top-level slot.
//
// interp binds these culebra-source modules lazily (initialize_lazy) and
// re-resolves them per environment, so a closure shipped to another isolate is
// rebuilt there from the same source and never carries the module Object's
// native members (which aren't Sendable). The JIT can't carry the built Object
// either, so it drops the public slot and routes every reference — main and
// child — through namespace_get + the builder registry (one instance per
// Runtime). The builder is the whole module wrapped in a thunk
// `fn(){ <module body>; _x_module() }`, which is captureless: it references
// only builtins (resolved per-Runtime via namespace_get) plus its own nested
// helpers/classes, so namespace_get can rebuild + invoke it on any Runtime —
// exactly how run_isolate_child_jit rebuilds a user closure from a shared
// fn_ptr. The trailing public binding `let X = _x_module()` becomes the thunk's
// result expression `_x_module()`.
inline std::string _wrap_lazy_ns_module(std::string_view src, const char* pub,
                                        const char* builder) {
  std::string s(src);
  std::string bind = std::string("let ") + pub + " = " + builder + "()";
  auto pos = s.find(bind);
  // Every namespace module ends with its public binding; a miss means the
  // source shape changed (the JIT would silently lose the module). Assert so a
  // source edit that drops/renames the binding is caught in a dev build.
  assert(pos != std::string::npos &&
         "lazy-ns module is missing its `let X = _x_module()` public binding");
  if (pos != std::string::npos)
    s.replace(pos, bind.size(), std::string(builder) + "()");
  return "_lazy_ns_register(\"" + std::string(pub) + "\", fn(){ " + s + " });";
}

// The culebra-source stdlib modules whose public binding is a namespace
// object: public name, source, and the builder its last statement calls.
// One list for both backends — the interp's lazy bindings and the JIT/AOT
// builder registrations read it — so a module added to one cannot go missing
// from the other.
// `needs`: the other modules of this list its code names. A program gets the
// modules it names, and each of those brings its needs with it;
// culebra_preamble_cc refuses to bake a module that names one it does not
// list here.
struct LazyNsModule {
  const char* name;
  const char* source;
  const char* builder;
  std::span<const std::string_view> needs = {};
};

// Synth builds its sounds as Audio.Graphs, and waits for them on Time.
inline constexpr std::string_view kSynthNeeds[] = {"Audio", "Time"};

inline std::span<const LazyNsModule> lazy_ns_modules() {
  static constexpr LazyNsModule kModules[] = {
      {"Time", TIME_MODULE_SOURCE, "_time_module"},
      {"Term", TERM_MODULE_SOURCE, "_term_module"},
      {"Canvas", CANVAS_MODULE_SOURCE, "_canvas_module"},
      {"Audio", AUDIO_MODULE_SOURCE, "_audio_module"},
      // Songs in the Kauai language, played on the Audio runtime (_Audio):
      // a namespace of its own, so a program that only plays tones does
      // not read its 3000 lines.
      {"Kauai", KAUAI_MODULE_SOURCE, "_kauai_module"},
      // Sound written as an expression, built as an Audio.Graph when it
      // renders or plays.
      {"Synth", SYNTH_MODULE_SOURCE, "_synth_module", kSynthNeeds},
      {"MIDI", MIDI_MODULE_SOURCE, "_midi_module"},
      {"Args", ARGS_MODULE_SOURCE, "_args_module"},
      {"Regex", REGEX_MODULE_SOURCE, "_regex_module"},
      {"PEG", PEG_MODULE_SOURCE, "_peg_module"},
      {"FST", FST_MODULE_SOURCE, "_fst_module"},
      {"Log", LOG_MODULE_SOURCE, "_log_module"},
      {"Path", PATH_MODULE_SOURCE, "_path_module"},
      {"Vector2", VECTOR2_MODULE_SOURCE, "_vector2_module"},
      {"Vector3", VECTOR3_MODULE_SOURCE, "_vector3_module"},
      {"Deque", DEQUE_MODULE_SOURCE, "_deque_module"},
      {"PriorityQueue", PRIORITY_QUEUE_MODULE_SOURCE,
       "_priority_queue_module"},
      {"StateMachine", STATE_MACHINE_MODULE_SOURCE, "_state_machine_module"},
      {"Dir", DIR_MODULE_SOURCE, "_dir_module"},
      // Algebraic-effects runtime. The transform has already lowered every
      // effect construct into `__Eff.*` calls by the time we see the AST, so
      // that one token is the exact marker (see effects_transform.h).
      {"__Eff", EFFECTS_MODULE_SOURCE, "_eff_module"},
#if defined(CULEBRA_HTTP_ENABLED)
      // Written over Http, so only where Http is built in.
      {"LLM", LLM_MODULE_SOURCE, "_llm_module"},
#endif
#ifdef CULEBRA_ENABLE_WEBVIEW
      // `Desktop.run` facade — only when the Webview namespace it drives is
      // built in.
      {"Desktop", DESKTOP_MODULE_SOURCE, "_desktop_module"},
#endif
  };
  return kModules;
}

// The source backing a bare-function group (see LazyFnGroup in shared.h).
inline std::string_view lazy_fn_group_source(std::string_view group) {
  if (group == "__Matchers") return MATCHERS_MODULE_SOURCE;
  if (group == kStringFnsGroup) return STRING_FNS_MODULE_SOURCE;
  return {};
}

// JIT/AOT only: give a bare-function module the same lazy builder a namespace
// module gets, by appending an Object literal that exposes its functions as
// members. A bare `assert_eq` then resolves to that Object's member — one
// closure per Runtime, reached identically from every module — where the
// interp resolves the same source's `let` into the one global environment.
inline std::string _wrap_lazy_fn_group(const LazyFnGroup& g) {
  // Trimmed because the members literal is appended as a further statement:
  // the `;` separator must not land after the source's trailing newline.
  auto src = trim_ascii(lazy_fn_group_source(g.name));
  // A group declared in shared.h with no source here would register a builder
  // that binds nothing, and every one of its names would raise NameError under
  // the JIT while the interp resolved them fine.
  assert(!src.empty() && "bare-function group has no source module");
  std::string members;
  for (auto m : g.members) {
    if (!members.empty()) members += ", ";
    members += std::string(m) + ": " + std::string(m);
  }
  return "_lazy_ns_register(\"" + std::string(g.name) + "\", fn(){ " +
         std::string(src) + "; {" + members + "} });";
}

// A token whose text is a literal's (a string, a format spec, a regex body)
// rather than the program's own names.
inline bool _token_is_literal_text(const peg::Ast& ast) {
  using namespace peg::udl;
  switch (ast.tag) {
    case "STRING"_: case "INTERPOLATED_CONTENT"_: case "TRIPLE_CONTENT"_:
    case "SPEC_TEXT"_: case "REGEX_CONTENT_SQ"_: case "REGEX_CONTENT_DQ"_:
    case "REGEX_CONTENT_BT"_: case "REGEX_FLAGS"_:
      return true;
    default:
      return false;
  }
}

// Every token the parsed program carries, and each name inside one that
// holds several: a type or a declaration head with its bounds and
// supertraits is captured whole (`String | Dir`, `same<T: Eq>`, `Ord: Eq`),
// and a name in it is as much the program's as a bare one. Comments and
// whitespace are gone by this point, and a token is a whole lexeme — which
// is what makes the module selection below name-exact instead of
// substring-based. A literal's text stays whole: a word in a string names
// nothing.
inline void collect_ast_tokens(const peg::Ast& ast,
                               std::unordered_set<std::string_view>& out) {
  if (!ast.is_token) {
    for (const auto& n : ast.nodes) collect_ast_tokens(*n, out);
    return;
  }
  std::string_view t = ast.token;
  if (t.empty()) return;
  out.insert(t);
  if (_token_is_literal_text(ast)) return;
  auto is_ident = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
  };
  if (std::ranges::all_of(t, is_ident)) return;
  for (size_t i = 0; i < t.size();) {
    size_t j = i;
    while (j < t.size() && is_ident(t[j])) j++;
    if (j > i) out.insert(t.substr(i, j - i));
    i = j + 1;
  }
}

// Does the list already carry the `<stdlib>` module the splice puts in front?
inline bool stdlib_spliced(const std::vector<LoadedModule>& modules) {
  return !modules.empty() && modules.front().abs_path == kStdlibPreamblePath;
}

// The tokens of the program's own modules — every one but a spliced
// `<stdlib>` — which is what the stdlib selection reads.
inline std::unordered_set<std::string_view> program_tokens(
    const std::vector<LoadedModule>& modules) {
  std::unordered_set<std::string_view> names;
  for (size_t i = stdlib_spliced(modules) ? 1 : 0; i < modules.size(); ++i) {
    if (modules[i].ast) collect_ast_tokens(*modules[i].ast, names);
    names.insert(modules[i].reached_names.begin(),
                 modules[i].reached_names.end());
  }
  return names;
}

// The JIT/AOT stdlib preamble: `_lazy_ns_register("Ns", fn(){...})`
// statements, one per stdlib module the program names. They are pure runtime
// side effects with no scope bindings, so they run once in their own module
// ahead of every other one, and every reference — in any module, from any
// closure — resolves through the builder registry to a single instance per
// Runtime. That is what makes the JIT match the interp, which binds each
// stdlib module once in the global environment every module can see.
// Which stdlib modules a token set names. The one place that rule lives:
// the preamble source, what a session has registered, and the baked/
// unbaked split all read it, so they cannot disagree about what a program
// pulled in. Matching the parsed token set rather than the raw source keeps
// a mention in a comment — or a longer identifier that merely contains the
// name — from inlining a whole module: "Terminal" in a comment used to pull
// in Term, and `side_effect` the effects runtime, each about a second of JIT
// compile for nothing. A `re'...'` / `re"..."` / `` re`...` `` regex literal
// desugars to `Regex.compile(...)` in the parser, so it shows up as a plain
// `Regex` token and needs no extra marker. Bare-function modules come in
// whole: naming any one member pulls in its group, since they share a source
// (one `assert_*` brings the family, as on the interp side, where
// initialize_lazy_group binds all ten at once).
//
// A built-in trait unit (shared.h) comes in where a default of it can run.
// Naming the trait always counts, and so does naming a default the program
// calls (`called`). A default the library calls (`library_calls`, Dir's
// `files`) runs on any value that conforms, so for such a unit it counts
// where one can exist: the program names every method the trait requires —
// a class of its own that defines them — or a wrapped class has them all.
// That last is read off the registry, not the text: a wrapped method can
// return a handle of a class whose namespace the program never names. A name
// computed at run time (`obj['n' + 'eq']`) is the one thing no rule sees.
inline bool builtin_trait_unit_selected(
    const BuiltinTraitUnit& u,
    const std::unordered_set<std::string_view>& names) {
  auto named = [&](std::string_view m) { return names.contains(m); };
  if (named(u.trait) || std::ranges::any_of(u.called, named)) return true;
  if (u.library_calls.empty()) return false;
  if (std::ranges::all_of(u.required, named)) return true;
  return std::ranges::any_of(wrapped_class_names(), [&](const auto& wc) {
    return std::ranges::all_of(u.required, [&](std::string_view m) {
      return std::ranges::find(wc.methods, m) != wc.methods.end();
    });
  });
}

struct StdlibSelection {
  std::vector<const BuiltinTraitUnit*> traits;
  std::vector<const LazyNsModule*> modules;
  std::vector<const LazyFnGroup*> groups;
};
inline StdlibSelection select_stdlib_modules(
    const std::unordered_set<std::string_view>& names) {
  StdlibSelection sel;
  for (const auto& u : builtin_trait_units())
    if (builtin_trait_unit_selected(u, names)) sel.traits.push_back(&u);
  // The modules named, with what they need, to a fixed point; listed in the
  // table's order, which is the order they register in.
  std::unordered_set<std::string_view> chosen;
  for (const auto& m : lazy_ns_modules())
    if (names.contains(m.name)) chosen.insert(m.name);
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& m : lazy_ns_modules())
      if (chosen.contains(m.name))
        for (auto need : m.needs) grew |= chosen.insert(need).second;
  }
  for (const auto& m : lazy_ns_modules())
    if (chosen.contains(m.name)) sel.modules.push_back(&m);
  for (const auto& g : lazy_fn_groups())
    if (std::any_of(g.members.begin(), g.members.end(),
                    [&](std::string_view n) { return names.contains(n); }))
      sel.groups.push_back(&g);
  return sel;
}

// Every name the two rules above read, in the tables' own (process-lifetime)
// spelling. What a session keeps of its inputs' tokens: a unit can be named
// across inputs (a method per line), and an embedding that runs input after
// input must not grow with every literal it ever saw. A rule that reads a
// new field reads it here too.
template <class F>
inline void for_each_stdlib_selection_name(F&& f) {
  for (const auto& u : builtin_trait_units()) {
    f(u.trait);
    for (auto m : u.called) f(m);
    if (!u.library_calls.empty())
      for (auto m : u.required) f(m);
  }
  for (const auto& m : lazy_ns_modules()) f(std::string_view(m.name));
  for (const auto& g : lazy_fn_groups())
    for (auto m : g.members) f(m);
}

// Every entry there is, for culebra_preamble_cc, which bakes each one.
inline StdlibSelection all_stdlib_entries() {
  StdlibSelection sel;
  for (const auto& u : builtin_trait_units()) sel.traits.push_back(&u);
  for (const auto& m : lazy_ns_modules()) sel.modules.push_back(&m);
  for (const auto& g : lazy_fn_groups()) sel.groups.push_back(&g);
  return sel;
}

// The registration source for one selected module — what the preamble is
// made of, one entry at a time (culebra_preamble_cc bakes exactly this).
inline std::string stdlib_module_source(const LazyNsModule& m) {
  return _wrap_lazy_ns_module(m.source, m.name, m.builder);
}
inline std::string stdlib_module_source(const LazyFnGroup& g) {
  return _wrap_lazy_fn_group(g);
}
inline std::string stdlib_module_source(const BuiltinTraitUnit& u) {
  return std::string(u.source);
}

// Every entry of a selection, in the order they register: the trait units
// first, as the core traits run ahead of the splice, then the namespace
// modules, then the bare-function groups. `f(name, source)` per entry, where
// `name` is the entry's (and its baked object's) and `source()` builds the
// registration text — on demand, so a baked entry's is never built.
template <class F>
inline void for_each_stdlib_entry(const StdlibSelection& sel, F&& f) {
  for (const auto* u : sel.traits)
    f(u->name, [u] { return stdlib_module_source(*u); });
  for (const auto* m : sel.modules)
    f(std::string_view(m->name), [m] { return stdlib_module_source(*m); });
  for (const auto* g : sel.groups)
    f(g->name, [g] { return stdlib_module_source(*g); });
}

// --- Baked preamble (the JIT/AOT lanes) -------------------------------------
//
// A stdlib module compiled into this binary at build time (CMake's
// culebra_preamble_cc step, src/preamble_cc.cc): the machine code the splice
// above would have lowered at every start-up, with an entry that performs
// the module's registration. A lowered program calls that entry instead of
// carrying the module — Args alone was 20k lines of IR and ~2 s of codegen
// per run — while the executor keeps compiling the spliced source, which is
// what the symmetry gate compares the baked code against. Only the driver
// carries a table (its generated baked_preambles.gen.cc, compiled under
// CULEBRA_HAS_BAKED_PREAMBLES): the list of what is baked, the anchor that
// keeps the objects in the driver, and the addresses the JIT defines the
// entries from (JIT::define_baked_preambles). Everyone else who reaches the
// lowering — the inner-loop driver (CULEBRA_DEV_NO_RT), a header-only
// embedder, culebra_preamble_cc itself — gets the empty one below and
// splices as before. CULEBRA_PREAMBLE_SOURCE=1 forces that for A/B measurements (read once at
// the resolver, beside the lane's own force_source, so one flag reaches the
// decision by one path).
struct BakedPreamble {
  const char* name;  // the registered name: `Time`, `__Matchers`, …
  void (*init)();    // baked_preamble_symbol(name): registers the builder
};
#ifdef CULEBRA_HAS_BAKED_PREAMBLES
std::span<const BakedPreamble> baked_preambles();
#else
inline std::span<const BakedPreamble> baked_preambles() { return {}; }
#endif

// The entry a baked module's object defines, spelled once — the lowering
// emits it, the tool names it, the gate greps it (ns_group_symbol's rule).
inline std::string baked_preamble_symbol(std::string_view name) {
  return "culebra_preamble_" + std::string(name);
}

inline const BakedPreamble* baked_preamble(std::string_view name) {
  for (const auto& b : baked_preambles())
    if (name == b.name) return &b;
  return nullptr;
}

// One entry of a `<stdlib>` module: its name and its registration source.
struct StdlibEntry {
  std::string_view name;
  std::string source;
};

inline std::vector<StdlibEntry> stdlib_entries_for(
    const std::unordered_set<std::string_view>& names) {
  std::vector<StdlibEntry> entries;
  for_each_stdlib_entry(select_stdlib_modules(names),
                        [&](std::string_view name, auto&& source) {
                          entries.push_back({name, source()});
                        });
  return entries;
}

// One entry parsed alone, as records — what the build bakes, and what an
// entry the binary did not bake is built from.
inline std::optional<FlatAst> parse_stdlib_entry(std::string source,
                                                 std::vector<std::string>& msgs) {
  auto ast = parse_with_transforms(kStdlibPreamblePath, source, msgs);
  if (!ast) return std::nullopt;
  auto flat = flatten_ast(*ast, source);
  if (!flat) msgs.push_back("<stdlib>: a module too large to record");
  return flat;
}

// The parsed AST of one entry alone, as records: baked into this binary at
// build time, or else parsed once per process — a module's synthesized
// tokens view the records' strings for as long as the module lives, which
// may be past the thread that built it (an embedder's session).
// CULEBRA_PREAMBLE_SOURCE=1, the lanes' A/B switch, takes the parse here too.
inline std::optional<AstData> stdlib_entry_ast(const StdlibEntry& e,
                                               std::vector<std::string>& msgs) {
  if (!std::getenv("CULEBRA_PREAMBLE_SOURCE"))
    if (const auto* b = baked_preamble_ast(e.name)) return b->data;
  static std::mutex mu;
  static std::unordered_map<std::string, FlatAst> parsed;
  std::lock_guard lock(mu);
  auto it = parsed.find(std::string(e.name));
  if (it == parsed.end()) {
    auto flat = parse_stdlib_entry(e.source, msgs);
    if (!flat) return std::nullopt;
    it = parsed.emplace(e.name, std::move(*flat)).first;
  }
  return it->second.data();
}

// The object literal a stdlib module's builder returns — its public members —
// wherever the module's statements sit: the source alone (the catalog reads
// that), or inside the registration wrapping it (the baked AST), or null when
// the builder ends with anything else (a class, a call).
inline const peg::Ast* namespace_module_object(const peg::Ast& node,
                                               std::string_view builder) {
  using namespace peg::udl;
  if (node.tag == "STATEMENTS"_) {
    const peg::Ast* body = nullptr;
    for (const auto& s : node.nodes) {
      if (s->tag == "ASSIGNMENT"_) {
        auto av = view_assignment(*s);
        const auto* t = assign_name_target(*s, av);
        if (t && t->token == builder && av.rhs->tag == "FUNCTION"_)
          body = view_function(*av.rhs).body.get();
      } else if (s->tag == "MULTIFN_DECL"_) {
        size_t i = first_non_decorator_index(*s);
        if (i < s->nodes.size() && s->nodes[i]->token == builder)
          body = s->nodes.back().get();
      }
    }
    if (body) {
      const peg::Ast* tail = body->tag == "STATEMENTS"_ && !body->nodes.empty()
                                 ? body->nodes.back().get()
                                 : body;
      return tail->tag == "OBJECT"_ ? tail : nullptr;
    }
  }
  for (const auto& n : node.nodes)
    if (const auto* o = namespace_module_object(*n, builder)) return o;
  return nullptr;
}

// What `let {*} = NS` takes from a stdlib namespace written in Culebra: the
// public members of the object its builder returns (a name, not starting
// with `_`, as the catalog lists them), read off the module's AST (baked, or
// parsed once) the first time a program takes them, and kept for the
// process — the parse's tokens view them. nullopt for a name no such module
// has, and for a module whose builder answers something else (a class) or
// spreads another object into its own. The module is read outside the lock
// (reading may parse it), and a read that comes back to a module it is
// already reading answers nullopt rather than wait on itself.
inline std::optional<std::span<const std::string_view>> lazy_namespace_members(
    std::string_view ns) {
  using namespace peg::udl;
  const LazyNsModule* mod = nullptr;
  for (const auto& m : lazy_ns_modules())
    if (ns == m.name) mod = &m;
  if (!mod) return std::nullopt;
  struct Members {
    bool closed = false;
    std::vector<std::string> names;
    std::vector<std::string_view> views;
  };
  auto answer = [](const Members& m)
      -> std::optional<std::span<const std::string_view>> {
    if (!m.closed) return std::nullopt;
    return std::span<const std::string_view>(m.views);
  };
  static std::mutex mu;
  static std::unordered_map<std::string_view, Members> known;
  {
    std::lock_guard lock(mu);
    if (auto it = known.find(mod->name); it != known.end())
      return answer(it->second);
  }
  thread_local std::set<std::string_view> reading;
  if (!reading.insert(mod->name).second) return std::nullopt;
  Members read;
  std::vector<std::string> msgs;
  std::string source = stdlib_module_source(*mod);
  if (auto data = stdlib_entry_ast({mod->name, source}, msgs)) {
    auto ast = instantiate_ast(*data, source, 0);
    if (const auto* object = namespace_module_object(*ast, mod->builder)) {
      read.closed = std::ranges::all_of(object->nodes, [](const auto& p) {
        return p->tag == "OBJECT_PROPERTY"_;
      });
      for (const auto& p : object->nodes) {
        if (p->tag != "OBJECT_PROPERTY"_) continue;
        auto key = view_object_property(*p).key;
        if (key->tag == "IDENTIFIER"_ && !key->token.starts_with("_"))
          read.names.emplace_back(key->token);
      }
    }
  }
  reading.erase(mod->name);
  std::lock_guard lock(mu);
  auto [it, fresh] = known.try_emplace(mod->name, std::move(read));
  if (fresh)
    for (const auto& n : it->second.names) it->second.views.push_back(n);
  return answer(it->second);
}

// Lets the parse expand `let {*} = NS` over the stdlib's namespaces. Each
// host calls it where it sets up the stdlib, before it parses a program (the
// CLI's main, Embed, the Playground); a parse without it refuses `{*}`.
inline void install_namespace_members() {
  namespace_members_hook = lazy_namespace_members;
}

// CULEBRA_CHECK_BAKED_AST=1: every entry this binary baked against its parse,
// and none missing where the build bakes (it bakes the ASTs beside the native
// objects). Losing the bake is silent otherwise — the executor just parses
// again — and a stale one would compile code the source no longer says. Read
// once, at the first `<stdlib>` module.
inline void check_baked_preamble_asts() {
  static const bool checked = [] {
    if (!std::getenv("CULEBRA_CHECK_BAKED_AST") || baked_preambles().empty())
      return true;
    auto fail = [](std::string_view what, std::string_view name) {
      std::fprintf(stderr, "baked stdlib AST: %.*s '%.*s'\n",
                   static_cast<int>(what.size()), what.data(),
                   static_cast<int>(name.size()), name.data());
      std::exit(1);
    };
    for_each_stdlib_entry(
        all_stdlib_entries(), [&](std::string_view name, auto&& source) {
          const auto* baked = baked_preamble_ast(name);
          if (!baked) fail("missing", name);
          std::vector<std::string> msgs;
          auto flat = parse_stdlib_entry(source(), msgs);
          if (!flat || !(flat->data() == baked->data))
            fail("differs from the parse of", name);
        });
    return true;
  }();
  (void)checked;
}

// The `<stdlib>` module of `entries`: each one's AST, built from its records
// at the offset its source takes in the module's, under one root as the
// parse of the concatenation would have them — the lines inside are each
// entry's own, as in the baked native objects; an error raised in the stdlib
// reports at the user's call into it anyway (is_library_path). Nullopt, with
// the parse messages, if an entry fails to parse — a build bug.
inline std::optional<LoadedModule> stdlib_module(
    const std::vector<StdlibEntry>& entries, std::vector<std::string>& msgs) {
  using namespace peg::udl;
  check_baked_preamble_asts();
  auto src = std::make_shared<std::string>();
  for (const auto& e : entries) src->append(e.source);
  std::vector<std::shared_ptr<peg::Ast>> statements;
  size_t offset = 0;
  for (const auto& e : entries) {
    auto data = stdlib_entry_ast(e, msgs);
    if (!data) return std::nullopt;
    auto ast = instantiate_ast(*data, *src, offset);
    offset += e.source.size();
    if (ast->tag == "STATEMENTS"_) {
      std::ranges::move(ast->nodes, std::back_inserter(statements));
    } else {
      // A lone statement the parse collapsed onto its root.
      ast->original_name = "STATEMENT";
      ast->original_tag = "STATEMENT"_;
      statements.push_back(std::move(ast));
    }
  }
  LoadedModule m;
  m.abs_path = kStdlibPreamblePath;
  if (statements.size() == 1) {
    m.ast = statements.front();
  } else {
    m.ast = std::make_shared<peg::Ast>(
        kStdlibPreamblePath, 1, 1, "STATEMENTS",
        std::vector<std::shared_ptr<peg::Ast>>{}, 0, src->size());
    m.ast->nodes = std::move(statements);
    for (auto& s : m.ast->nodes) s->parent = m.ast;
  }
  m.ast->original_name = "PROGRAM";
  m.ast->original_tag = "PROGRAM"_;
  m.source = std::move(src);
  return m;
}

// The core built-in traits (shared.h's builtin_traits_preamble) as a baked
// entry. They are not part of the splice — every program registers them,
// whatever it names — so they never reach `baked` through
// resolve_baked_preamble (a trait unit, which the splice selects, does), and
// a compiled lane would otherwise lower them as a prologue of its own in
// every program, reachable or not.
inline constexpr const char* kBuiltinTraitsBakedName = "__Traits";

// What a lane that calls baked entries runs first: the traits entry when
// this binary carries one, then the stdlib modules the splice took out. One
// helper so the JIT and AOT lanes cannot disagree about either half —
// `traits` is also what tells the compiler to leave the prologue out, and
// emitting the call without skipping the source would register twice.
// `force_source` is the caller's own reason to compile everything (a cross
// build links the user's archive); CULEBRA_PREAMBLE_SOURCE is the A/B flag
// plan_stdlib_preamble reads, honoured here so one run means one thing.
struct BakedEntries {
  std::vector<const BakedPreamble*> all;
  bool traits = false;
};
inline BakedEntries with_baked_traits(
    std::span<const BakedPreamble* const> stdlib, bool force_source = false) {
  BakedEntries e;
  const auto* t = (force_source || std::getenv("CULEBRA_PREAMBLE_SOURCE"))
                      ? nullptr
                      : baked_preamble(kBuiltinTraitsBakedName);
  e.traits = t != nullptr;
  e.all.reserve(stdlib.size() + (t ? 1 : 0));
  if (t) e.all.push_back(t);
  e.all.insert(e.all.end(), stdlib.begin(), stdlib.end());
  return e;
}

// The split a lane that can call the baked entries makes: the stdlib modules
// `names` pulls in, as the entries this binary baked plus the source of the
// rest — in the order stdlib_entries_for lists them, so the registrations
// still run in that order. The one place the split lives: the splice prunes with
// it (a lane that calls an entry must not also compile its source) and
// resolve_baked_preamble takes it back out of an already-spliced list, and
// they cannot disagree about what a program pulled in. Everything stays
// source where there is nothing to call — a header-only embedder, a
// CULEBRA_DEV_NO_RT driver — or where an A/B run asked for the splice.
struct StdlibPlan {
  std::vector<const BakedPreamble*> baked;
  std::vector<StdlibEntry> rest;
};
inline StdlibPlan plan_stdlib_preamble(
    const std::unordered_set<std::string_view>& names) {
  StdlibPlan p;
  if (baked_preambles().empty() || std::getenv("CULEBRA_PREAMBLE_SOURCE")) {
    p.rest = stdlib_entries_for(names);
    return p;
  }
  for_each_stdlib_entry(select_stdlib_modules(names),
                        [&](std::string_view name, auto&& source) {
                          if (auto* b = baked_preamble(name))
                            p.baked.push_back(b);
                          else
                            p.rest.push_back({name, source()});
                        });
  return p;
}

// JIT/AOT only: prepend the synthesized `<stdlib>` preamble module.
//
// The preamble registers the builders behind the helpers user code calls
// (assert_*, Time, …). The registrations are pure side effects with no scope
// bindings, so they run as their own module *ahead of every dependency* — a
// dependency's top-level `Canvas.rgba(...)` must find the builder already
// registered, and appending them to the entry module (which the loader
// schedules last) would run them too late for that. Every reference then
// resolves through the registry, so no module needs a copy of its own — the
// same reach the interpreter gets from its global environment.
// `baked`, when given, makes this a lane that calls the baked entries: they
// are collected there and their source is left out of the spliced module,
// so it is never parsed. That is the whole point of passing it — parsing the
// Args preamble alone costs ~19 ms, a fifth of a `--jit` start-up, for
// source the lane then drops (resolve_baked_preamble). A lane whose modules
// something else still reads — `culebra build`, whose namespace scan wants
// their AST — leaves it null and resolves later instead.
inline void splice_stdlib_preamble(
    std::vector<LoadedModule>& modules,
    std::vector<const BakedPreamble*>* baked = nullptr) {
  if (modules.empty()) return;
  // Scan every module, not just the entry: an imported module's `Canvas`
  // (or `Time`, ...) must pull that namespace's preamble in too, even when
  // the entry module never names it.
  auto names = program_tokens(modules);
  std::vector<StdlibEntry> entries;
  if (baked) {
    auto plan = plan_stdlib_preamble(names);
    *baked = std::move(plan.baked);
    entries = std::move(plan.rest);
  } else {
    entries = stdlib_entries_for(names);
  }
  if (entries.empty()) return;
  std::vector<std::string> msgs;
  auto pre = stdlib_module(entries, msgs);
  if (!pre) return;  // stdlib is trusted; a parse failure is a build bug
  modules.insert(modules.begin(), std::move(*pre));
}

// A module list as the lanes run it, the `<stdlib>` module in front when the
// program names any of it. A list that already carries it (the CLI's, the
// doctest runner's) passes through; an embedder's — a bare loader result, a
// single AST — is spliced here, as vm::Session::run_modules splices one for
// the executor, so the JIT entries see the same stdlib and built-in trait
// units the CLI does.
inline std::vector<LoadedModule> with_stdlib_preamble(
    std::vector<LoadedModule> modules) {
  if (!stdlib_spliced(modules)) splice_stdlib_preamble(modules);
  return modules;
}

// The lowering's view of a spliced module list: the `<stdlib>` module is
// replaced by one registering only the modules this binary has not baked
// (and dropped when that is none), and `baked` lists the entries the
// program calls first — where the spliced registrations used to run.
// `force_source` keeps the splice whole (a cross build links an archive
// that may not carry the objects).
struct BakedResolution {
  std::vector<LoadedModule> modules;
  std::vector<const BakedPreamble*> baked;
};
inline BakedResolution resolve_baked_preamble(
    const std::vector<LoadedModule>& modules, bool force_source) {
  BakedResolution r;
  r.modules = modules;
  // `force_source` is this lane's own reason to compile everything; the rest
  // only skips the scan below in the cases plan_stdlib_preamble would answer
  // "nothing baked" for anyway, so the two cannot disagree.
  if (force_source || baked_preambles().empty() ||
      std::getenv("CULEBRA_PREAMBLE_SOURCE") || !stdlib_spliced(modules))
    return r;
  // The same scan the splice made, over the same (user) modules: what the
  // program names decides what it registers, baked or not.
  auto plan = plan_stdlib_preamble(program_tokens(modules));
  if (plan.baked.empty()) return r;
  r.baked = std::move(plan.baked);
  if (plan.rest.empty()) {
    r.modules.erase(r.modules.begin());
    return r;
  }
  std::vector<std::string> msgs;
  auto rest = stdlib_module(plan.rest, msgs);
  if (!rest) {  // a build bug; keep the full splice rather than lose a module
    r.baked.clear();
    return r;  // r.modules is still the caller's list
  }
  r.modules.front() = std::move(*rest);
  return r;
}

// The compile-time face of the baked stdlib modules: the parsed registration
// source of every baked module that mentions `@value`. A lane that calls a
// baked entry never compiles that source, so without this the compiler never
// sees the module's `@value` class declarations — and the unbox splice
// (Compiler::postfix_value_class) can only fire on a declaration it holds.
// Parsed, never compiled or run: the baked entry still carries the module's
// code and registrations, this only restores what the splice would have seen
// (Compiler::register_stdlib_value_decls consumes the ASTs). The raw-source
// scan over-approximates — a mention in a comment costs one small module —
// but takes `@value` as a word, so a field like `@values` is not one.
inline bool _source_mentions_value_decorator(std::string_view src) {
  constexpr std::string_view kWord = "@value";
  for (size_t at = src.find(kWord); at != std::string_view::npos;
       at = src.find(kWord, at + 1)) {
    size_t end = at + kWord.size();
    if (end == src.size() ||
        !(std::isalnum(static_cast<unsigned char>(src[end])) || src[end] == '_'))
      return true;
  }
  return false;
}

inline std::vector<LoadedModule> parse_baked_value_decls(
    std::span<const BakedPreamble* const> baked) {
  std::vector<LoadedModule> decls;
  for (const auto* b : baked)
    for (const auto& m : lazy_ns_modules())
      if (std::string_view(m.name) == b->name &&
          _source_mentions_value_decorator(m.source)) {
        std::vector<std::string> msgs;
        // stdlib is trusted; a parse failure is a build bug
        if (auto d = stdlib_module({{m.name, stdlib_module_source(m)}}, msgs))
          decls.push_back(std::move(*d));
      }
  return decls;
}

}  // namespace culebra
