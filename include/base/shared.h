#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <new>
#include <numeric>
#include <csignal>
#include <cctype>
#include <clocale>
#include <mutex>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <climits>
#include <cstdlib>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <cstdio>    // Windows stdin fallback (read_stdin_*_interruptible)
#include <thread>    // SizedThread's Windows arm and its std::thread surface
#if !defined(_WIN32)
#include <unistd.h>   // read (interruptible stdin)
#include <poll.h>     // interruptible stdin (poll fd 0 between interrupt checks)
#include <pthread.h>  // SizedThread (explicit stack size)
#endif
#if defined(_WIN32)
#include <base/os_compat.h>  // <windows.h> (guarded)
#endif

#include <base/format.h>
#include <base/scalar_bytes.h>  // the fixed-width scalars' byte kinds
#include <base/exit_hooks.h>  // arm_exit_hook (install_console_utf8)
#include <base/root_guard.h>  // run_root (SizedThread's body)

#include <unicodelib_encodings.h>  // unicode::utf8::encode_codepoint

#include "base/exe_path.h"  // current_executable_path (Sys.executable)

namespace culebra {

// Names of value-type built-in methods (Array / String / Set / Tuple / Object-
// dict / Iterator / Tensor). These are dispatched inline by the JIT (no stored
// closure) and table-wrapped by the executor, so a BARE reference to one
// (`let m = [1,2].map`) is not a first-class value on either backend — both
// reject it (call it, or wrap it in a lambda). A user-defined property/method
// of the same name on an Object/class is found first and stays first-class, so
// this set is only consulted after the stored-property lookup misses.
//
// It is also the compile-time filter in front of the three cold diagnostics a
// built-in call owes (BareMethChk, and the arity and keyword arms of BArity):
// a name the tables implement but this set omits silently loses them. So the
// set has to hold every name in vm/vm.h's kSpecs, and every name here has to
// reach the differential corpus — tools/checks/check_difftest_coverage.sh
// gates both halves of that chain.
inline const std::unordered_set<std::string_view>& builtin_method_names() {
  static const std::unordered_set<std::string_view> kNames = {
      "size",       "empty",       "presence",   "push",       "pop",
      "reverse",
      "extend",     "insert",      "remove_at",
      "slice",      "join",        "index_of",   "contains",   "upper",
      "lower",
      "trim",       "tr",          "trim_start", "trim_end",   "split",
      "repeat",     "truncate",    "capitalize", "lines",      "to_string",
      "starts_with","ends_with",   "keys",       "values",     "has",
      "remove",     "get",         "get_or_put", "map",        "filter",
      "reduce",     "for_each",    "find",
      "any",        "all",         "flat_map",   "sort_by",    "sorted_by",
      "sort",       "sorted",
      "sum",        "product",     "min",        "max",        "collect",
      "min_by",     "max_by",     "to_set",     "to_object",  "group_by",
      "partition",
      "count",      "take",        "skip",       "take_while", "chain",
      "zip",        "enumerate",   "code_points","graphemes",  "words",
      "sentences",  "iter",
      "chunks",     "windows",     "skip_while", "first",      "last",
      "nth",        "position",    "flatten",    "scan",       "distinct",
      "tap",        "step_by",     "chunk_by",   "unzip",
      "bytes",
      "view",       "split_iter",  "shape",      "pow",        "transpose",
      "reshape",    "mean",        "argmax",     "to_array",   "dot",
      "linear_sigmoid", "clone",   "relu",       "sigmoid",    "softmax",
      "log",        "tanh",        "sin",        "cos",        "clamp",
      "gt",         "lt",          "ge",         "le",         "eq",
      "ne",         "permute",     "narrow",     "index_select",
      "unfold",     "pad",         "fold",       "rope",
      "softmax_cross_entropy", "causal_attention", "layer_norm",
      "add",
      "union",      "intersect",   "diff",       "sym_diff",   "subset",
      "superset",   "requires_grad","grad",      "backward",   "zero_grad",
      "detach",     "item",
      "last_index_of", "strip_prefix", "strip_suffix", "rsplit",
      "split_whitespace", "normalize", "title", "eq_ignore_case",
      "is_digit",   "is_alpha",    "is_alnum",   "is_space",   "is_ascii",
      "byte_at",    "code_point_indices", "to_tuple",   "partition_point", "reversed", "clear"};
  return kNames;
}
inline bool is_builtin_method_name(std::string_view name) {
  return builtin_method_names().count(name) > 0;
}

// The subset of builtin methods that apply to a plain Object/dict receiver.
// A builtin namespace (IO, FS, ...) reads its unknown members as an
// AttributeError, EXCEPT these: `IO.keys()` / `Sys.has("script")` and the
// like still dispatch the dict builtin. Array/Set/Tensor/String method names
// are deliberately excluded so `IO.push()` / `FS.split()` raise.
inline bool is_object_builtin_method_name(std::string_view name) {
  static const std::unordered_set<std::string_view> kNames = {
      "size",  "empty", "presence",   "keys",   "has", "get", "get_or_put",
      "remove", "values", "iter"};
  return kNames.count(name) > 0;
}

// The culebra-source stdlib modules (src/preambles/*.cul) whose public binding
// is a namespace object, so their unknown members raise like a C++ namespace's
// instead of reading as nil. `Path` is absent on purpose: its module returns a
// class, and class property misses stay nil (user classes included). `replace`
// and the matcher family bind bare functions, not objects.
//
// Returns the module's static name, which the tagging sites keep as
// ObjectValue::ns_name / JitObject::ns_name for the error message.
inline const char* lazy_namespace_static_name(std::string_view name) {
  static constexpr const char* kNames[] = {"Time",  "Term", "Canvas",  "Audio", "Kauai", "Synth", "MIDI",
                                           "Args",  "Regex", "PEG",    "FST",
                                           "Log",   "LLM",   "Desktop", "Dir",
                                           "__Eff"};
  for (const char* n : kNames)
    if (name == n) return n;
  return nullptr;
}

// The culebra-source stdlib modules that bind bare *functions* instead of a
// namespace object: the matcher family (matchers.cul) and the String helpers
// (string_fns.cul). Both backends must hand out one instance of each per
// Runtime, so a function reached from two modules compares equal on either.
// The interp binds a group's names once in the global environment
// (initialize_lazy_group); the JIT/AOT wrap the same source in a builder that
// returns `{name: name, ...}`, register it under the group name, and resolve
// every bare reference to the member the group built (_jit_lazy_fn_closure).
// The group name is internal — user code never writes it, so it is not a
// builtin global on either side.
struct LazyFnGroup {
  std::string_view name;
  std::span<const std::string_view> members;
};

// The group of String methods the library writes in culebra
// (string_fns.cul), named where it is built, looked up and compiled.
inline constexpr std::string_view kStringFnsGroup = "__StringFns";

inline std::span<const LazyFnGroup> lazy_fn_groups() {
  // Only assert_throws is lazy source now; the comparison matchers are
  // native globals in kBuiltinFns (they need the call site's position).
  static constexpr std::string_view kMatchers[] = {"assert_throws"};
  static constexpr std::string_view kStringFns[] = {"replace", "replace_first",
                                                    "split_once",
                                                    "rsplit_once"};
  static constexpr LazyFnGroup kGroups[] = {{"__Matchers", kMatchers},
                                            {kStringFnsGroup, kStringFns}};
  return kGroups;
}

// The group `name` belongs to, or empty when it is not a bare stdlib function.
inline std::string_view lazy_fn_group_of(std::string_view name) {
  for (const auto& g : lazy_fn_groups()) {
    for (auto m : g.members)
      if (m == name) return g.name;
  }
  return {};
}

// A String method the library writes in culebra (string_fns.cul): reached as
// a UFCS call of the global, yet a method of String by the docs, so on a
// String it wins over a free function of the same name, as a native one does.
inline bool is_string_fn_method(std::string_view name) {
  return lazy_fn_group_of(name) == kStringFnsGroup;
}

// Transparent hash/eq for std::string-keyed unordered_map that allows
// std::string_view lookups without constructing a temporary std::string
// on every find (C++20 heterogeneous lookup needs is_transparent on
// both the hash and the equality functor).
struct sv_hash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
};
struct sv_equal {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept {
    return a == b;
  }
};

// --- Structured runtime error ---

// The calls that were open where an error was raised, innermost first: what
// an uncaught error prints under its first line and what a caught one reads
// as `e.trace` (language.md, "Errors"). Library frames are left out, as their
// positions are (vm.md §6.2). Taken whole when the error is raised, as a JS
// Error's stack is, so an error thrown again keeps it.
//
// Who a frame is, interned for the process (intern_trace_names): a capture
// copies one pointer per frame however long the names, and a trace outlives
// the program, module or isolate that made it without naming freed memory.
// There is one per distinct pair: each user function's (Chunk::trace_names),
// and each one a raise has read off compiled code or a module's top level.
struct TraceNames {
  std::string file;      // as display_path spells it
  std::string function;  // empty at a module's top level
};
inline const TraceNames* intern_trace_names(std::string_view file,
                                            std::string_view function) {
  static std::mutex mu;
  static auto* interned = new std::unordered_map<std::string, TraceNames>();
  std::string key;
  key.reserve(file.size() + function.size() + 1);
  key.append(file).push_back('\0');
  key.append(function);
  std::lock_guard lock(mu);
  auto [it, fresh] = interned->try_emplace(std::move(key));
  if (fresh) it->second = {std::string(file), std::string(function)};
  return &it->second;
}
struct ErrorTrace {
  struct Frame {
    const TraceNames* names;
    // 0:0 on the innermost frame stands for the error's own position, which
    // a positionless error only gets once it reaches a catch or a boundary.
    int64_t line = 0, col = 0;
  };
  std::vector<Frame> frames;
};
using ErrorTracePtr = std::shared_ptr<const ErrorTrace>;

// The calls open on this thread right now, or null where no culebra code
// runs. Installed by the runtime layer (rt/runtime.inc.h, _trace_install),
// which reads them off the stack, once the executor prepares a program or
// compiled code is first placed; null before that, and in a binary without
// that layer, where an error carries no trace.
inline constinit std::atomic<ErrorTracePtr (*)()> culebra_trace_capture_hook{
    nullptr};
inline ErrorTracePtr capture_error_trace() {
  auto* capture = culebra_trace_capture_hook.load(std::memory_order_relaxed);
  return capture ? capture() : nullptr;
}

// Records a just-constructed CulebraError into the current Runtime's pending
// carrier (defined after Runtime is complete). The JIT try/catch pad reads that
// carrier instead of re-inspecting the in-flight C++ exception with `throw;` —
// the portable path for Windows SEH funclet EH. Declared here so the ctor below
// can call it; a no-op for anything that ignores the carrier (the interpreter).
inline void culebra_note_pending_error(const std::string& kind,
                                       const std::string& msg, int64_t line,
                                       int64_t col,
                                       ErrorTracePtr trace = nullptr);

// Both backends throw this; try/catch machinery translates it into a
// culebra Object with `kind`/`message`/`line`/`col` fields. Inherits
// from std::runtime_error so unconverted call sites still work via
// the standard exception interface.
class CulebraError : public std::runtime_error {
 public:
  std::string kind;
  int64_t line = 0;   // int64_t: positions round-trip through Value Longs
  int64_t col = 0;
  // The calls open where it was raised (ErrorTrace); null where none ran.
  ErrorTracePtr trace;

  CulebraError(std::string k, std::string msg, int64_t l = 0, int64_t c = 0)
      : CulebraError(std::move(k), std::move(msg), l, c,
                     capture_error_trace()) {}
  // The error again, raised where it was first (a caught one passed on keeps
  // the calls it was raised under).
  CulebraError(std::string k, std::string msg, int64_t l, int64_t c,
               ErrorTracePtr t)
      : std::runtime_error(std::move(msg)),
        kind(std::move(k)),
        line(l),
        col(c),
        trace(std::move(t)) {
    // Publish this error as the current pending one at construction — which
    // immediately precedes the throw at every call site — so a JIT catch pad
    // can materialize it from the carrier without a `throw;` re-inspection.
    culebra_note_pending_error(kind, what(), line, col, trace);
  }
  // Copy/move must publish too: an isolate re-surfaces a producer's stored error
  // at join() with `throw *stored`, which COPIES — and that copy is what unwinds,
  // so the JIT catch pad must find it in the carrier exactly as a fresh throw
  // would. Assignment is plain storage (not a throw), so it stays defaulted.
  CulebraError(const CulebraError& o)
      : std::runtime_error(o),
        kind(o.kind),
        line(o.line),
        col(o.col),
        trace(o.trace) {
    culebra_note_pending_error(kind, what(), line, col, trace);
  }
  CulebraError(CulebraError&& o)
      : std::runtime_error(std::move(o)),
        kind(std::move(o.kind)),
        line(o.line),
        col(o.col),
        trace(std::move(o.trace)) {
    culebra_note_pending_error(kind, what(), line, col, trace);
  }
  CulebraError& operator=(const CulebraError&) = default;
  CulebraError& operator=(CulebraError&&) = default;
};

// A cooperative stop — Ctrl+C, or an isolate's cancel — which is never a
// program's own error. Deliberately NOT a CulebraError, and not a std::exception
// either: a handler that reports errors cannot name a type that catches one, so
// the rule is carried by the type system instead of by review. Only a component
// hosting a loop (the REPL, an embedder) reports it, and only main() turns it
// into an exit code. Script-level semantics are unchanged: what the engines'
// catch pads read is the pending carrier, not the C++ type, so a culebra
// `catch e` still binds an error Object with kind "Interrupted" and can resume.
// That kind is how the carrier tells an interrupt from an error.
inline constexpr std::string_view kInterruptedKind = "Interrupted";
class Interrupted {
 public:
  explicit Interrupted(std::string msg) : msg_(std::move(msg)) { publish(); }
  // Copies publish too, for the same reason CulebraError's do: a stored
  // interrupt re-raised on another thread is what unwinds.
  Interrupted(const Interrupted& o) : msg_(o.msg_) { publish(); }
  Interrupted(Interrupted&& o) : msg_(std::move(o.msg_)) { publish(); }
  Interrupted& operator=(const Interrupted&) = default;
  Interrupted& operator=(Interrupted&&) = default;
  const char* what() const noexcept { return msg_.c_str(); }

 private:
  void publish() {
    culebra_note_pending_error(std::string(kInterruptedKind), msg_, 0, 0);
  }
  std::string msg_;
};

// Re-publish an in-flight error into the pending carrier after a backfill catch
// has adjusted its position (a runtime site that stamps its own line/col onto a
// positionless error and rethrows). Keeps the carrier the JIT pad reads in sync
// with the exception object. One place maps a CulebraError to the carrier.
inline void culebra_note_pending_error(const CulebraError& e) {
  culebra_note_pending_error(e.kind, e.what(), e.line, e.col, e.trace);
}

// The exit status of a program that ends on an uncaught error, and on an
// uncaught Ctrl+C (128+SIGINT).
inline constexpr int kUncaughtExitStatus = 1;
inline constexpr int kInterruptedExitStatus = 130;

// Set on the line of a position in library source (docs/internals/vm.md §6.2).
inline constexpr int64_t kLibraryLineBit = int64_t{1} << 30;
inline constexpr bool is_library_line(int64_t line) {
  return (line & kLibraryLineBit) != 0;
}
inline constexpr int64_t user_line(int64_t line) {
  return line & ~kLibraryLineBit;
}
// A line of the user's source: there is one, and it is not marked.
inline constexpr bool is_user_line(int64_t line) {
  return line > 0 && !is_library_line(line);
}
// An error leaving for a program or host with no library frame of its own to
// move it to the user's call (vm.md §6.2): a mark still on it names no line
// there, so it leaves with no position, the carrier too.
inline void drop_library_pos(CulebraError& e) {
  if (!is_library_line(e.line)) return;
  e.line = e.col = 0;
  culebra_note_pending_error(e);
}

// A source position packed into one int64, so a single value can carry it
// where there is room for one: a runtime call's return, a rodata entry, a
// cell's payload, a literal the effects transform writes into the code it
// emits.
struct LineCol {
  int64_t line, col;
};
inline constexpr int64_t pack_pos(int64_t line, int64_t col) {
  return (line << 32) | (col & 0xffffffff);
}
inline constexpr LineCol unpack_pos(int64_t packed) {
  return {packed >> 32, packed & 0xffffffff};
}

// The one spelling of an uncaught error: "Kind: msg", plus " at L:C." when
// the error carries a position. Every engine and runner prints this same
// text — doctest `# !!` patterns match against it, so a reworded copy in one
// lane would split doc-block results between engines.
inline std::string format_error_message(std::string_view kind,
                                        std::string_view msg, int64_t line,
                                        int64_t col) {
  // A position still marked has no user line (vm.md §6.2).
  if (is_library_line(line)) line = col = 0;
  if (line <= 0 && col <= 0) return culebra::format("{}: {}", kind, msg);
  // A message that runs to several lines — the matchers put each operand on
  // its own — would otherwise end "...  right: bar at 3:1.", where the
  // position reads as part of the last value. Lead with it instead.
  if (msg.find('\n') != std::string_view::npos)
    return culebra::format("{} at {}:{}: {}", kind, line, col, msg);
  return culebra::format("{}: {} at {}:{}.", kind, msg, line, col);
}
inline std::string format_error_message(const CulebraError& e) {
  return format_error_message(e.kind, e.what(), e.line, e.col);
}

// The position of `f`, frame `i` of a trace whose error is at line:col: the
// innermost frame stands for the error's own (ErrorTrace::Frame).
inline LineCol trace_frame_pos(const ErrorTrace::Frame& f, size_t i,
                                 int64_t line, int64_t col) {
  if (i == 0 && f.line == 0 && f.col == 0 && is_user_line(line))
    return {line, col};
  return {f.line, f.col};
}

// What an uncaught error prints under its first line: one line per call,
// innermost first — "  at FILE:L:C in FN", or "  at FILE:L:C" at a module's
// top level. A run of one line, which a recursion makes, prints three times
// and then how many more there were, as Python's traceback does. Empty when
// the error carries no trace. Every engine and the AOT bootstrap print it
// through uncaught_report and format_uncaught_throw.
inline std::string format_error_trace(const ErrorTrace* t, int64_t line,
                                      int64_t col) {
  if (!t) return {};
  constexpr size_t kShown = 3;
  std::string out, last;
  size_t repeats = 0;
  auto flush = [&] {
    // to_string, not culebra::format: every AOT binary prints traces, and
    // each format instance costs it a kilobyte (check_aot_feature_axes).
    if (repeats > kShown)
      out += "\n  [previous line repeated " + std::to_string(repeats - kShown) +
             (repeats - kShown == 1 ? " more time]" : " more times]");
  };
  for (size_t i = 0; i < t->frames.size(); i++) {
    const auto& f = t->frames[i];
    auto [l, c] = trace_frame_pos(f, i, line, col);
    std::string at = f.names->file;
    if (l > 0) at += ":" + std::to_string(l) + ":" + std::to_string(c);
    if (!f.names->function.empty()) at += " in " + f.names->function;
    if (at == last) {
      if (++repeats <= kShown) out += "\n  at " + at;
      continue;
    }
    flush();
    out += "\n  at " + at;
    last = std::move(at);
    repeats = 1;
  }
  flush();
  return out;
}

// The same, for an interrupt a loop host reports rather than propagates.
inline std::string format_error_message(const Interrupted& e) {
  return culebra::format("Interrupted: {}", e.what());
}

// A host's last word on an uncaught error: the line it prints on its stderr
// and the status it exits with, paired here so neither drifts between the
// CLI, an AOT binary and the playground (whose stderr is not stdio's).
struct UncaughtReport {
  std::string line;
  int status;
};
inline UncaughtReport uncaught_report(std::string line) {
  return {std::move(line), kUncaughtExitStatus};
}
inline UncaughtReport uncaught_report(const CulebraError& e) {
  return uncaught_report(format_error_message(e) +
                         format_error_trace(e.trace.get(), e.line, e.col));
}
inline UncaughtReport uncaught_report(const std::exception& e) {
  return uncaught_report(std::string(e.what()));
}
inline UncaughtReport uncaught_report(const Interrupted&) {
  return {"interrupted", kInterruptedExitStatus};
}

// Diagnostics joined into one "; "-separated line — the text the doctest
// and unit-test runners report a failed parse as.
inline std::string join_messages(const std::vector<std::string>& msgs) {
  std::string joined;
  for (const auto& m : msgs) {
    if (!joined.empty()) joined += "; ";
    joined += m;
  }
  return joined;
}

// --- Call-binding error messages (single source for both backends) ---
//
// Builders for the error texts the argument binder can produce. The
// throw-form helpers below use them, but so do the sites that cannot
// throw directly — the JIT's compile-time Err records, emit_throw_error
// (deferred runtime throws baked into IR), and runtime slow paths that
// must release owned values first. Any independent std::format of these
// texts is a symmetry hazard: route new sites through a builder.

// What a count error adds when the first surplus positional would have
// landed on a keyword-only parameter: the name it has to be written with.
// Empty for an empty name (no such parameter).
inline std::string keyword_only_hint(std::string_view name) {
  if (name.empty()) return {};
  return culebra::format(" ('{}' is keyword-only: write {}: ...)", name, name);
}

// "takes N positional argument(s) but M given" — a call overflowed the
// positional cap of a kw-only section, whose first parameter is `kw_only`.
inline std::string too_many_positionals_message(int64_t cap, int64_t got,
                                                std::string_view kw_only = {}) {
  return culebra::format("takes {} positional argument{} but {} given{}", cap,
                         cap == 1 ? "" : "s", got, keyword_only_hint(kw_only));
}

// The name a program writes for a stdlib namespace: `_Audio` is the native
// half of `Audio`, and naming either is naming both.
inline std::string_view public_ns_name(std::string_view ns) {
  if (ns.starts_with('_')) ns.remove_prefix(1);
  return ns;
}

// "missing required argument 'name'" — no positional, no kwarg, no default.
inline std::string missing_required_arg_message(std::string_view name) {
  return culebra::format("missing required argument '{}'", name);
}

// What a write raises on a property that is there and immutable, and on a
// closed object (a `@value` instance, an enum variant, a module) that it
// would give one more: one wording for the runtime that refuses the write and
// the load-time check that sees it in the source (lint's EnumWriteRule).
inline std::string immutable_property_message(std::string_view name) {
  return culebra::format("immutable property '{}'", name);
}
inline std::string closed_add_property_message(std::string_view name,
                                               std::string_view noun) {
  return culebra::format("cannot add property '{}' to {}", name, noun);
}
// A write to a name the receiver's class has a getter of (and no field).
inline std::string getter_write_message(std::string_view name,
                                        std::string_view class_name) {
  return culebra::format("cannot assign to '{}': class `{}` has a getter of "
                         "that name",
                         name, class_name);
}
inline constexpr std::string_view kEnumVariantNoun = "an enum variant";

// "unknown keyword argument 'name'" — a kwarg the callee doesn't accept.
inline std::string unknown_kwarg_message(std::string_view name) {
  return culebra::format("unknown keyword argument '{}'", name);
}

// The keyword bindings a call resolved, in the order they arrived: `**`
// splat entries in operand order, then the explicit keywords, a repeat
// overwriting the value where the name first landed. A `**rest` catch-all
// hands this straight to the callee as an Object, and the language's objects
// are ordered — so the container must be too. Both binders build one of
// these; a hash map gave each backend its own permutation of the same keys.
// A call's keyword count is small, so the linear scan IS the lookup.
template <typename V>
struct MergedKwargs {
  std::vector<std::pair<std::string_view, V>> items;
  using iterator = typename std::vector<std::pair<std::string_view, V>>::iterator;
  using const_iterator =
      typename std::vector<std::pair<std::string_view, V>>::const_iterator;
  iterator begin() { return items.begin(); }
  iterator end() { return items.end(); }
  const_iterator begin() const { return items.begin(); }
  const_iterator end() const { return items.end(); }
  iterator find(std::string_view k) {
    return std::find_if(items.begin(), items.end(),
                        [&](const auto& e) { return e.first == k; });
  }
  bool contains(std::string_view k) { return find(k) != items.end(); }
  // Insert, or overwrite in place so the name keeps the position it first
  // arrived at.
  void set(std::string_view k, V v) {
    auto it = find(k);
    if (it == items.end())
      items.emplace_back(k, std::move(v));
    else
      it->second = std::move(v);
  }
  void erase(iterator it) { items.erase(it); }
  void clear() { items.clear(); }
  bool empty() const { return items.empty(); }
};

// Among leftover kwargs the callee can't accept, pick a backend-independent
// one to name in the error. Every backend collects leftovers in a name-keyed
// map, but the iteration order differs by backend and container (unordered_map
// vs map), so naming `merged.begin()` would let the reported kwarg drift
// between interp and JIT for an otherwise-identical call. Return the
// lexicographically smallest name so all backends report the same kwarg — do
// not "simplify" this back to `begin()`. `merged` must be non-empty.
template <typename Map>
std::string_view canonical_unknown_kwarg(const Map& merged) {
  std::string_view best = merged.begin()->first;
  for (const auto& entry : merged) {
    if (entry.first < best) best = entry.first;
  }
  return best;
}

// "got argument 'name' both positionally and as a keyword".
inline std::string positional_kw_conflict_message(std::string_view name) {
  return culebra::format("got argument '{}' both positionally and as a keyword",
                         name);
}

// "type error: parameter 'name' expects Type" — an argument its declared
// parameter type rejects.
inline std::string param_type_error_message(std::string_view name,
                                            std::string_view type) {
  return culebra::format("type error: parameter '{}' expects {}", name, type);
}

// A method call whose member read nil: a missing member reads as nil, so the
// call is where a misspelt or absent method surfaces. Says so first, naming
// the member and what it was asked of, rather than the nil it found. The
// runtime raises it as a TypeError ("type error: " ahead of it); `culebra
// lint` reports the same sentence before the program runs.
inline std::string missing_method_text(std::string_view name,
                                       std::string_view receiver_type) {
  return culebra::format("'{}' is not a method of {}", name, receiver_type);
}

// A member read on a scalar (`nil.x`) or a member write on anything but an
// Object (`[1].x = 2`): the member's name and what it was asked of.
inline std::string member_read_reject_message(std::string_view name,
                                              std::string_view receiver_type) {
  return culebra::format("type error: cannot read '{}' of {}", name,
                         receiver_type);
}

inline std::string member_set_reject_message(std::string_view name,
                                               std::string_view receiver_type) {
  return culebra::format("type error: cannot set '{}' on {}", name,
                         receiver_type);
}

// "type error: expected X, got Y" — an argument/receiver type mismatch.
inline std::string type_mismatch_message(std::string_view expected,
                                         std::string_view got) {
  return culebra::format("type error: expected {}, got {}", expected, got);
}

// Throw TypeError "takes N positional argument(s) but M given" when M
// exceeds the cap. `cap < 0` means no cap (no kw-only section, or a
// `*args` catch-all that swallows overflow — callers pass -1 for both).
// `cap == 0` is a real cap: the first param is keyword-only, so zero
// positionals are accepted and any positional overflows. Shared by
// interp's bind_call_args, the JIT static kwargs resolver, and the JIT
// dynamic-callee runtime guard — all three throw the same shape.
// `kw_only_name()` is the parameter at `cap`, asked for only on the throw.
template <class NameOf>
inline void throw_if_too_many_positionals(int64_t cap, int64_t n_pos,
                                           NameOf&& kw_only_name,
                                           int64_t line, int64_t col) {
  if (cap < 0 || n_pos <= cap) return;
  throw CulebraError(
      "TypeError", too_many_positionals_message(cap, n_pos, kw_only_name()),
      line, col);
}

// --- recursion guard --------------------------------------------------
// One logical culebra call = one unit, counted by the compiled-function
// prologue (the counter itself is `_jit_thread.depth`, rt_runtime.inc.h — it
// rides in the same thread-local object as the positions a call publishes,
// so the prologue pays one dyld lookup for both). Without the guard a deep
// recursion overflows the C stack and dies as an uncatchable SIGSEGV. 1000
// matches CPython's default; the deepest recursion in the test corpus is
// ~614. Every thread that runs user code is given 16MB: SizedThread below
// sizes the ones it spawns, and CMakeLists reserves it at link time for the
// main thread, which neither can size (macOS -stack_size, Windows PE
// reserve).
//
// A program may set its own limit (Sys.set_recursion_limit, Runtime::
// recursion_limit). Up to this default the depth alone is the check, as an
// 8MB stack holds that many frames; past it, each frame also asks for
// kCulebraStackReserve of native stack left, so a raised limit ends in a
// RecursionError where the stack runs out rather than in a SIGSEGV. The
// reserve is what a frame may still need below the last check: the native
// walks bounded at this same depth (a parse, a value walk) included.
inline constexpr int64_t kCulebraRecursionLimit = 1000;
inline constexpr uintptr_t kCulebraStackReserve = uintptr_t{4} << 20;

[[noreturn]] inline void throw_recursion_limit(int64_t limit, int64_t line,
                                               int64_t col) {
  throw CulebraError(
      "RecursionError",
      culebra::format("maximum recursion depth exceeded ({})", limit), line,
      col);
}
[[noreturn]] inline void throw_recursion_stack_full(int64_t depth,
                                                    int64_t line, int64_t col) {
  throw CulebraError(
      "RecursionError",
      culebra::format(
          "maximum recursion depth exceeded (the stack is full at depth {})",
          depth),
      line, col);
}

// Wording shared by every nesting bound (PEG rule depth, JSON data depth);
// toml.h keeps a value-neutral copy its backends reuse.
inline std::string nesting_too_deep_message(int64_t limit) {
  return culebra::format("nesting too deep (limit {})", limit);
}

// A peglib failure message, with peglib's wording for its set_max_depth bound
// replaced by the one above.
inline std::string reword_parse_depth_error(const std::string& msg,
                                            int64_t limit) {
  return msg == culebra::format("exceeded the maximum nesting depth of {}", limit)
             ? nesting_too_deep_message(limit)
             : msg;
}

// Depth of the current *value* walk — the C++-recursive traversals that
// follow a value's own nesting (str/inspect, ==, hash, sendable serialize)
// rather than culebra calls. A loop can build `a = [a]` deeper than any
// parse, so every walker bounds its descent here and fails as a catchable
// ValueError instead of overflowing the C stack. One shared counter, not
// one per walker: nested walks (a `__str__` that inspects, eq inside a Set
// probe) stack on the same C stack and must share the budget.
inline thread_local int64_t _culebra_value_walk_depth = 0;

struct ValueWalkFrame {
  ValueWalkFrame() {
    if (_culebra_value_walk_depth >= kCulebraRecursionLimit) {
      throw CulebraError("ValueError",
                         nesting_too_deep_message(kCulebraRecursionLimit));
    }
    ++_culebra_value_walk_depth;
  }
  ~ValueWalkFrame() { --_culebra_value_walk_depth; }
  ValueWalkFrame(const ValueWalkFrame&) = delete;
  ValueWalkFrame& operator=(const ValueWalkFrame&) = delete;
};

// Deallocation deferral threshold (CPython's trashcan): a container release
// nested deeper than this moves its work to a thread-local list drained at
// the outermost level, so dropping `a = [a]`×100k never overflows the C
// stack — a dtor cannot throw, so unlike the walkers above this bound has
// to be structural. ~84B/level (interp ~Value chain) keeps the in-stack
// portion under ~42KB. Consumers: interp ~Value, JIT value release,
// tensor.h's ~TensorImpl (the autograd tape's own linear parent->input
// chain).
inline constexpr int64_t kValueTeardownDepthBudget = 500;

// The trashcan itself. `Release` tears one payload down in place — `reset()`
// on interp's std::any, `clear()` on a tensor node's input vector, a refcount
// decrement for the JIT's tagged handle — and re-enters this class through
// whatever recursion that teardown drives. Callers do their own early exit
// (a scalar Value, a leaf tensor, a non-refcounted tag) before calling in, so
// the budget check only runs for a payload that can chain.
template <class Payload, void (*Release)(Payload&)>
class Trashcan {
  // How a payload crosses a call boundary. A trivially copyable one (the
  // JIT's tagged word) goes by value so the outlined defer takes it in
  // registers; passing it by reference instead makes the caller materialize
  // it on the stack, which pulls a stack-protector canary onto the hottest
  // release path (measured: +7 instructions there). One with a real move (an
  // any, a vector) goes by rvalue reference so no temporary is built at all.
  using Arg = std::conditional_t<std::is_trivially_copyable_v<Payload>,
                                 Payload, Payload&&>;

 public:
  // Tear `p` down at the current depth, or park it for the outermost level
  // once the chain is deeper than the budget.
  static void release(Arg p) {
    State& st = state();
    if (st.depth >= kValueTeardownDepthBudget) {
      defer(std::move(p));
      return;
    }
    ++st.depth;
    Release(p);
    if (st.depth == 1 && st.has_deferred) drain();
    --st.depth;
  }

 private:
  // Two statics, not one bundle: `depth`/`has_deferred` are POD with constant
  // initializers, so the compiler skips the thread-safe-init guard entirely
  // (verified via -O2 disassembly: a single %fs-relative instruction, no
  // branch) — that is what keeps every leaf/shallow teardown free. `deferred`
  // holds a vector, whose non-trivial destructor forces a real guard check;
  // folding it into the same struct would spread that guard onto the
  // depth/has_deferred reads too, on every teardown.
  //
  // Function-local statics, not namespace-scope `inline thread_local`: the
  // consumers live in headers shared between the core runtime archive and the
  // feature archives, where a namespace-scope thread_local with dynamic
  // initialization is a TLS init symbol every archive would define
  // (check_rt_archive_tls.sh). A function-local static's guard is
  // per-inline-function and merges under ODR without any ownership split.
  struct State {
    int64_t depth = 0;
    bool has_deferred = false;
  };
  static State& state() {
    thread_local State s;
    return s;
  }
  static std::vector<Payload>& deferred() {
    thread_local std::vector<Payload> d;
    return d;
  }

  // Outlined so `release`'s inline body stays small at its many expansion
  // sites; `has_deferred` mirrors !deferred().empty() so the fast path never
  // touches the guarded vector.
  [[gnu::noinline]] static void defer(Arg p) {
    deferred().push_back(std::move(p));
    state().has_deferred = true;
  }

  [[gnu::noinline]] static void drain() {
    // Runs at depth 1 (see release), so every teardown it triggers bottoms
    // out at depth >= 2 and can never nest a second drain. Each pop may
    // re-defer its own deep tail; loop until dry.
    auto& d = deferred();
    while (!d.empty()) {
      Payload p = std::move(d.back());
      d.pop_back();
      release(std::move(p));
    }
    state().has_deferred = false;
  }
};

// A thread for running culebra code: std::thread's join surface, but with
// an explicit 16MB stack on POSIX. macOS gives non-main pthreads 512KB by
// default — barely 100 interp eval frames — while the recursion limit above
// needs 6.6MB of headroom and more from a wider-framed compiler. Windows
// threads inherit the PE stack reserve (set at link time to the same 16MB),
// so the std::thread arm is already right there; Linux pthreads default to
// the rlimit (8MB), which the explicit size lifts. The body is a root
// (base/root_guard.h): what it leaves uncaught ends the process the way it
// does from main. IO-only threads (pipe drains, accept loops) stay plain
// std::thread (tools/checks/check_root_guard.sh lists them).
class SizedThread {
 public:
  static constexpr size_t kStackBytes = 16ull << 20;

  SizedThread() = default;

  template <class F>
  explicit SizedThread(F f) {
#if !defined(_WIN32)
    auto* fn = new std::function<void()>(std::move(f));
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kStackBytes);
    if (pthread_create(&handle_, &attr, &run_boxed, fn) == 0) {
      joinable_ = true;
    } else {
      delete fn;
    }
    pthread_attr_destroy(&attr);
    if (!joinable_) throw std::runtime_error("SizedThread: pthread_create failed");
#else
    thread_ = std::thread([f = std::move(f)]() mutable { run_root(f); });
#endif
  }

  SizedThread(SizedThread&& o) noexcept { swap(o); }
  SizedThread& operator=(SizedThread&& o) noexcept {
    if (this != &o) {
      // std::thread semantics: assigning over a joinable thread terminates.
      if (joinable()) std::terminate();
      swap(o);
    }
    return *this;
  }
  SizedThread(const SizedThread&) = delete;
  SizedThread& operator=(const SizedThread&) = delete;

  ~SizedThread() {
    // Same contract as std::thread: destroying a joinable thread is a bug.
    if (joinable()) std::terminate();
  }

  bool joinable() const {
#if !defined(_WIN32)
    return joinable_;
#else
    return thread_.joinable();
#endif
  }

  void join() {
#if !defined(_WIN32)
    if (joinable_) {
      pthread_join(handle_, nullptr);
      joinable_ = false;
    }
#else
    thread_.join();
#endif
  }

 private:
#if !defined(_WIN32)
  static void* run_boxed(void* p) {
    std::unique_ptr<std::function<void()>> fn(
        static_cast<std::function<void()>*>(p));
    run_root(*fn);
    return nullptr;
  }
  void swap(SizedThread& o) noexcept {
    std::swap(handle_, o.handle_);
    std::swap(joinable_, o.joinable_);
  }
  pthread_t handle_{};
  bool joinable_ = false;
#else
  void swap(SizedThread& o) noexcept { std::swap(thread_, o.thread_); }
  std::thread thread_;
#endif
};

// Count-based ArityError message for a wrong-arity built-in method call,
// shared by both backends so interp/JIT/AOT emit byte-identical text. A
// fixed arity renders `'push' takes 1 argument but 3 given`; an optional
// range renders `'slice' takes 1 to 2 arguments but 3 given`. The `given`
// count drives nothing; `min`/`max` drive the singular/plural of the
// expected noun (no period — the printer appends ` at L:C.`).
inline std::string builtin_arity_error_message(std::string_view method,
                                               int64_t min, int64_t max,
                                               int64_t got) {
  if (min == max) {
    return culebra::format("'{}' takes {} argument{} but {} given", method, min,
                           min == 1 ? "" : "s", got);
  }
  return culebra::format("'{}' takes {} to {} arguments but {} given", method, min,
                         max, got);
}

// A built-in's keyword TypeError: `rejected` is empty for a `**` splat, and
// with no `accepted` keyword-only parameters it rejects keywords as such.
inline std::string builtin_method_kwargs_error_message(
    std::string_view method, std::string_view rejected,
    const std::vector<std::string_view>& accepted) {
  if (accepted.empty())
    return culebra::format(
        "built-in method '{}' does not accept keyword arguments", method);
  std::string names;
  for (size_t i = 0; i < accepted.size(); i++)
    names += culebra::format("{}'{}'", i == 0 ? "" : ", ", accepted[i]);
  return culebra::format(
      "built-in method '{}' does not accept {} (its keyword argument{} {})",
      method,
      rejected.empty() ? std::string("a `**` splat")
                       : culebra::format("keyword argument '{}'", rejected),
      accepted.size() == 1 ? " is" : "s are", names);
}

// A built-in method called with a `*` spread. It binds by position against
// a shape fixed per arity, which a count known only at run time cannot pick.
inline std::string builtin_method_spread_error_message(std::string_view method) {
  return culebra::format(
      "built-in method '{}' does not accept a `*` spread argument", method);
}

// Count-based arity error for a built-in *function* (namespace method or
// bare global) invoked as a value with the wrong number of positional args:
// "expected N positional argument(s), got M". Deliberately nameless: the
// interpreter does not carry the qualified name on these FunctionValues, so a
// nameless message lets both backends render byte-identical text for
// `Math.abs(1, 2)` and `let f = Math.abs; f(1, 2)` alike. Distinct from
// builtin_arity_error_message, which names value-type *methods*. `kw_only` is
// the keyword-only parameter a surplus positional was written for, if any.
inline std::string ns_fn_arity_error_message(int64_t expected, int64_t got,
                                             std::string_view kw_only = {}) {
  return culebra::format("expected {} positional argument{}, got {}{}",
                         expected, expected == 1 ? "" : "s", got,
                         keyword_only_hint(kw_only));
}

// --- Numeric formatting / parsing ---

// Shortest round-trip decimal for a double, with a forced decimal point
// or exponent so Float display is visually distinguishable from Long
// (`1.0`, `0.5`, `-2.5`, `1e-05`, `nan`, `inf`, `-inf`). Shared by the
// interpreter's `Value::str_float` and the JIT's `_culebra_value_to_str_impl`.
inline std::string format_float_shortest(double d) {
  if (std::isnan(d)) return "nan";
  if (std::isinf(d)) return d < 0 ? "-inf" : "inf";
  char buf[32];
  auto* end =
      std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::general).ptr;
  std::string s(buf, end);
  if (s.find('.') == std::string::npos &&
      s.find('e') == std::string::npos &&
      s.find('E') == std::string::npos) {
    s += ".0";
  }
  return s;
}

// Whether `d` truncates to a Long: the cast is undefined for NaN and past
// ±2^63 (x86 answers INT64_MIN), so every Float-to-Long conversion asks first.
inline bool double_fits_long(double d) {
  return d >= -9223372036854775808.0 && d < 9223372036854775808.0;
}

// A Float as a Long, truncated toward zero, or ValueError when it has none;
// `pos` supplies the {line, col} only then.
template <class PosFn>
int64_t double_to_long(double d, PosFn&& pos) {
  if (double_fits_long(d)) return static_cast<int64_t>(d);
  auto [line, col] = pos();
  throw CulebraError(
      "ValueError",
      culebra::format("cannot convert {} to Long", format_float_shortest(d)),
      line, col);
}
inline int64_t double_to_long(double d, int64_t line, int64_t col) {
  return double_to_long(d, [&] { return std::pair(line, col); });
}

// JSON.stringify quote escaping. Shared by both backends' stringify
// implementations. Control bytes (<0x20) emit as `\u00xx`.
inline std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  out += '"';
  for (char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += c;
        }
    }
  }
  out += '"';
  return out;
}

// Whether `cp` is a Unicode scalar value: <= U+10FFFF and not a surrogate
// (U+D800-U+DFFF). Same boundary the `\u`/`\U` string-literal escapes enforce
// (parser.h::decode_escapes) — `String.from_code_point` reuses it
// so both ways of turning a number into a codepoint agree on what's valid.
// Takes int64_t so a negative code point is rejected here rather than
// wrapping into the valid range.
inline bool is_unicode_scalar_value(int64_t cp) {
  return cp >= 0 && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
}

// Append code point `cp` to `out` as UTF-8. **Precondition: `cp` is a scalar
// value** — everything that turns a number into a code point checks first and
// raises (`string_from_code_point`, `append_checked_code_point`, parser.h's
// `\u`/`\U` escapes, toml.h's). A non-scalar appends nothing.
inline void append_utf8(std::string& out, uint32_t cp) {
  unicode::utf8::encode_codepoint(static_cast<char32_t>(cp), out);
}

// `String.from_code_point(cp)` — the runtime counterpart of the `\u`/`\U`
// literal escapes, single-sourced here for interp + JIT. Raises ValueError
// (not SyntaxError — this is a runtime call, not a parse error) on the same
// boundary the escape rejects at parse time.
inline std::string string_from_code_point(int64_t cp) {
  if (!is_unicode_scalar_value(cp)) {
    throw CulebraError("ValueError", culebra::format(
        "String.from_code_point: {} is not a Unicode scalar value.", cp));
  }
  std::string out;
  append_utf8(out, static_cast<uint32_t>(cp));
  return out;
}

// Element-level helper for `String.from_bytes(bytes)` — the inverse of
// `.bytes()`. Appends one raw byte (no UTF-8 validation: culebra Strings
// tolerate invalid UTF-8, same as `.iter()` — see docs/language.md's
// `String.from_bytes` entry). Raises ValueError for a value outside 0-255;
// single-sourced here for interp + JIT.
inline void append_checked_byte(std::string& out, int64_t b) {
  if (b < 0 || b > 255) {
    throw CulebraError("ValueError", culebra::format(
        "String.from_bytes: {} is not a byte (0-255).", b));
  }
  out += static_cast<char>(b);
}

// Element-level helper for `String.from_code_points(cps)` — the plural
// inverse of `.code_points()`. Each element passes through the same
// `is_unicode_scalar_value` gate as `string_from_code_point`, so
// `String.from_code_points([cp]) == String.from_code_point(cp)`.
inline void append_checked_code_point(std::string& out, int64_t cp) {
  if (!is_unicode_scalar_value(cp)) {
    throw CulebraError("ValueError", culebra::format(
        "String.from_code_points: {} is not a Unicode scalar value.", cp));
  }
  append_utf8(out, static_cast<uint32_t>(cp));
}

// HTML escape: the five characters that are unsafe in HTML text/attributes.
// `&` is replaced first so the others' replacements aren't re-escaped.
inline std::string html_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;";  break;
      default:   out += c;
    }
  }
  return out;
}

// Named character references covered by html_unescape. Not the full HTML5
// table (~2200 entries) — a practical set of the common typographic, Latin-1,
// Greek, math, and currency entities. Unknown names are left verbatim.
inline const std::unordered_map<std::string_view, std::string_view, sv_hash,
                                std::equal_to<>>&
html_named_entities() {
  static const std::unordered_map<std::string_view, std::string_view, sv_hash,
                                  std::equal_to<>> table = {
    {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"},
    {"nbsp", " "}, {"shy", "­"},
    {"copy", "©"}, {"reg", "®"}, {"trade", "™"},
    {"hellip", "…"}, {"mdash", "—"}, {"ndash", "–"},
    {"lsquo", "‘"}, {"rsquo", "’"}, {"ldquo", "“"},
    {"rdquo", "”"}, {"sbquo", "‚"}, {"bdquo", "„"},
    {"laquo", "«"}, {"raquo", "»"}, {"lsaquo", "‹"},
    {"rsaquo", "›"}, {"bull", "•"}, {"middot", "·"},
    {"dagger", "†"}, {"Dagger", "‡"}, {"prime", "′"},
    {"Prime", "″"}, {"permil", "‰"},
    {"emsp", " "}, {"ensp", " "}, {"thinsp", " "},
    {"deg", "°"}, {"plusmn", "±"}, {"times", "×"},
    {"divide", "÷"}, {"frac12", "½"}, {"frac14", "¼"},
    {"frac34", "¾"}, {"sup1", "¹"}, {"sup2", "²"},
    {"sup3", "³"}, {"micro", "µ"}, {"not", "¬"},
    {"sect", "§"}, {"para", "¶"}, {"iexcl", "¡"},
    {"iquest", "¿"}, {"ordf", "ª"}, {"ordm", "º"},
    {"euro", "€"}, {"pound", "£"}, {"yen", "¥"},
    {"cent", "¢"}, {"curren", "¤"},
    {"larr", "←"}, {"uarr", "↑"}, {"rarr", "→"},
    {"darr", "↓"}, {"harr", "↔"},
    {"infin", "∞"}, {"ne", "≠"}, {"le", "≤"}, {"ge", "≥"},
    {"asymp", "≈"}, {"equiv", "≡"}, {"sum", "∑"},
    {"prod", "∏"}, {"radic", "√"}, {"part", "∂"},
    {"nabla", "∇"}, {"int", "∫"}, {"minus", "−"},
    {"agrave", "à"}, {"aacute", "á"}, {"acirc", "â"},
    {"atilde", "ã"}, {"auml", "ä"}, {"aring", "å"},
    {"aelig", "æ"}, {"ccedil", "ç"}, {"egrave", "è"},
    {"eacute", "é"}, {"ecirc", "ê"}, {"euml", "ë"},
    {"igrave", "ì"}, {"iacute", "í"}, {"icirc", "î"},
    {"iuml", "ï"}, {"eth", "ð"}, {"ntilde", "ñ"},
    {"ograve", "ò"}, {"oacute", "ó"}, {"ocirc", "ô"},
    {"otilde", "õ"}, {"ouml", "ö"}, {"oslash", "ø"},
    {"ugrave", "ù"}, {"uacute", "ú"}, {"ucirc", "û"},
    {"uuml", "ü"}, {"yacute", "ý"}, {"thorn", "þ"},
    {"yuml", "ÿ"}, {"szlig", "ß"},
    {"Agrave", "À"}, {"Aacute", "Á"}, {"Acirc", "Â"},
    {"Atilde", "Ã"}, {"Auml", "Ä"}, {"Aring", "Å"},
    {"AElig", "Æ"}, {"Ccedil", "Ç"}, {"Egrave", "È"},
    {"Eacute", "É"}, {"Ecirc", "Ê"}, {"Euml", "Ë"},
    {"Igrave", "Ì"}, {"Iacute", "Í"}, {"Icirc", "Î"},
    {"Iuml", "Ï"}, {"ETH", "Ð"}, {"Ntilde", "Ñ"},
    {"Ograve", "Ò"}, {"Oacute", "Ó"}, {"Ocirc", "Ô"},
    {"Otilde", "Õ"}, {"Ouml", "Ö"}, {"Oslash", "Ø"},
    {"Ugrave", "Ù"}, {"Uacute", "Ú"}, {"Ucirc", "Û"},
    {"Uuml", "Ü"}, {"Yacute", "Ý"}, {"THORN", "Þ"},
    {"alpha", "α"}, {"beta", "β"}, {"gamma", "γ"},
    {"delta", "δ"}, {"epsilon", "ε"}, {"theta", "θ"},
    {"lambda", "λ"}, {"mu", "μ"}, {"pi", "π"},
    {"sigma", "σ"}, {"phi", "φ"}, {"omega", "ω"},
    {"Gamma", "Γ"}, {"Delta", "Δ"}, {"Theta", "Θ"},
    {"Lambda", "Λ"}, {"Pi", "Π"}, {"Sigma", "Σ"},
    {"Phi", "Φ"}, {"Omega", "Ω"},
  };
  return table;
}

// HTML unescape: turn entity references back into their characters. Handles
// numeric refs `&#DDD;` / `&#xHHH;` (any case) plus the named set in
// html_named_entities(). A reference must end in `;`; anything that isn't a
// recognized, well-formed reference is left exactly as written (browser-style
// leniency), so `&` on its own and unknown entities pass through unchanged.
inline std::string html_unescape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    if (s[i] != '&') { out += s[i++]; continue; }
    size_t semi = s.find(';', i + 1);
    // Bound the search so a stray '&' doesn't scan the whole string.
    if (semi == std::string_view::npos || semi - i > 32) {
      out += s[i++];
      continue;
    }
    std::string_view body = s.substr(i + 1, semi - i - 1);
    bool replaced = false;
    if (!body.empty() && body[0] == '#') {  // numeric reference
      uint32_t cp = 0;
      bool ok = false;
      std::string_view digits = body.substr(1);
      if (!digits.empty() && (digits[0] == 'x' || digits[0] == 'X')) {
        digits = digits.substr(1);
        auto r = std::from_chars(digits.data(), digits.data() + digits.size(),
                                 cp, 16);
        ok = !digits.empty() && r.ec == std::errc{} &&
             r.ptr == digits.data() + digits.size();
      } else {
        auto r = std::from_chars(digits.data(), digits.data() + digits.size(),
                                 cp, 10);
        ok = !digits.empty() && r.ec == std::errc{} &&
             r.ptr == digits.data() + digits.size();
      }
      if (ok) {
        // HTML5 maps a surrogate or out-of-range numeric reference to U+FFFD
        // rather than rejecting the document. This is the one caller that
        // substitutes; every other path raises on a non-scalar value.
        if (!is_unicode_scalar_value(cp)) cp = 0xFFFD;
        append_utf8(out, cp);
        replaced = true;
      }
    } else {  // named reference
      const auto& table = html_named_entities();
      if (auto it = table.find(body); it != table.end()) {
        out += it->second;
        replaced = true;
      }
    }
    if (replaced) {
      i = semi + 1;
    } else {
      out += s[i++];  // leave the '&' as-is and keep scanning
    }
  }
  return out;
}

// Base64 (RFC 4648, standard alphabet, `=` padding). Shared by the interp and
// JIT `Encoding.base64.*` adapters.
inline std::string base64_encode(std::string_view in) {
  static const char tbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  auto u = [&](size_t k) { return static_cast<unsigned char>(in[k]); };
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    unsigned n = (u(i) << 16) | (u(i + 1) << 8) | u(i + 2);
    out += tbl[(n >> 18) & 63];
    out += tbl[(n >> 12) & 63];
    out += tbl[(n >> 6) & 63];
    out += tbl[n & 63];
  }
  if (size_t rem = in.size() - i; rem == 1) {
    unsigned n = u(i) << 16;
    out += tbl[(n >> 18) & 63];
    out += tbl[(n >> 12) & 63];
    out += "==";
  } else if (rem == 2) {
    unsigned n = (u(i) << 16) | (u(i + 1) << 8);
    out += tbl[(n >> 18) & 63];
    out += tbl[(n >> 12) & 63];
    out += tbl[(n >> 6) & 63];
    out += '=';
  }
  return out;
}

// Decode standard base64. Returns nullopt on an invalid character; ASCII
// whitespace (so wrapped base64 decodes) and `=` padding are tolerated.
inline std::optional<std::string> base64_decode(std::string_view in) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::string out;
  out.reserve(in.size() / 4 * 3);
  int buf = 0, bits = 0;
  for (char c : in) {
    if (c == '=') break;  // padding → end of data
    if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
    int v = val(c);
    if (v < 0) return std::nullopt;
    buf = (buf << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((buf >> bits) & 0xFF);
    }
  }
  return out;
}

// One hex digit → its value, or -1 if not [0-9a-fA-F]. Shared by hex_decode
// and url_decode (the percent-escape body is two hex digits).
inline int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Lower-case hex encode: each byte becomes two hex digits. Shared by the
// interp and JIT `Encoding.hex.*` adapters.
inline std::string hex_encode(std::string_view in) {
  static const char tbl[] = "0123456789abcdef";
  std::string out;
  out.reserve(in.size() * 2);
  for (unsigned char c : in) {
    out += tbl[c >> 4];
    out += tbl[c & 0xF];
  }
  return out;
}

// Decode hex. Returns nullopt on an odd length or any non-hex character;
// both upper- and lower-case digits are accepted.
inline std::optional<std::string> hex_decode(std::string_view in) {
  if (in.size() % 2 != 0) return std::nullopt;
  std::string out;
  out.reserve(in.size() / 2);
  for (size_t i = 0; i < in.size(); i += 2) {
    int hi = hex_digit(in[i]), lo = hex_digit(in[i + 1]);
    if (hi < 0 || lo < 0) return std::nullopt;
    out += static_cast<char>((hi << 4) | lo);
  }
  return out;
}

// UTF-16 (`Encoding.utf16`). Decoding, a byte-order mark picks the order and
// is dropped; without one the bytes are big-endian (RFC 2781 §4.3, as Java's
// "UTF-16" reads them — Python's 'utf-16' assumes the machine's order
// instead). An odd number of bytes, or a surrogate without its pair, is an
// error naming the byte offset. Encoding is big-endian, the mark only when
// asked for, and refuses bytes that are not UTF-8.
inline std::optional<std::string> utf16_decode(std::string_view in,
                                               std::string& error) {
  if (in.size() % 2 != 0) {
    error = culebra::format("odd length ({} bytes)", in.size());
    return std::nullopt;
  }
  auto byte = [&](size_t k) { return static_cast<uint32_t>(
                                  static_cast<unsigned char>(in[k])); };
  size_t i = 0;
  bool le = false;
  if (in.size() >= 2 && byte(0) == 0xFE && byte(1) == 0xFF) {
    i = 2;
  } else if (in.size() >= 2 && byte(0) == 0xFF && byte(1) == 0xFE) {
    i = 2;
    le = true;
  }
  auto unit = [&](size_t k) {
    return le ? (byte(k + 1) << 8 | byte(k)) : (byte(k) << 8 | byte(k + 1));
  };
  std::string out;
  out.reserve(in.size());
  while (i < in.size()) {
    uint32_t u = unit(i);
    if (u >= 0xD800 && u <= 0xDBFF && i + 4 <= in.size()) {
      uint32_t lo = unit(i + 2);
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        append_utf8(out, 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
        i += 4;
        continue;
      }
    }
    if (u >= 0xD800 && u <= 0xDFFF) {
      error = culebra::format("a surrogate without its pair at byte {}", i);
      return std::nullopt;
    }
    append_utf8(out, u);
    i += 2;
  }
  return out;
}

inline std::optional<std::string> utf16_encode(std::string_view in, bool bom,
                                               std::string& error) {
  std::string out;
  out.reserve(in.size() * 2 + 2);
  auto put = [&](uint32_t u) {
    out += static_cast<char>(u >> 8);
    out += static_cast<char>(u & 0xFF);
  };
  if (bom) put(0xFEFF);
  for (size_t i = 0; i < in.size();) {
    char32_t cp;
    size_t n = unicode::utf8::decode_codepoint(in.data() + i, in.size() - i, cp);
    if (n == 0) {
      error = culebra::format("not UTF-8 at byte {}", i);
      return std::nullopt;
    }
    if (cp >= 0x10000) {
      put(0xD800 + ((cp - 0x10000) >> 10));
      put(0xDC00 + ((cp - 0x10000) & 0x3FF));
    } else {
      put(cp);
    }
    i += n;
  }
  return out;
}

// Percent-encode: the RFC 3986 unreserved set `A-Za-z0-9-_.~` plus whatever
// `extra_unreserved` lists is kept verbatim, every other byte becomes `%XX`
// with upper-case hex (so a space is `%20`, not `+`). Byte-oriented, so UTF-8
// is encoded as its bytes.
//
// `extra_unreserved` is what separates the two percent-encodings culebra
// speaks: RFC 3986 for `Encoding.url.*` (nothing extra) and ECMA-262
// encodeURIComponent for HTTP query strings and form bodies (`!*'()` — see
// http.h's percent_encode_component).
inline std::string percent_encode(std::string_view in,
                                  std::string_view extra_unreserved = {}) {
  static const char tbl[] = "0123456789ABCDEF";
  std::string out;
  // Enough for a run of unreserved bytes plus a few escapes, so the common
  // "mostly unreserved" input never reallocates.
  out.reserve(in.size() + in.size() / 2);
  for (unsigned char c : in) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~' ||
        extra_unreserved.find(static_cast<char>(c)) != std::string_view::npos) {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += tbl[c >> 4];
      out += tbl[c & 0xF];
    }
  }
  return out;
}

// RFC 3986 percent-encoding. Backs the interp and JIT `Encoding.url.*`
// adapters.
inline std::string url_encode(std::string_view in) {
  return percent_encode(in);
}

// Decode percent-encoding: `%XX` (either hex case) becomes its byte. A `%`
// not followed by two hex digits is left verbatim (lenient, like Python's
// urllib unquote), and `+` stays literal so url_encode/url_decode round-trip
// exactly. Never fails.
inline std::string url_decode(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size();) {
    if (in[i] == '%' && i + 2 < in.size()) {
      int hi = hex_digit(in[i + 1]), lo = hex_digit(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out += static_cast<char>((hi << 4) | lo);
        i += 3;
        continue;
      }
    }
    out += in[i++];
  }
  return out;
}

// Location lives in the CulebraError's line/col fields; the top-level
// printer (src/main.cc) appends ` at L:C.` once, so messages must not
// embed it themselves (else it prints twice).
[[noreturn]] inline void throw_type_error_at(int64_t line, int64_t col) {
  throw CulebraError("TypeError", "type error", line, col);
}

// Shared by interp's `eval_destructure_assign` and JIT's
// `compile_destructure_assign` so both backends report the same
// structured error (`ValueError` + descriptive message + location)
// when an Object / Array / Tuple pattern fails to match its rval.
[[noreturn]] inline void throw_destructure_mismatch_at(int64_t line, int64_t col) {
  throw CulebraError("ValueError",
                     "destructure pattern did not match value", line, col);
}

// `o.x += rhs` against a missing property `x`. Both backends used to
// diverge here — interp checked existence and threw AttributeError,
// JIT read the missing slot as nil and then threw TypeError on
// `nil + rhs`. This helper unifies the kind + message + location.
[[noreturn]] inline void throw_compound_missing_property_at(
    int64_t line, int64_t col) {
  throw CulebraError("AttributeError",
                     "compound assignment on missing property.",
                     line, col);
}

// A closed namespace's miss, raised as an AttributeError below and reported
// by `culebra lint` in the same words.
inline std::string namespace_missing_member_text(std::string_view ns,
                                                 std::string_view member) {
  return culebra::format("namespace '{}' has no member '{}'", ns, member);
}
// `Ns.member` where `member` isn't in the closed namespace `Ns`'s member
// set — on a read (`Ns.member`) or a plain/`??=` write (`Ns.member = v`).
// Shared so both directions and both backends report the identical kind +
// message; only the location differs by call site.
[[noreturn]] inline void throw_namespace_missing_member_at(
    const char* ns_name, std::string_view member, int64_t line, int64_t col) {
  throw CulebraError(
      "AttributeError",
      namespace_missing_member_text(ns_name ? ns_name : "?", member),
      line, col);
}

// Reassigning a `let` (non-mut) binding. Interp tracks per-binding
// mut via the `Symbol`'s `mut` flag; the JIT carries `mut` on
// `VarSlot` and routes here when a write hits a non-mut slot.
[[noreturn]] inline void throw_immutable_assign_at(
    const std::string& name, int64_t line, int64_t col) {
  throw CulebraError("ImmutableError",
                     culebra::format("cannot reassign '{}' (declared without 'mut')",
                                     name),
                     line, col);
}

// The shadow-prohibition error's message: a declaration that would shadow a
// variable of an enclosing function (lint.h).
inline std::string shadow_error_msg(std::string_view name) {
  return culebra::format(
      "cannot shadow outer variable '{}' (declared in an enclosing function)",
      name);
}

// Call site passed a keyword the callee doesn't accept. Both backends
// used to diverge: interp threw at runtime (catchable by try/catch),
// JIT raised at IR-emit time (uncatchable). This helper unifies them
// to runtime throws.
[[noreturn]] inline void throw_unknown_kwarg_at(
    const std::string& name, int64_t line, int64_t col) {
  throw CulebraError("TypeError", unknown_kwarg_message(name), line, col);
}

// Call site failed to bind a required parameter (no positional, no
// kwarg, no default). Same backend-asymmetry rationale as the unknown-
// kwarg helper above.
[[noreturn]] inline void throw_missing_required_arg_at(
    const std::string& name, int64_t line, int64_t col) {
  throw CulebraError("ArityError", missing_required_arg_message(name),
                     line, col);
}

// Generic runtime throw for cases where the JIT used to detect the
// error at IR-emit time (uncatchable) while the interp threw at
// eval time (catchable). Both backends now route through this helper
// to keep `try { ... } catch e { e.kind }` semantics symmetric.
[[noreturn]] inline void throw_runtime_error_at(
    const std::string& kind, const std::string& msg,
    int64_t line, int64_t col) {
  throw CulebraError(kind, msg, line, col);
}

// Canonical arithmetic type error: `1 + "a"`, `nil + nil`, `2 ** "a"`,
// `1 @ 2`, etc. Single message source for both backends — interp's
// `arith_dispatch` / `compute_power` and the JIT's typed fast-path and
// `_arith_*` helpers all route here so the wording stays in lockstep.
[[noreturn]] inline void throw_arith_type_error(std::string_view op,
                                                std::string_view lhs,
                                                std::string_view rhs,
                                                int64_t line = 0, int64_t col = 0) {
  throw CulebraError("TypeError",
                     "type error: cannot apply '" + std::string(op) +
                         "' to " + std::string(lhs) + " and " +
                         std::string(rhs),
                     line, col);
}

// Canonical comparison type error for `<`, `<=`, `>`, `>=`: cross-type
// (`1 < "a"`) and same-type-unorderable (`[1] < [2]`, `{} < {}`). Both
// backends single-source from here.
[[noreturn]] inline void throw_compare_type_error(std::string_view lhs,
                                                  std::string_view rhs,
                                                  int64_t line = 0,
                                                  int64_t col = 0) {
  throw CulebraError("TypeError",
                     "type error: cannot compare " + std::string(lhs) +
                         " and " + std::string(rhs),
                     line, col);
}

// Two Tuples of different lengths: they order pair by pair, and a shorter
// one is not taken for a smaller one.
[[noreturn]] inline void throw_compare_tuple_length_error(size_t lhs,
                                                          size_t rhs,
                                                          int64_t line = 0,
                                                          int64_t col = 0) {
  throw CulebraError("TypeError",
                     "type error: cannot compare Tuple and Tuple (lengths " +
                         std::to_string(lhs) + " and " + std::to_string(rhs) +
                         ")",
                     line, col);
}

// Resolve the position argument of Array `insert` / `remove_at`: negative
// counts from the end, like `a[i]`. `allow_end` admits `size` itself — the
// append slot `insert` accepts and `remove_at` (which must address a live
// element) does not. Single source so both backends raise the same
// IndexError as a subscript.
inline size_t resolve_position_index(int64_t i, size_t size, bool allow_end,
                                     int64_t line = 0, int64_t col = 0) {
  auto n = static_cast<int64_t>(size);
  if (i < 0) i += n;
  if (i < 0 || i > n || (i == n && !allow_end))
    throw CulebraError("IndexError", "index out of range", line, col);
  return static_cast<size_t>(i);
}

// A sort's comparison sequence is unobservable when every element belongs to
// the same comparison class: `<` then neither throws nor enters user code, so
// which pairs get compared — and in what order — cannot be seen from the
// language. Sorts take the in-place std::stable_sort fast path in that case.
// Anything else (user objects with cmp/__lt__, or mixed types whose `<`
// throws) must go through stable_sort_permutation below. `kind(x)` returns a
// nonzero id per comparison class and 0 for everything else.
template <class It, class Kind>
inline bool ordering_unobservable(It first, It last, Kind kind) {
  if (first == last) return true;
  auto k0 = kind(*first);
  if (k0 == 0) return false;
  for (auto it = std::next(first); it != last; ++it) {
    if (kind(*it) != k0) return false;
  }
  return true;
}

// Stable sort expressed as a permutation of indices, for the observable case.
// std::stable_sort chooses insertion-sort or merge by
// `is_trivially_copy_assignable<T>`, so sorting elements directly ran
// different algorithms for the interpreter's Value and the JIT's JitValue:
// a user `cmp`'s side-effect order and the operand order of an
// incomparable-element TypeError then diverged between backends. Sorting
// indices makes the sorted type the same on both sides. It also keeps the
// elements untouched while comparisons run, so a throwing comparison leaves
// the array exactly as it was rather than strewn with moved-from slots.
template <class Less>
inline std::vector<size_t> stable_sort_permutation(size_t n, Less less) {
  std::vector<size_t> perm(n);
  std::iota(perm.begin(), perm.end(), size_t{0});
  std::stable_sort(perm.begin(), perm.end(), less);
  return perm;
}

// Canonical "expected X, got Y" type error. Used for unary negation
// (`-"a"` → expected "Long or Float") and any other single-operand type
// guard shared between backends.
[[noreturn]] inline void throw_type_mismatch(std::string_view expected,
                                             std::string_view got,
                                             int64_t line = 0, int64_t col = 0) {
  throw CulebraError("TypeError",
                     "type error: expected " + std::string(expected) +
                         ", got " + std::string(got),
                     line, col);
}

// Integer power by squaring. `exp` must be non-negative; result wraps
// on overflow (matches the rest of Long arithmetic — no bignum).
inline int64_t ipow_nonneg(int64_t base, int64_t exp) {
  int64_t r = 1;
  while (exp > 0) {
    if (exp & 1) r *= base;
    exp >>= 1;
    if (exp > 0) base *= base;
  }
  return r;
}

// The numeric hash rule both backends use: a Float holding an integral value
// hashes as that Long, so 2 and 2.0 land in the same bucket. Single-sourced
// here so every hash of a key cannot drift — including on the width,
// which is int64_t because that is what a culebra Long is.
inline size_t hash_long(int64_t v) { return std::hash<int64_t>{}(v); }
inline size_t hash_double(double d) {
  if (double_fits_long(d)) {
    int64_t as_long = static_cast<int64_t>(d);
    if (static_cast<double>(as_long) == d) return hash_long(as_long);
  }
  // Every NaN is the one key (same_float_key), whatever its sign and payload.
  if (d != d) d = std::numeric_limits<double>::quiet_NaN();
  return std::hash<double>{}(d);
}

// Whether two Floats are the same key: equal, or both NaN. To `==` a NaN
// equals nothing, itself included, and a key that is not itself can be
// stored but never found or removed. `0.0` and `-0.0` are one key by `==`.
inline bool same_float_key(double a, double b) {
  return a == b || (a != a && b != b);
}

// Floored remainder — the one `%` does not give, since `%` truncates.
// The result carries the sign of `n`, so a positive `n` lands it in
// `[0, n)`: the wrap a circular index wants. `n == 0` is the caller's
// to reject. Single source for interp and JIT.
inline int64_t floored_mod(int64_t x, int64_t n) {
  if (n == -1) return 0;  // INT64_MIN % -1 overflows; the answer is 0 anyway
  int64_t r = x % n;
  return (r != 0 && (r < 0) != (n < 0)) ? r + n : r;
}

// Trim ASCII whitespace from both ends of a string view, returning the
// substring. Shared by the numeric string parsers below.
inline std::string_view trim_ascii(std::string_view s) {
  size_t i = 0, j = s.size();
  while (i < j && std::isspace(static_cast<unsigned char>(s[i]))) i++;
  while (j > i && std::isspace(static_cast<unsigned char>(s[j - 1]))) j--;
  return s.substr(i, j - i);
}

// ASCII-only case fold. Range-checked so the result is locale-
// independent — std::toupper/tolower consult the C locale and would
// fold Latin-1 bytes too under e.g. en_US.UTF-8. Non-ASCII bytes
// (>= 0x80) pass through unchanged, matching the "ASCII uppercase /
// lowercase" contract in docs/language.md §17.1.
inline std::string ascii_upper(std::string s) {
  for (auto& c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}
inline std::string ascii_lower(std::string s) {
  for (auto& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// First ASCII letter uppercased, the rest lowercased — Python/Ruby
// `capitalize`. ASCII-only like ascii_upper/ascii_lower, so a leading
// multi-byte scalar passes through unchanged (its lead byte is >= 0x80).
inline std::string ascii_capitalize(std::string s) {
  s = ascii_lower(std::move(s));
  if (!s.empty() && s[0] >= 'a' && s[0] <= 'z') {
    s[0] = static_cast<char>(s[0] - 'a' + 'A');
  }
  return s;
}

// Byte length of the UTF-8 scalar at `s[i]` (`i < s.size()`). An ill-formed
// sequence counts as its first byte alone, so callers always advance and a
// String splits into the same scalars everywhere `iter()` walks it.
inline size_t utf8_scalar_len(std::string_view s, size_t i) {
  size_t n = unicode::utf8::codepoint_length(s.data() + i, s.size() - i);
  return n ? n : 1;
}

// The scalar that starts at `s[i]`, its length in `bytes`: a byte that starts
// no well-formed UTF-8 sequence is one U+FFFD, one byte long, the split
// utf8_scalar_len walks by. Every walk that yields code points decodes here.
inline char32_t utf8_scalar_at(std::string_view s, size_t i, size_t& bytes) {
  char32_t cp;
  if (unicode::utf8::decode_codepoint(s.data() + i, s.size() - i, bytes, cp))
    return cp;
  bytes = 1;
  return 0xFFFD;
}

// Start of the UTF-8 scalar that ends at `s[e]`, not before `lo` (`lo < e`):
// the one split walking forward with utf8_scalar_len would give.
inline size_t utf8_prev_scalar_start(std::string_view s, size_t lo, size_t e) {
  for (size_t k = 2; k <= 4 && e - lo >= k; k++) {
    if (utf8_scalar_len(s, e - k) == k) return e - k;
  }
  return e - 1;
}

// Trim scalars in `chars` from one or both ends. An empty `chars` trims
// ASCII whitespace (the no-arg `trim`/`trim_start`/`trim_end` default).
// Returns a view into `s`. Shared by interp + JIT so both agree.
inline std::string_view trim_chars(std::string_view s, std::string_view chars,
                                   bool left, bool right) {
  auto in_set = [&](std::string_view ch) {
    if (chars.empty()) {
      return ch.size() == 1 && std::isspace(static_cast<unsigned char>(ch[0]));
    }
    for (size_t i = 0; i < chars.size();) {
      size_t n = utf8_scalar_len(chars, i);
      if (chars.substr(i, n) == ch) return true;
      i += n;
    }
    return false;
  };
  size_t b = 0, e = s.size();
  if (left) {
    while (b < e) {
      size_t n = utf8_scalar_len(s, b);
      if (!in_set(s.substr(b, n))) break;
      b += n;
    }
  }
  if (right) {
    while (e > b) {
      size_t st = utf8_prev_scalar_start(s, b, e);
      if (!in_set(s.substr(st, e - st))) break;
      e = st;
    }
  }
  return s.substr(b, e - b);
}

// Per-scalar translation (Ruby `String#tr`, character-list form — no `a-z`
// ranges or `^` negation). Each Unicode scalar of `s` that appears in `from`
// is replaced by the scalar at the same position in `to`; if `to` is shorter
// its last scalar repeats, and an empty `to` deletes the matched scalars.
// Shared by the interp String method and the JIT runtime so both agree.
inline std::string str_tr(std::string_view s, std::string_view from,
                          std::string_view to) {
  auto scalars = [](std::string_view x) {
    std::vector<std::string_view> v;
    for (size_t i = 0; i < x.size();) {
      size_t n = utf8_scalar_len(x, i);
      v.push_back(x.substr(i, n));
      i += n;
    }
    return v;
  };
  auto from_s = scalars(from);
  auto to_s = scalars(to);
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    size_t n = utf8_scalar_len(s, i);
    std::string_view ch = s.substr(i, n);
    auto it = std::find(from_s.begin(), from_s.end(), ch);
    if (it == from_s.end()) {
      out += ch;
    } else if (!to_s.empty()) {
      size_t idx = static_cast<size_t>(it - from_s.begin());
      out += to_s[idx < to_s.size() ? idx : to_s.size() - 1];
    }  // else: `to` empty → delete (append nothing)
    i += n;
  }
  return out;
}

// Run an allocation whose size is a number the program supplied. Failing it is
// that number being too large — the catchable ValueError `s.repeat(n)` gives —
// rather than a std::bad_alloc (or bad_array_new_length, or length_error)
// nothing in the language can catch, ending the program with the C++ name of
// the exception. For sizes only: an allocation no user number bounds is the
// machine running out, which this does not pretend to recover from.
[[noreturn]] inline void throw_too_large(std::string_view what, int64_t line,
                                         int64_t col) {
  throw CulebraError("ValueError", culebra::format("{} is too large", what),
                     line, col);
}

// `what` is the name, or a callable that builds it only on failure.
template <class What, class F>
inline auto alloc_or_too_large(What&& what, int64_t line, int64_t col,
                               F&& alloc) -> decltype(alloc()) {
  try {
    return alloc();
  } catch (const std::bad_alloc&) {  // bad_array_new_length derives from it
  } catch (const std::length_error&) {
  }
  if constexpr (std::is_invocable_v<What>) {
    throw_too_large(what(), line, col);
  } else {
    throw_too_large(what, line, col);
  }
}

// A count the program supplied, already floored by the caller's own rule,
// handed to an API that counts in int: past INT_MAX it is refused, not wrapped.
inline int narrow_or_too_large(int64_t v, std::string_view what, int64_t line,
                               int64_t col) {
  if (v > INT_MAX) throw_too_large(what, line, col);
  return static_cast<int>(v);
}

// `s.repeat(n)` — `n` copies of `s` concatenated. `n == 0` is the empty
// String; a negative `n` is a ValueError rather than a silent empty, and an
// oversized result is caught before the allocation is attempted. Shared by
// the interp String method and the JIT runtime so both agree.
inline std::string str_repeat(std::string_view s, int64_t n, int64_t line = 0,
                              int64_t col = 0) {
  if (n < 0) {
    throw CulebraError("ValueError", "repeat() n must not be negative", line,
                       col);
  }
  if (s.empty() || n == 0) return {};
  // Bound against what a String can hold, not just against size_t overflow —
  // a result past max_size would otherwise reach reserve() and escape as a
  // std::length_error instead of a catchable culebra error.
  if (static_cast<uint64_t>(n) > std::string().max_size() / s.size()) {
    throw_too_large("repeat() result", line, col);
  }
  std::string out;
  out.reserve(s.size() * static_cast<size_t>(n));
  for (int64_t i = 0; i < n; i++) out += s;
  return out;
}

// `s.truncate(max, ellipsis)` — `s` unchanged if it already fits in `max`
// bytes; otherwise cut so the result (content + ellipsis) is exactly `max`
// bytes. Byte-based like `slice()`, so a multi-byte scalar can split at the
// cut point same as slice's existing behavior. A negative `max`, or one too
// small to fit `ellipsis`, is a ValueError rather than a silently wrong cut.
inline std::string str_truncate(std::string_view s, int64_t max,
                                std::string_view ellipsis, int64_t line = 0,
                                int64_t col = 0) {
  if (max < 0) {
    throw CulebraError("ValueError", "truncate() max must not be negative",
                       line, col);
  }
  auto umax = static_cast<uint64_t>(max);
  if (s.size() <= umax) return std::string(s);
  if (umax < ellipsis.size()) {
    throw CulebraError("ValueError",
                       culebra::format("truncate() max must be at least {}",
                                       ellipsis.size()),
                       line, col);
  }
  std::string out(s.substr(0, umax - ellipsis.size()));
  out += ellipsis;
  return out;
}

// Split into lines on `\n`, `\r\n`, or `\r`. The terminator is dropped and a
// trailing one does not yield a final empty line, so `f.lines()` and
// `s.lines()` agree line-for-line. Returns views into `s`.
inline std::vector<std::string_view> str_lines(std::string_view s) {
  std::vector<std::string_view> out;
  for (size_t i = 0; i < s.size();) {
    size_t j = i;
    while (j < s.size() && s[j] != '\n' && s[j] != '\r') j++;
    out.push_back(s.substr(i, j - i));
    if (j == s.size()) break;
    i = j + (s[j] == '\r' && j + 1 < s.size() && s[j + 1] == '\n' ? 2 : 1);
  }
  return out;
}

// Non-overlapping occurrences of `sub` in `s`. An empty `sub` counts 0,
// matching this String family's own `split("")` (which yields the receiver
// whole) rather than Python's len+1.
inline int64_t str_count(std::string_view s, std::string_view sub) {
  if (sub.empty()) return 0;
  int64_t n = 0;
  for (size_t pos = s.find(sub); pos != std::string_view::npos;
       pos = s.find(sub, pos + sub.size())) {
    n++;
  }
  return n;
}

// `s.index_of(sub, start)` — the byte offset of the first match at or after
// `start`, or -1 (Array.index_of's convention). A negative `start` counts
// from the end, like slice's indices.
inline int64_t str_index_of(std::string_view s, std::string_view sub,
                            int64_t start) {
  auto n = static_cast<int64_t>(s.size());
  if (start < 0) start += n;
  if (start < 0) start = 0;
  if (start > n) return -1;
  auto p = s.find(sub, static_cast<size_t>(start));
  return p == std::string_view::npos ? -1 : static_cast<int64_t>(p);
}

// `s.last_index_of(sub)` — the byte offset of the last match, or -1.
inline int64_t str_last_index_of(std::string_view s, std::string_view sub) {
  auto p = s.rfind(sub);
  return p == std::string_view::npos ? -1 : static_cast<int64_t>(p);
}

// `s.strip_prefix(p)` / `s.strip_suffix(p)` — `s` without that exact
// affix, or `s` unchanged when it is not there. Unlike `trim_start(chars)`,
// which trims a *set* of scalars, these match the whole string once.
inline std::string_view str_strip_prefix(std::string_view s,
                                         std::string_view p) {
  return s.size() >= p.size() && s.compare(0, p.size(), p) == 0
             ? s.substr(p.size())
             : s;
}

inline std::string_view str_strip_suffix(std::string_view s,
                                         std::string_view p) {
  return s.size() >= p.size() &&
                 s.compare(s.size() - p.size(), p.size(), p) == 0
             ? s.substr(0, s.size() - p.size())
             : s;
}

// `s.split(sep, limit)` / `s.rsplit(sep, limit)` — the pieces, as views into
// `s`. An empty `sep` never splits. `limit` caps how many pieces come back
// (0 = uncapped); `rsplit` fills that cap from the right but still returns
// the pieces left to right, so `'a.b.c'.rsplit('.', 2)` is `['a.b', 'c']`.
// Single source for both backends and for both directions.
inline std::vector<std::string_view> str_split_pieces(std::string_view s,
                                                      std::string_view sep,
                                                      int64_t limit,
                                                      bool from_right) {
  std::vector<std::string_view> out;
  if (sep.empty() || limit == 1) {
    out.push_back(s);
    return out;
  }
  auto capped = [&] {
    return limit > 0 && static_cast<int64_t>(out.size()) + 1 == limit;
  };
  if (!from_right) {
    size_t pos = 0;
    while (!capped()) {
      auto p = s.find(sep, pos);
      if (p == std::string_view::npos) break;
      out.push_back(s.substr(pos, p - pos));
      pos = p + sep.size();
    }
    out.push_back(s.substr(pos));
    return out;
  }
  size_t end = s.size();
  while (!capped() && end >= sep.size()) {
    auto p = s.rfind(sep, end - sep.size());
    if (p == std::string_view::npos) break;
    out.push_back(s.substr(p + sep.size(), end - p - sep.size()));
    end = p;
  }
  out.push_back(s.substr(0, end));
  std::reverse(out.begin(), out.end());
  return out;
}

// Advance the bracket-nesting `depth` for one character. `<...>` Generic
// args and `(...)` function-type params both nest, so a separator (`|`,
// `+`, `,`) is only top-level when depth is 0 — that's how `fn(A | B) -> C`
// and `Array<Long, fn(A, B) -> C>` keep their inner punctuation private.
// Unbalanced closers clamp at 0. Shared by every type-string split/scan
// below so the nesting rule has one definition.
inline void track_type_bracket_depth(char c, int& depth) {
  if (c == '<' || c == '(') depth++;
  else if (c == '>' || c == ')') { if (depth > 0) depth--; }
}

// True iff `name` has a `|` at the outermost bracket depth (i.e. a
// top-level Union alt separator). `Array<Long | Float>` returns
// false — the `|` lives inside `<...>`. Callers gate the Union
// branch on this so a single Generic-with-inner-Union doesn't
// recurse forever via the otherwise-safe `find('|') != npos` check.
inline bool has_toplevel_pipe(std::string_view name) {
  int depth = 0;
  for (char c : name) {
    track_type_bracket_depth(c, depth);
    if (c == '|' && depth == 0) return true;
  }
  return false;
}

// Split a pipe-separated Union type annotation into its component
// type names. `Long | Float` → ["Long", "Float"]. Whitespace around
// each candidate is trimmed. A single type name (no pipe) returns
// the input unchanged as the only element. Empty input yields an
// empty vector. Shared by both backends' type checks.
//
// Generic-aware: `|` inside `<...>` does not split, so
// `Array<Long | Float>` stays one candidate. Depth is tracked across
// the whole string; unbalanced `>` are clamped to 0.
//
// DEFENSIVE: empty alternatives (e.g. `Long ||  | Float`, leading
// `|`, trailing `|`) are silently skipped. Grammar prevents these
// from reaching here in normal source, but the helper is also
// called on canonicalized strings during multifn dedup so we don't
// rely on grammar alone.
//
// LIFETIME: each returned string_view aliases bytes inside `name`;
// the caller must keep `name`'s underlying storage alive while
// using the returned views. Do not pass a temporary.
inline std::vector<std::string_view> split_union_types(
    std::string_view name) {
  std::vector<std::string_view> out;
  size_t start = 0;
  int depth = 0;
  for (size_t i = 0; i < name.size(); i++) {
    char c = name[i];
    track_type_bracket_depth(c, depth);
    if (c == '|' && depth == 0) {
      auto cand = trim_ascii(name.substr(start, i - start));
      if (!cand.empty()) out.push_back(cand);
      start = i + 1;
    }
  }
  auto last = trim_ascii(name.substr(start));
  if (!last.empty()) out.push_back(last);
  return out;
}

// True iff `name` has a `+` at the outermost bracket depth — the
// intersection separator used in composite Generic bounds
// (`T: Hashable + Stringer`, lowered to `"Hashable + Stringer"`).
// Depth-aware to mirror has_toplevel_pipe, though bound atoms are
// bare trait names today and never carry `<...>`.
inline bool has_toplevel_plus(std::string_view name) {
  int depth = 0;
  for (char c : name) {
    track_type_bracket_depth(c, depth);
    if (c == '+' && depth == 0) return true;
  }
  return false;
}

// Split a `+`-separated intersection bound into its component trait
// names. `Hashable + Stringer` → ["Hashable", "Stringer"]. A value
// satisfies the bound when it conforms to *all* parts (all-of), the
// dual of split_union_types' any-of. Whitespace is trimmed; empty
// parts are skipped. Mirrors split_union_types (incl. LIFETIME: each
// view aliases `name`, so don't pass a temporary).
inline std::vector<std::string_view> split_intersection_types(
    std::string_view name) {
  std::vector<std::string_view> out;
  size_t start = 0;
  int depth = 0;
  for (size_t i = 0; i < name.size(); i++) {
    char c = name[i];
    track_type_bracket_depth(c, depth);
    if (c == '+' && depth == 0) {
      auto cand = trim_ascii(name.substr(start, i - start));
      if (!cand.empty()) out.push_back(cand);
      start = i + 1;
    }
  }
  auto last = trim_ascii(name.substr(start));
  if (!last.empty()) out.push_back(last);
  return out;
}

// Split a comma-separated Generic argument list into its components,
// respecting nested `<...>`. `Long, Map<String, Long>` →
// ["Long", "Map<String, Long>"]. Empty args yield empty vector.
inline std::vector<std::string_view> split_generic_args(
    std::string_view args) {
  std::vector<std::string_view> out;
  size_t start = 0;
  int depth = 0;
  for (size_t i = 0; i < args.size(); i++) {
    char c = args[i];
    track_type_bracket_depth(c, depth);
    if (c == ',' && depth == 0) {
      auto cand = trim_ascii(args.substr(start, i - start));
      if (!cand.empty()) out.push_back(cand);
      start = i + 1;
    }
  }
  auto last = trim_ascii(args.substr(start));
  if (!last.empty()) out.push_back(last);
  return out;
}

// Split a single (non-Union) type name into outer + generic args.
// `Array<Long>` → {"Array", "Long"}; `Map<String, Long>` →
// {"Map", "String, Long"}; `Long` → {"Long", ""}.
// The args view is the raw inside-the-brackets text (callers split
// it further with `split_generic_args`).
//
// DEFENSIVE: malformed inputs (`<T>` with empty outer, `Array<Long>>`
// or `Array<<Long>` with unbalanced brackets) fall back to the whole
// trimmed string as the outer with no args, rather than yielding a
// degenerate split. Grammar normally prevents these from reaching
// here, but the helper is exported and may be called on
// programmatically-constructed type strings.
//
// LIFETIME: outer and args alias bytes inside `name`; caller must
// keep `name`'s underlying storage alive while using them. Do not
// pass a temporary std::string.
struct GenericHead {
  std::string_view outer;
  std::string_view args;  // empty if no <...>
};
inline GenericHead parse_generic_head(std::string_view name) {
  auto trimmed = trim_ascii(name);
  if (trimmed.empty()) return {trimmed, {}};
  auto pos = trimmed.find('<');
  if (pos == std::string_view::npos || trimmed.back() != '>') {
    return {trimmed, {}};
  }
  // Outer name must be non-empty.
  if (pos == 0) return {trimmed, {}};
  // Brackets must balance — reject `Array<Long>>` and `Array<<Long>`.
  int depth = 0;
  for (char c : trimmed) {
    if (c == '<') depth++;
    else if (c == '>') {
      depth--;
      if (depth < 0) return {trimmed, {}};
    }
  }
  if (depth != 0) return {trimmed, {}};
  return {
    trim_ascii(trimmed.substr(0, pos)),
    trimmed.substr(pos + 1, trimmed.size() - pos - 2),
  };
}

// Split an `Enum.Variant` name into its two halves — the one dot both
// CTOR_PATH and TYPE_NAME allow, and the only meaning a dot carries in
// either. `enum_name` is empty for an unqualified name, which names a
// variant of any enum. The two grammar rules disagree on the alphabet
// (a constructor path admits a lowercase head), so this splits on the
// dot alone and leaves the spelling to whoever parsed it.
//
// LIFETIME: both halves alias bytes inside `name` (see parse_generic_head).
struct QualifiedVariant {
  std::string_view enum_name;  // empty when `name` carries no dot
  std::string_view variant;
};
inline QualifiedVariant parse_qualified_variant(std::string_view name) {
  auto dot = name.find('.');
  if (dot == std::string_view::npos) return {{}, name};
  return {name.substr(0, dot), name.substr(dot + 1)};
}

// Parse a type-parameter declaration like `T` or `T: Comparable` into
// its name and (possibly empty) bound. Used by class / trait / fn
// declarations to extract Generic params from CLASS_HEAD tokens.
struct TypeParam {
  std::string_view name;
  std::string_view bound;   // empty = no bound
};
inline TypeParam parse_type_param(std::string_view raw) {
  auto trimmed = trim_ascii(raw);
  auto pos = trimmed.find(':');
  if (pos == std::string_view::npos) return {trimmed, {}};
  return {trim_ascii(trimmed.substr(0, pos)),
          trim_ascii(trimmed.substr(pos + 1))};
}

// Split a TRAIT_HEAD token into the trait name (with any Generic
// params still attached) and its supertrait list. `Ord: Eq` →
// {"Ord", ["Eq"]}; `Cmp<T>: Eq, Show` → {"Cmp<T>", ["Eq", "Show"]};
// `Foo` → {"Foo", {}}. The name/supertrait split is on the first `:`
// at bracket depth 0 so a type-param bound (`Box<T: Bound>`) inside
// `<...>` is not mistaken for the supertrait separator. Each view
// aliases `token` — keep it alive (do not pass a temporary).
struct TraitHead {
  std::string_view name;                     // may include `<...>`
  std::vector<std::string_view> supertraits;
};
inline TraitHead parse_trait_head(std::string_view token) {
  auto trimmed = trim_ascii(token);
  int depth = 0;
  size_t colon = std::string_view::npos;
  for (size_t i = 0; i < trimmed.size(); i++) {
    char c = trimmed[i];
    if (c == '<') depth++;
    else if (c == '>') { if (depth > 0) depth--; }
    else if (c == ':' && depth == 0) { colon = i; break; }
  }
  if (colon == std::string_view::npos) return {trimmed, {}};
  TraitHead out;
  out.name = trim_ascii(trimmed.substr(0, colon));
  out.supertraits = split_generic_args(trimmed.substr(colon + 1));
  return out;
}

inline bool is_fn_type(std::string_view name);

// Lower every occurrence of a type-param name (`T`, `K`, ...) inside
// `tn` to its runtime check target, including nested forms like
// `Array<T>` and `T | Long`. An *unbounded* param (`T`) lowers to
// "Any" (the annotation was documentation, so the check is a no-op).
// A *bounded* param (`T: Comparable`) lowers to its bound trait name
// (`Comparable`) so the existing trait-conformance machinery enforces
// the bound at dispatch / type_check time — no separate generic
// dispatch path is needed. Used by both class-method and free-fn
// signature neutralization. Returns the result in canonical form
// (single-space `|`, comma-space-separated generic args).
inline std::string lower_type_params(
    std::string_view tn,
    const std::vector<std::string_view>& type_params) {
  auto trimmed = trim_ascii(tn);
  if (trimmed.empty()) return "";
  // Top-level Union (depth-aware): rewrite each alt, join with " | ".
  if (has_toplevel_pipe(trimmed)) {
    std::string out;
    bool first = true;
    for (auto cand : split_union_types(trimmed)) {
      if (!first) out += " | ";
      out += lower_type_params(cand, type_params);
      first = false;
    }
    return out;
  }
  // `T?` is `T | Nil`: it lowers as `T` does, keeping the nil beside it —
  // nothing to add to Any, and a Union for a composite bound, which `?`
  // cannot follow. (A function type's trailing `?` is its return's.)
  if (trimmed.back() == '?' && !is_fn_type(trimmed)) {
    auto base = lower_type_params(trimmed.substr(0, trimmed.size() - 1),
                                  type_params);
    if (base == "Any") return base;
    return has_toplevel_plus(base) ? base + " | Nil" : base + "?";
  }
  auto head = parse_generic_head(trimmed);
  // Outer alone matches a type-param: the whole annotation collapses to
  // the param's lowered form (so `T`, `T<Long>`, etc. all become "Any"
  // for an unbounded param, or the bound trait name for a bounded one —
  // the generic args were documentation anyway).
  for (auto tp_raw : type_params) {
    auto tp = parse_type_param(tp_raw);
    if (head.outer != tp.name) continue;
    if (tp.bound.empty()) return "Any";
    // Composite bound (`A + B`): normalize spacing to a canonical
    // " + "-joined form so dispatch-key dedup compares equal regardless
    // of source whitespace. Matching itself is spacing-insensitive
    // (split_intersection_types trims), but the registered key isn't.
    if (!has_toplevel_plus(tp.bound)) return std::string(tp.bound);
    std::string out;
    bool first = true;
    for (auto part : split_intersection_types(tp.bound)) {
      if (!first) out += " + ";
      out += part;
      first = false;
    }
    return out;
  }
  if (head.args.empty()) return std::string(head.outer);
  // Generic: keep outer, recurse into each arg.
  std::string out(head.outer);
  out += '<';
  bool first = true;
  for (auto a : split_generic_args(head.args)) {
    if (!first) out += ", ";
    out += lower_type_params(a, type_params);
    first = false;
  }
  out += '>';
  return out;
}

// A function type `fn(P1, P2) -> R` split into its parameter list and
// return type (all views aliasing `name`). Returns nullopt when `name`
// is not a function type, so callers can fall through to the plain-type
// path. The return is restricted to a single TYPE_ATOM by the grammar:
// if the text after `->` carries a top-level `|`, that pipe belongs to a
// surrounding Union (`fn(A) -> B | C` = `(fn(A) -> B) | C`), so this is
// NOT treated as one function type and we return nullopt — letting the
// Union split handle it. Mirrors the grammar's FN_TYPE / TYPE_ATOM.
//
// LIFETIME: params/ret alias bytes inside `name`; keep `name` alive and
// do not pass a temporary.
struct FnTypeParts {
  std::vector<std::string_view> params;
  std::string_view ret;
};
// `want_params == false` skips building the parameter list (the only
// allocation) — `is_fn_type` only needs the structural yes/no, and that
// is fully decided before the param split. The grammar logic stays in
// one place so the rejection rules can't drift between the two callers.
inline std::optional<FnTypeParts> parse_fn_type(std::string_view name,
                                                bool want_params = true) {
  auto t = trim_ascii(name);
  // Must start with the `fn` keyword followed by `(`. Type names start
  // with `[A-Z]`, so a lowercase `fn(` is unambiguously a function type.
  if (t.size() < 3 || t.substr(0, 2) != "fn") return std::nullopt;
  size_t i = 2;
  auto is_sp = [](char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
  };
  while (i < t.size() && is_sp(t[i])) i++;
  if (i >= t.size() || t[i] != '(') return std::nullopt;
  // Find the `)` matching this opening paren (paren depth only; generic
  // `<...>` never contributes an unbalanced paren).
  int depth = 0;
  size_t close = std::string_view::npos;
  for (size_t j = i; j < t.size(); j++) {
    if (t[j] == '(') depth++;
    else if (t[j] == ')') { if (--depth == 0) { close = j; break; } }
  }
  if (close == std::string_view::npos) return std::nullopt;
  // Expect `->` after the param list.
  size_t k = close + 1;
  while (k < t.size() && is_sp(t[k])) k++;
  if (k + 1 >= t.size() || t[k] != '-' || t[k + 1] != '>') return std::nullopt;
  auto ret = trim_ascii(t.substr(k + 2));
  if (ret.empty()) return std::nullopt;
  // A top-level `|` in the return means the pipe is the outer Union's, not
  // part of this function type — defer to the Union split.
  if (has_toplevel_pipe(ret)) return std::nullopt;
  FnTypeParts parts;
  parts.ret = ret;
  if (want_params) {
    auto inner = trim_ascii(t.substr(i + 1, close - i - 1));
    if (!inner.empty()) parts.params = split_generic_args(inner);
  }
  return parts;
}

inline bool is_fn_type(std::string_view name) {
  return parse_fn_type(name, /*want_params=*/false).has_value();
}

// Canonical form for a (possibly Union, possibly Generic) type
// annotation, used in fn.params introspection and multifn
// redeclaration matching so whitespace variants of the same
// type compare equal.
//
// `Long|Float`               → `Long | Float`
// `Array<Long|Float>`        → `Array<Long | Float>`
// `Array < Long , Float >`   → `Array<Long, Float>`
// `Long | Long`              → `Long`         (dedup at top level)
// Empty input                → ""
//
// Recursive: nested `<...>` are canonicalized as well. Owned
// std::string so storage outlives `name`.
inline std::string canonicalize_type_annotation(std::string_view name) {
  auto trimmed = trim_ascii(name);
  if (trimmed.empty()) return "";

  auto cands = split_union_types(trimmed);
  if (cands.size() > 1) {
    // Top-level Union — canonicalize each candidate and dedup. Linear
    // dedup against canonical forms covers `Array<Long> | Array<Long>`
    // (different whitespace inside the args still collapses).
    std::string out;
    std::vector<std::string> seen;
    for (auto cand : cands) {
      auto canon = canonicalize_type_annotation(cand);
      bool dup = false;
      for (auto& s : seen) if (s == canon) { dup = true; break; }
      if (dup) continue;
      seen.push_back(canon);
      if (!out.empty()) out += " | ";
      out += canon;
    }
    return out;
  }

  // Function type `fn(P, ...) -> R`. Checked before the `?` sugar so a
  // `fn(A) -> B?` (optional *return*) keeps its `?` on the return atom
  // rather than being read as an optional function. Params canonicalize
  // normally (their `?`/Unions are grouped by the parens); the return
  // preserves a trailing `?` instead of expanding to `| Nil`, because a
  // top-level `| Nil` in the canonical string would later re-parse as the
  // outer Union `(fn(A) -> B) | Nil` — a different type.
  if (auto fn = parse_fn_type(trimmed)) {
    std::string out = "fn(";
    bool first = true;
    for (auto p : fn->params) {
      if (!first) out += ", ";
      out += canonicalize_type_annotation(p);
      first = false;
    }
    out += ") -> ";
    auto ret = fn->ret;
    if (!ret.empty() && ret.back() == '?') {
      auto base = canonicalize_type_annotation(ret.substr(0, ret.size() - 1));
      out += (base.empty() || base == "Nil") ? "Nil" : base + "?";
    } else {
      out += canonicalize_type_annotation(ret);
    }
    return out;
  }

  // `T?` Optional sugar -> `T | Nil`. The `?` binds to a single type
  // name; top-level unions were already split above, so a `?` here is on
  // one alternative (`Foo?`, `Array<Long>?`). Dedup keeps `Nil?` == `Nil`.
  if (trimmed.back() == '?') {
    auto base = canonicalize_type_annotation(trimmed.substr(0, trimmed.size() - 1));
    if (base.empty() || base == "Nil") return "Nil";
    return base + " | Nil";
  }

  // Single type — check for Generic.
  auto head = parse_generic_head(trimmed);
  if (head.args.empty()) return std::string(head.outer);

  std::string out(head.outer);
  out += '<';
  bool first = true;
  for (auto a : split_generic_args(head.args)) {
    if (!first) out += ", ";
    out += canonicalize_type_annotation(a);
    first = false;
  }
  out += '>';
  return out;
}

// Parse a full string as a signed long in `base` (2-36); whitespace-trim
// allowed. Text that is no integer, or one past Long's range, is a TypeError
// that says which (`to_long: '1e3' is not an integer`, `... does not fit a
// Long`). A base outside the range is a ValueError.
inline int64_t parse_long_strict(std::string_view s, int64_t line, int64_t col,
                                 int64_t base = 10) {
  if (base < 2 || base > 36) {
    throw CulebraError(
        "ValueError",
        culebra::format("to_long() base must be between 2 and 36, got {}", base),
        line, col);
  }
  auto not_integer = [&]() -> CulebraError {
    return CulebraError(
        "TypeError",
        culebra::format("to_long: '{}' is not an integer{}", s,
                        base == 10 ? std::string()
                                   : culebra::format(" in base {}", base)),
        line, col);
  };
  std::string owned(trim_ascii(s));
  if (owned.empty()) throw not_integer();
  // Accept the radix prefix that matches the base, so a literal copied out
  // of source (`0xff`, `0b1010`) parses as itself. Dropping just the letter
  // leaves its `0` as a leading digit, which every base accepts.
  size_t at = (owned[0] == '+' || owned[0] == '-') ? 1 : 0;
  std::string_view marks =
      base == 16 ? "xX" : base == 8 ? "oO" : base == 2 ? "bB" : "";
  if (!marks.empty() && owned.size() > at + 2 && owned[at] == '0' &&
      marks.find(owned[at + 1]) != std::string_view::npos) {
    owned.erase(at + 1, 1);
  }
  errno = 0;
  char* end = nullptr;
  long long v = std::strtoll(owned.c_str(), &end, static_cast<int>(base));
  if (end != owned.c_str() + owned.size()) throw not_integer();
  if (errno == ERANGE) {
    throw CulebraError(
        "TypeError",
        culebra::format("to_long: '{}' does not fit a Long", s),
        line, col);
  }
  return static_cast<int64_t>(v);
}

// Parse an integer literal token to a signed long, recognizing the
// `0x` / `0o` / `0b` radix prefixes (hex / octal / binary) in addition
// to plain decimal. The grammar (NUMBER rule) guarantees the digit set
// per prefix, so this is a clean base dispatch with no validation churn.
// Shared by interp (eval_number) and JIT (compile NUMBER) so the two
// backends decode literals identically.
inline int64_t parse_integer_literal(std::string_view tok) {
  std::string owned(tok);
  std::erase(owned, '_');  // digit separators (`1_000`) carry no value
  int base = 10;
  size_t off = 0;
  if (tok.size() > 2 && tok[0] == '0') {
    char p = tok[1];
    if (p == 'x' || p == 'X') { base = 16; off = 2; }
    else if (p == 'o' || p == 'O') { base = 8; off = 2; }
    else if (p == 'b' || p == 'B') { base = 2; off = 2; }
  }
  // strtoll over the body after any prefix; the grammar restricted the
  // digits, so no partial-parse guard is needed. errno is checked so an
  // out-of-range literal throws instead of silently clamping to
  // INT64_MAX/MIN (matches parse_long_strict's strict overflow handling).
  // strtoll, not strtol: `long` is 32-bit on Windows, where it rejected every
  // literal above 2^31 that the JIT and AOT accepted.
  errno = 0;
  int64_t v = std::strtoll(owned.c_str() + off, nullptr, base);
  if (errno == ERANGE) {
    throw CulebraError("ValueError",
                       culebra::format("integer literal out of range: {}", tok));
  }
  return v;
}

// All of `t` read as a decimal or exponent-form Float, rounded the way IEEE
// 754 rounds: past the largest Float is an infinity, and below the smallest
// subnormal a zero, as C's strtod, Python's float() and JavaScript's Number()
// read them. nullopt unless all of `t` is the number. `overflow` marks a
// finite number that came out infinite, for a format that has no infinity
// to read it into (JSON). Literals, to_float and JSON read a Float's text
// here; CSV and TOML ask strtod the same way.
struct ParsedFloat {
  double value;
  bool overflow;
};
inline std::optional<ParsedFloat> parse_float_text(std::string_view t) {
  if (t.empty()) return std::nullopt;
  std::string owned(t);  // strtod wants a terminated string
  errno = 0;
  char* end = nullptr;
  double v = std::strtod(owned.c_str(), &end);
  if (end != owned.c_str() + owned.size()) return std::nullopt;
  // ERANGE also marks an underflow, whose rounded value strtod has returned.
  return ParsedFloat{v, errno == ERANGE && std::isinf(v)};
}

// A FLOAT token's value, once the digit separators (`3.141_592`) are out of
// it. The grammar has vetted the digits, so it always reads.
inline double parse_float_literal(std::string_view tok) {
  std::string owned(tok);
  std::erase(owned, '_');
  return parse_float_text(owned).value_or(ParsedFloat{0.0, false}).value;
}

// --- Interpolation format spec (`"{x:.2f}"`) ----------------------------
//
// The mini-language is delegated to std::format, whose spec syntax is
// Python-derived (`[[fill]align][sign][#][0][width][grp][.prec][type]`).
// We wrap `{:<spec>}` around the captured spec and vformat the value.
// Shared by interp and JIT so both render identically. A bad spec throws
// a ValueError (mapped from std::format_error).

// Context label for the type check on a nested spec field (`"{s:>{w}}"`).
// Shared so interp and JIT render the same "type error: ... expects Long".
// A field is spliced in as decimal text, and a computed width or precision
// is the whole point of the shape, so Long is the only value that fits.
inline constexpr std::string_view kSpecFieldContext = "format spec field";

// Trailing type char of a spec (`f`, `x`, …), or 0 if none.
inline char format_spec_type(std::string_view spec) {
  if (spec.empty()) return 0;
  char c = spec.back();
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '%') return c;
  return 0;
}
inline bool format_spec_wants_float(std::string_view spec) {
  char c = format_spec_type(spec);
  return c == 'e' || c == 'E' || c == 'f' || c == 'F' || c == 'g' ||
         c == 'G' || c == '%' || c == 'a' || c == 'A';
}
inline bool format_spec_wants_int(std::string_view spec) {
  char c = format_spec_type(spec);
  return c == 'b' || c == 'c' || c == 'd' || c == 'o' || c == 'x' || c == 'X';
}

// Common core: wrap `{:<spec>}`, vformat, map format_error to a
// ValueError tagged with the value's culebra type name.
template <typename T>
inline std::string format_value_as(T& v, std::string_view type_name,
                                   std::string_view spec, int64_t line,
                                   int64_t col) {
  std::string fmt = "{:";
  fmt += spec;
  fmt += "}";
  try {
    return std::vformat(fmt, std::make_format_args(v));
  } catch (const std::format_error&) {
    throw CulebraError("ValueError",
        culebra::format("invalid format spec '{}' for {}", spec, type_name), line,
        col);
  }
}
inline std::string format_value_long(int64_t v, std::string_view spec,
                                     int64_t line, int64_t col) {
  return format_value_as(v, "Long", spec, line, col);
}
inline std::string format_value_double(double v, std::string_view spec,
                                       int64_t line, int64_t col) {
  return format_value_as(v, "Float", spec, line, col);
}
inline std::string format_value_string(std::string v, std::string_view spec,
                                       int64_t line, int64_t col) {
  return format_value_as(v, "String", spec, line, col);
}

// Parse a full string as a double; whitespace-trim allowed. A number out of
// range rounds (parse_float_text); text that is no number is a TypeError that
// shows it (`to_float: 'abc' is not a number`).
inline double parse_double_strict(std::string_view s, int64_t line,
                                  int64_t col) {
  auto r = parse_float_text(trim_ascii(s));
  if (!r) {
    throw CulebraError("TypeError",
                       culebra::format("to_float: '{}' is not a number", s),
                       line, col);
  }
  return r->value;
}

// --- Runtime context ---

// Owns all per-instance VM state. Multiple Runtimes can coexist on the
// same thread; RuntimeScope swaps the active one. Single-Runtime
// embedders never construct one — a lazy thread-local default fills in.
//
// Heavy types (InterpGC, ShapeRegistry, ...) live in type-erased slots
// because they're defined in headers that include shared.h, so they
// can't be direct members.
enum RuntimeSlot : size_t {
  // The source a Runtime runs the code of, when Isolate.spawn_source started
  // it (sendable.h SourceOrigin), which holds that code. First, so it goes
  // last: every other slot's teardown can still run the code (a `drop`).
  // It holds no JitValue.
  kSlotSourceOrigin = 0,
  kSlotInterpGc,
  // Backs the hot JIT structs/buffers (rt_slab.h). MUST stay below kSlotJitGc
  // and below every JitValue-holding table slot: ~Runtime destroys substates
  // in reverse slot order, and those table dtors (module/namespace/test) free
  // pinned structs through the slab's operator delete during teardown, so the
  // slab must outlive them. See the static_assert below the enum.
  kSlotJitSlab,
  // The top of the low block: ~Runtime clears every slot above it, revivals
  // included, before it touches this one or anything below.
  kSlotJitGc,
  // JIT multimethod registry (dispatcher → its record, which holds its
  // overload table). Per Runtime, holding +1 refs on the overload body
  // closures. Placed just above the GC heap so it outlives every
  // JitValue-holding table (module / namespace / test): those tables'
  // destructors release closures, and releasing a multifn dispatcher consults
  // this registry (`_jit_multifn_forget`). As a runtime substate it follows
  // ~Runtime's reverse-slot teardown + revival, so a table dtor at process
  // exit reads a live (or harmlessly re-revived) registry instead of a
  // destroyed thread_local. See _jit_multifn_forget.
  kSlotJitMultifnNames,
  // Non-owning body→dispatcher uplinks (the multifn self-recursion handle).
  // A body's lifetime is bounded by its dispatcher's — the record above holds
  // the only +1 on a body — so the raw pointer can never dangle while the
  // body runs; entries leave with the table entry (register's displacement,
  // _jit_multifn_forget). Same placement rationale as its sibling.
  kSlotJitMultifnUplinks,
  // JIT trait default-method table (trait → method → closure), holding a +1
  // on each compiled default body. Same placement rationale as the multifn
  // registries above: it outlives the JitValue-holding tables (a teardown
  // `drop` can still dispatch a trait default) while its own destructor's
  // release cascade still sees a live multifn registry, GC heap, and slab.
  kSlotJitTraitDefaults,
  // Shared metas for the values the runtime builds itself: the Range `a..b`
  // makes, and the ChannelResult / WsResult variants `try_recv` and
  // `try_receive` return. None has a declaration to own a meta, and minting
  // one per value cost ~20% of try_recv. Holds a +1 (and a pin) on each, so
  // it needs the same placement as the registries above — torn down while the
  // GC heap and slab are still alive. Per Runtime, not per process: a meta
  // belongs to the heap that allocated it.
  kSlotJitNativeMetas,
  // The same, for the classes wrap.h declares: one meta per wrapped class
  // (two — an owning and a borrowing handle differ only in `drop`), holding
  // the shared method closures every handle of that class reaches through
  // `proto`. Holds a +1 and a pin on each, so it needs the placement the
  // registries above have — torn down while the GC heap and slab are alive.
  kSlotWrappedMetas,
  // The same, for the one meta every element XML.parse builds points its
  // `proto` at (the element methods). Holds a +1 and a pin, placed like the
  // two above.
  kSlotXmlElementMeta,
  // The same, for the one meta every Shared view points its `proto` at (the
  // reader methods). Holds a +1 and a pin, placed like the three above.
  kSlotSharedValMeta,
  // The same, for the metas the channel ends and an rx's cursor point
  // theirs at. Placed like the four above.
  kSlotChannelMetas,
  // The same, for the two a SharedBuffer points its at (a file-backed one's
  // has `flush`). Placed like the five above.
  kSlotSharedBufferMetas,
  // The same, for the ones its views and their iterators point theirs at.
  // Placed like the six above.
  kSlotBufViewMetas,
  // The same, for the one an Isolate.spawn handle points its at. Placed like
  // the seven above.
  kSlotIsolateMeta,
  // The same, for the ones a Search index and an Http server point theirs
  // at. Placed like the eight above.
  kSlotSearchIndexMeta,
  kSlotHttpServerMeta,
  // The same, one per native handle kind (runtime.inc.h JitIdHandleSpec: a
  // File, a Database, a Proc...), keyed by its spec. Placed like the ten above.
  kSlotIdHandleMetas,
  // The same, for the two every built-in iterator points theirs at. Placed
  // like the eleven above.
  kSlotIterMetas,
  kSlotShapeRegistry,  // reserved/unused: the Shape intern table is now a
                       // process-global singleton (see jit.h ShapeRegistry) —
                       // Shapes are shared immutable metadata, not isolated heap
  kSlotDeferStack,
  // LIFO stack of pending-error snapshots (runtime.inc.h's save/restore
  // around a drop() body). A snapshot holds strings and ints, and the error
  // Object of kSlotPassedError below while its error waits out the body.
  // It must be a Runtime substate, not an independent thread_local. It was,
  // constructed on first use (lazily, mid-script) rather than at
  // default_runtime()'s construction, so C++'s reverse-construction-order
  // teardown destroyed it *before* ~Runtime ran — and a drop() firing during
  // ~Runtime's own module-table teardown then wrote into the already-freed
  // vector (heap-use-after-free, issue #16). As a substate it shares
  // ~Runtime's null-after-delete + revival protocol like the owned stacks
  // above: a late touch just revives it empty for the next pass to collect.
  kSlotPendingSaveStack,
  // The error Object a handler that declined an engine error handed on with
  // it (runtime.inc.h's _PassedError). Holds a +1 on it, so it is placed with
  // the JitValue-holding slots, above the GC heap.
  kSlotPassedError,
  // The function Sys.on_uncaught set (runtime.inc.h's _OnUncaught). Holds and
  // pins it, so it is placed above the GC heap.
  kSlotOnUncaught,
  // string.inc.h's _jit_str_visiting() and runtime.inc.h's
  // _eff_abort_inflight(): thread_locals until a feature archive's borrow of
  // them broke on Windows (tools/checks/check_rt_archive_tls.sh). Neither
  // releases anything in its destructor, so their place among the GC slots
  // is moot.
  kSlotJitStrVisiting,
  kSlotEffAbortInflight,
  kSlotJitHooks,
  kSlotJitModuleTable,
  kSlotJitNamespaceTable,
  kSlotFileTable,
  // The ZIP archives Dir.zip opened (bindings.h _DirZipTable): plain C++
  // readers, no JitValue, so its place among the GC slots is moot.
  kSlotZipArchives,
  // The session name table vm.h's repl_session() falls back to when no
  // session is current on the thread. A slot rather than one object for the
  // process because a session's cells are heap objects, and a heap belongs to
  // one Runtime: a thread that never opened a session (an HTTP worker running
  // a route handler, an isolate) must mint its own rather than read cells
  // another Runtime allocated and has since freed. Holds pinned cells but
  // frees nothing itself, so its position relative to the GC slots does not
  // matter: a pin is an unconditional root, so nothing sweeps them, and
  // their storage goes when this Runtime's heap and slab do.
  kSlotReplSession,
  // Per-scope owned-resource stacks for deterministic drop (one per
  // backend; see rt_owned.inc.h "owned stack"). Entries are
  // non-owning, so destruction order relative to the GC slots is moot —
  // but ~InterpGC's collect resolves this slot after it was nulled, so
  // every Runtime that ran interp code revives it empty. ~Runtime's sweep
  // is what keeps that revival from leaking.
  kSlotInterpOwnedStack,
  kSlotJitOwnedStack,
  // The bytecode executor's inline frames (vm.h Exec::VmStack): register
  // windows the collector reads through its roots hook. Non-owning, like
  // the owned stacks; above the GC slots so a collect a teardown `drop`
  // fires resolves the nulled slot to a fresh, empty stack.
  kSlotVmStack,
  // Foreign-instance tables (wrapped C++ objects, see foreign.h): one
  // type-erased registry holding a per-T id table. Owns the C++
  // instances; destroyed with the Runtime — FIRST in the reverse-order
  // teardown (highest slot), so every foreign instance dies before the
  // GC slots. A drop firing during later GC teardown resolves a lazily
  // revived empty registry (the ~Runtime null-after-delete protocol)
  // and its erase is a safe no-op.
  kSlotForeignTables,
  // Borrow registry: opaque-id → (raw ptr + parent link). A
  // borrowing handle stores only the opaque id, so its raw pointer is
  // never a script-writable slot — the same forgery-safety owning
  // handles get from kSlotForeignTables. Holds no instances (the parent
  // owns them), so teardown order relative to the foreign tables doesn't
  // matter; placed just below them.
  kSlotBorrowTable,
  kRuntimeSlotCount
};

// The slab must be destroyed last among the JIT slots (reverse-order
// teardown), so any table dtor that frees a pinned struct through operator
// delete still resolves a live allocator. A future slot reorder that violates
// this fails to compile rather than corrupting memory at teardown.
static_assert(kSlotJitSlab < kSlotJitGc &&
                  kSlotJitGc < kSlotJitMultifnNames &&
                  kSlotJitGc < kSlotJitModuleTable &&
                  kSlotJitGc < kSlotJitNamespaceTable,
              "kSlotJitSlab must outlive the GC heap, and both every "
              "struct-holding table substate, which ~Runtime clears (revivals "
              "included) before the slots at or below kSlotJitGc");

struct Runtime;

// Where this thread finds its Runtime. `current` is what RuntimeScope
// installs, and null means "no Runtime is current" — a fact repl_session()
// and its neighbours read, so nothing may quietly write it on their behalf
// (a change that did was reverted for exactly that reason). `fallback` only
// caches this thread's default Runtime, so the no-scope path — every plain
// `culebra script.cul` — resolves in one _tlv_get_addr instead of the pair a
// function-local `static thread_local` charges: its guard, then itself. Two
// pointers in one object for the same reason (rt_runtime.inc.h's `_jit_thread`):
// on Mach-O each `thread_local` an entry touches is its own call into dyld.
struct RuntimeTls {
  Runtime* current = nullptr;
  Runtime* fallback = nullptr;
  // Told whenever `current` changes on this thread. The compiled-code
  // runtime caches what it reads off the current Runtime in its own
  // per-thread state (rt_runtime.inc.h, JitThreadState) and installs this to
  // drop that cache; null until it has something to drop.
  void (*on_switch)() = nullptr;
};
inline constinit thread_local RuntimeTls _culebra_rt;

// RAII to switch the active Runtime for the current thread. Above Runtime
// rather than beside current_runtime() because ~Runtime uses it on itself; a
// Runtime* and a Runtime& are all it needs, so the forward declaration does.
struct RuntimeScope {
  Runtime* prev_;
  explicit RuntimeScope(Runtime& rt) : prev_(_culebra_rt.current) {
    _culebra_rt.current = &rt;
    if (_culebra_rt.on_switch) _culebra_rt.on_switch();
  }
  ~RuntimeScope() {
    _culebra_rt.current = prev_;
    if (_culebra_rt.on_switch) _culebra_rt.on_switch();
  }
  RuntimeScope(const RuntimeScope&) = delete;
  RuntimeScope& operator=(const RuntimeScope&) = delete;
};

struct Runtime {
  // The engine Random, UUID and Tensor's random fills draw from
  // (random_engine()), built on first use: from `random_seed` when the code
  // that spawned this Runtime gave one, else from the OS. Reseeding is
  // setting the seed and dropping the engine.
  std::optional<std::mt19937_64> random;
  std::optional<uint64_t> random_seed;

  // The most culebra frames open at once (Sys.set_recursion_limit); see
  // kCulebraRecursionLimit for how a limit past the default is kept safe.
  int64_t recursion_limit = kCulebraRecursionLimit;

  // JIT exception carriers. Set by `culebra_runtime_throw`, read by
  // the try/catch landing pad. See jit.h for the protocol.
  int8_t thrown_tag = 0;
  int64_t thrown_data = 0;
  int8_t is_throw = 0;
  // The CulebraException's line/col, for culebra_runtime_reanchor, and the
  // calls it was thrown under (ErrorTrace).
  int64_t thrown_line = 0;
  int64_t thrown_col = 0;
  ErrorTracePtr thrown_trace;
  // How the value the last handler received had arrived: an engine error the
  // pad made into an Object (try_translate), or a user throw. A `catch` that
  // passes the value on raises that again (culebra_runtime_rethrow_caught).
  int8_t caught_engine_error = 0;

  // Pending runtime-error carrier (backend-neutral: kind/msg/line/col, no
  // Value). Every CulebraError records itself here at construction; the JIT
  // try/catch pad materializes it into thrown_tag/data rather than re-inspecting
  // the in-flight C++ exception via `throw;` (which Windows SEH funclet EH can't
  // do). Distinct from the `is_throw` carriers because a user `throw` fills
  // those directly (it already has a Value), while a runtime error carries only
  // text until a catch pad turns it into an error Object. The interpreter
  // ignores this — it catches the C++ CulebraError directly.
  //
  // Invariant: trusted only while a culebra error is unwinding. It is consumed
  // (cleared) by the catch pad's try_translate, restored across a swallowing
  // dispose(), and superseded by the next thrown error. A runtime helper that
  // catches a CulebraError in C++ and RECOVERS (does not rethrow) must clear
  // pending_error, or a later foreign C++ exception could be misread as it.
  std::string pending_kind;
  std::string pending_msg;
  int64_t pending_line = 0;
  int64_t pending_col = 0;
  ErrorTracePtr pending_trace;
  int8_t pending_error = 0;
  // The pending error is one a handler caught and passed on, and the Object
  // that handler saw waits in kSlotPassedError for the next. Any error
  // raised after it is another error, and clears this.
  int8_t pending_passed = 0;

  // Cooperative cancellation. When non-null and set, the interpreter's
  // statement dispatch throws `Interrupted` to unwind this thread (an isolate
  // being cancelled / dropped). The flag itself lives on the owning IsolateCore
  // (isolate.h); the Runtime only borrows a pointer. Null on the main thread.
  std::atomic<bool>* interrupt_flag = nullptr;

  // No `drop` body runs while this is set (rt's _jit_drop_suppressed): the
  // program's exit releases what is left without one (language.md §17). The
  // entry's top-level scope raises it around its own release, and ~Runtime
  // raises it for good unless the Runtime is a worker's.
  bool drop_suppressed = false;

  // A worker's Runtime ends while the program runs on; any other ends with
  // the program it ran, or after it. See the two constructors.
  const bool worker = false;

  std::array<void*, kRuntimeSlotCount> substate{};
  std::array<void (*)(void*), kRuntimeSlotCount> substate_deleter{};

  // The Runtime an entry runs on: the thread's default, a test unit's, a doc
  // block's. It outlives the code it ran — a closure's body is bytecode or
  // machine code the program owned — so what its tables still hold at the end
  // is released without `drop`.
  Runtime() = default;
  // A worker's: an isolate's, a Parallel task's, a server pool thread's,
  // cancelled through `interrupt` (may be null). The program and its code are
  // still there when it ends, so what its tables still hold is dropped like
  // anything else: a `tx` a trait default captured must close its channel.
  // `random_seed` is drawn where it was spawned (child_random_seed), so the
  // spawner's `Random.seed` reaches it.
  Runtime(std::atomic<bool>* interrupt, uint64_t random_seed)
      : random_seed(random_seed), interrupt_flag(interrupt), worker(true) {}
  ~Runtime() {
    // Destroy substates in reverse slot order. The GC substates (kSlotInterpGc,
    // kSlotJitGc) are the lowest slots and MUST outlive the JitValue-holding
    // substates (module/namespace tables, test registry, defer stack), whose
    // destructors release values back into the GC. Forward order frees the GC
    // first, leaving those later releases to call into a destroyed heap. Null
    // each slot after deleting so any release that still resolves a substate
    // mid-teardown lazily revives an empty one instead of touching freed memory.
    //
    // Install ourselves as current first: the worker's own RuntimeScope is
    // already gone by now, so a release here would otherwise free into a
    // *different* Runtime's slab. Repeat until a pass frees nothing (a slot
    // revived below the cursor would leak), first over the slots above the GC
    // heap and only then over the heap, the slab and what lies below them: a
    // release up there can run a `drop` that revives a table already destroyed
    // (a worker's trait default whose captures use `FS` builds the namespace
    // table again), and that table has to go while the heap and slab it
    // allocated from are alive.
    //
    // The program this Runtime ran is over, and its code may already be
    // unloaded: what the tables still hold goes without `drop`, whichever
    // table held it. A worker's is dropped (see the constructors).
    RuntimeScope self(*this);
    if (!worker) drop_suppressed = true;
    auto destroy_from = [&](size_t lowest) {
      bool destroyed;
      do {
        destroyed = false;
        for (size_t i = substate.size(); i-- > lowest;) {
          if (substate[i] && substate_deleter[i]) {
            substate_deleter[i](substate[i]);
            substate[i] = nullptr;
            destroyed = true;
          }
        }
      } while (destroyed);
    };
    destroy_from(kSlotJitGc + 1);
    destroy_from(0);
  }
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;
};

// The arguments the program was started with, as `Sys.argv` reports them.
// Process-wide rather than a Runtime member: argv is fixed at startup and is
// the same fact on every thread, so an isolate or a server worker — each of
// which builds its own Runtime — sees what the main thread saw. Filled in once
// by the entry point: main.cc, the AOT bootstrap, or an embedding host.
inline std::vector<std::string>& sys_argv() {
  static std::vector<std::string> v;
  return v;
}

// Globals a subcommand binds on top of the stdlib, for the length of one run:
// `culebra test` adds `test` and `parametrize`, and `culebra prog.cul` has
// neither. Process-wide for sys_argv's reason, and down here rather than in
// the stdlib because a bare name is resolved before any of it runs — by the
// load-stage undefined-variable lint, and by the bytecode compiler. The
// storage is the caller's: a static table of names, set as a whole.
// (Not this: `install_cli_aliases`' inspect / print / println, which are
// unconditional entries in the compiled lanes' own table and so are named
// unconditionally in builtin_global_names.)
inline std::span<const std::string_view>& ambient_globals() {
  static std::span<const std::string_view> names;
  return names;
}

inline bool is_ambient_global(std::string_view name) {
  for (auto n : ambient_globals())
    if (n == name) return true;
  return false;
}

inline Runtime& default_runtime() {
  static thread_local Runtime rt;
  return rt;
}

inline Runtime& current_runtime() {
  if (_culebra_rt.current) return *_culebra_rt.current;
  if (!_culebra_rt.fallback) _culebra_rt.fallback = &default_runtime();
  return *_culebra_rt.fallback;
}

// Definition of the forward-declared hook (see CulebraError's ctor). Records the
// error's text into the current Runtime's pending carrier; cheap and on the cold
// error path. current_runtime() always returns a valid Runtime (a lazily-created
// thread-local when none is installed), so this is safe from any context — parse,
// interpret, or JIT.
inline void culebra_note_pending_error(const std::string& kind,
                                       const std::string& msg, int64_t line,
                                       int64_t col, ErrorTracePtr trace) {
  auto& rt = current_runtime();
  rt.pending_kind = kind;
  rt.pending_msg = msg;
  rt.pending_line = line;
  rt.pending_col = col;
  rt.pending_trace = std::move(trace);
  rt.pending_error = 1;
  rt.pending_passed = 0;
}

// True when the current isolate has been asked to cancel (see Runtime::
// interrupt_flag). Polled by the statement dispatch and by blocking channel
// waits. Always false on the main thread (no flag installed).
inline bool interrupt_requested() {
  auto* f = current_runtime().interrupt_flag;
  return f && f->load(std::memory_order_relaxed);
}

// --- Ctrl+C (SIGINT) cooperative interruption ---------------------------
//
// A process-wide one-shot flag set by the installed SIGINT handler. The main
// thread's Runtime::interrupt_flag and the main interpreter's poll both point
// here, and the JIT/AOT loop safepoint reads the same symbol inline. It is
// distinct from an isolate's cancel flag (sticky + per-isolate): a Ctrl+C is
// consumed when the cooperative `Interrupted` is thrown, so a `catch` can
// resume (Python's KeyboardInterrupt model). `extern "C"` + `used` keeps the
// symbol resolvable by the in-process JIT and linkable by AOT output.
extern "C" {
__attribute__((used)) inline std::atomic<bool> culebra_g_sigint{false};
// The JIT/AOT loop safepoint inlines a load of THIS flag — not the per-thread
// interrupt flag, which inlined codegen can't cheaply read. Set whenever ANY
// interrupt becomes pending (a real Ctrl+C OR a per-isolate cancel), so a tight
// JIT loop branches to the cold slow path; the slow path then consults the
// per-thread `interrupt_flag` for the truth (Ctrl+C vs which isolate). Cleared
// once nothing remains pending, so loops return to the one-load fast path.
__attribute__((used)) inline std::atomic<bool> culebra_g_wake{false};
}

// Count of isolates cancelled but not yet joined. Keeps `culebra_g_wake` set
// while a cancelled JIT isolate may still be spinning toward its next safepoint;
// the last IsolateCore::join() clears the wake. Host-side only — no JIT IR
// references it.
inline std::atomic<int> culebra_g_cancel_pending{0};

// Drops the JIT wake once neither a Ctrl+C nor a cancel wants it. Asked again
// after the store, so one that lands between the first look and the store sets
// it back instead of being lost (each setter stores its own flag, then the
// wake, all sequentially consistent).
inline void _clear_wake_if_idle() {
  auto wanted = [] {
    return culebra_g_sigint.load() || culebra_g_cancel_pending.load() > 0;
  };
  if (wanted()) return;
  culebra_g_wake.store(false);
  if (wanted()) culebra_g_wake.store(true);
}

// Consume a pending Ctrl+C (so a `catch` can resume) and release the JIT wake
// flag when nothing else is pending. Shared by the interp poll, the JIT
// safepoint, and the stdin poll so the wake is dropped uniformly.
inline void _consume_sigint() {
  culebra_g_sigint.store(false);
  _clear_wake_if_idle();
}

// Signal.notify (Go's signal.Notify model). When a program registers a channel
// to receive Ctrl+C, `culebra_g_signal_notify` is set: the handler then relays
// the signal to a delivery thread (via `culebra_g_signal_pending`) instead of
// latching the throw flag, so the running code keeps going and the program
// drives its own shutdown by reading the channel. Both are plain host-side
// atomics (no JIT IR references them). The registry + delivery thread live in
// isolate.h; here is only the handler's branch.
inline std::atomic<bool> culebra_g_signal_notify{false};
inline std::atomic<bool> culebra_g_signal_pending{false};

// Cancels and joins every isolate still running when a run ends
// (join_started_isolates, isolate_core.h), set by the first one started. The
// run boundaries call it (ScriptTeardownGuard): under JIT::exec, before the
// LLJIT whose code every isolate's body runs is freed. A hook, so a program
// that never starts an isolate links none of it.
inline std::atomic<void (*)()> isolate_teardown_join_hook{nullptr};

// True iff `f` is the process SIGINT flag (a Ctrl+C) rather than a per-isolate
// cancel — the poll uses this to pick the message and the one-shot consume.
inline bool is_sigint_flag(const std::atomic<bool>* f) {
  return f == &culebra_g_sigint;
}

// Async-signal-safe SIGINT handler: the first Ctrl+C latches the flag; a second
// one (while the first is still pending / unhandled) restores the default
// disposition and re-raises, so a wedged program that never reaches a safepoint
// can still be force-killed. Only atomic ops + signal()/raise() run here.
inline void _culebra_sigint_handler(int sig) {
  // Notify mode (Signal.notify): relay to the registered channel via the
  // delivery thread instead of throwing. No force-kill escalation — the program
  // opted to handle signals itself (Signal.reset() restores default behavior).
  if (culebra_g_signal_notify.load(std::memory_order_relaxed)) {
    culebra_g_signal_pending.store(true, std::memory_order_relaxed);
    return;
  }
  if (culebra_g_sigint.exchange(true)) {
    std::signal(sig, SIG_DFL);
    std::raise(sig);
  } else {
    // First Ctrl+C: wake the JIT/AOT loop safepoints (atomic store is
    // async-signal-safe). The slow path consumes the one-shot flag.
    culebra_g_wake.store(true);
  }
}

// Request a cooperative interrupt (a "Ctrl+C") from an embedder or test, without
// a real signal: set the throw flag AND the JIT/AOT wake flag, so a running loop
// — interpreter or JIT — stops at its next safepoint. The signal handler sets the
// same pair (plus the double-press force-kill escalation). Set both: the interp
// poll reads the throw flag directly; the inlined JIT safepoint reads only the
// wake flag (it can't cheaply read the per-thread flag).
inline void request_interrupt() {
  culebra_g_sigint.store(true);
  culebra_g_wake.store(true);
}

// Install the SIGINT handler and point the current (main) thread's Runtime at
// the global flag, so blocking channel waits and the statement poll observe
// Ctrl+C. CLI-only: embedders opt in by calling this.
//
// Per lane, not once in main(): the handler only sets a flag, so a lane with
// nothing polling it (`serve`, `lint`, `fmt`) would turn one Ctrl+C into two
// presses. A lane that polls calls this itself; one that does not leaves
// SIG_DFL, where a single press still stops it.
inline void install_sigint_handler() {
  current_runtime().interrupt_flag = &culebra_g_sigint;
  std::signal(SIGINT, _culebra_sigint_handler);
}

// Every path culebra hands the C runtime is a UTF-8 String, and on Windows the
// CRT reads a narrow path in the ANSI code page unless the locale says UTF-8:
// `é.txt` was created as `Ã©.txt`. LC_CTYPE only, so numbers keep the "C"
// format. Windows 10 1803 and later; on an older one the call fails and paths
// stay ANSI. argv and the environment already arrive through the wide APIs.
// CLI-only, like install_console_utf8: an embedder owns its process's locale.
inline void install_utf8_locale() {
#if defined(_WIN32)
  std::setlocale(LC_CTYPE, ".UTF8");
#endif
}

// A Windows console decodes output with its code page — on a localized install
// a legacy DBCS one (932 on ja-JP), which turns non-ASCII bytes into mojibake
// and lets an orphaned lead byte eat the ESC of a following `\x1b[y;xH`. The
// input CP follows so read_key returns non-ASCII keys as UTF-8 too. Restored at
// exit: a console left on 65001 changes behaviour for what runs in it next.
// CLI-only, like install_sigint_handler: embedders own their console.
inline void install_console_utf8() {
#if defined(_WIN32)
  static UINT saved_out, saved_in;  // static: the exit hook cannot capture
  UINT out = GetConsoleOutputCP();
  if (out == 0) return;  // no console attached (redirected output)
  UINT in = GetConsoleCP();
  if (out == CP_UTF8 && in == CP_UTF8) return;  // already UTF-8, nothing to undo
  if (!SetConsoleOutputCP(CP_UTF8)) return;
  SetConsoleCP(CP_UTF8);
  saved_out = out;
  saved_in = in;
  arm_exit_hook([] {
    SetConsoleOutputCP(saved_out);
    SetConsoleCP(saved_in);
  });
#endif
}

// The RT_RCDATA resource of an executable `culebra build --no-console` made.
constexpr uint16_t kNoConsoleResource = 0xC0;

// For such an executable, started by a double click: leave the console Windows
// made for it alone (one it shares with a shell stays), as its manifest has
// Windows 11 24H2 on make none. Either way a standard stream with nowhere to
// go is opened on NUL, so a print is dropped rather than an error. Before
// anything reads or sets the console.
inline void leave_own_console() {
#if defined(_WIN32)
  // MAKEINTRESOURCEW, which a NOUSER windows.h leaves out
  auto numbered = [](uintptr_t id) { return reinterpret_cast<LPCWSTR>(id); };
  if (!FindResourceW(nullptr, numbered(kNoConsoleResource),
                     numbered(10 /* RT_RCDATA */)))
    return;
  DWORD pid;
  bool own = GetConsoleProcessList(&pid, 1) == 1;
  struct Stream {
    DWORD id;
    FILE* file;
    const char* mode;
  };
  Stream streams[] = {{STD_INPUT_HANDLE, stdin, "r"},
                      {STD_OUTPUT_HANDLE, stdout, "w"},
                      {STD_ERROR_HANDLE, stderr, "w"}};
  bool dead[3];
  for (int i = 0; i < 3; i++) {
    HANDLE h = GetStdHandle(streams[i].id);
    DWORD mode;
    // (FILE_TYPE_UNKNOWN: no handle, or one that is no file)
    dead[i] = GetFileType(h) == FILE_TYPE_UNKNOWN ||
              (own && GetConsoleMode(h, &mode));
  }
  if (own) FreeConsole();
  for (int i = 0; i < 3; i++)
    if (dead[i]) (void)std::freopen("NUL", streams[i].mode, streams[i].file);
#endif
}

// Throw the cooperative Interrupted if an interrupt is pending — for blocking
// syscalls that poll between waits (interruptible stdin below). Checks the
// process SIGINT flag directly (like the JIT safepoint), so it works regardless
// of which Runtime is active — the JIT runs under a fresh RuntimeScope whose
// borrowed flag is null. A Ctrl+C is one-shot (consumed so a `catch` can
// resume); an isolate's cancel flag (this thread's borrowed flag, if any) stays
// sticky and keeps its own message.
inline void throw_if_interrupted() {
  auto* f = current_runtime().interrupt_flag;
  // Per-thread isolate cancel: sticky, its own message. Checked first so an
  // isolate thread reports its own cancel instead of consuming a Ctrl+C wake.
  if (f && !is_sigint_flag(f) && f->load(std::memory_order_relaxed)) {
    throw Interrupted("isolate cancelled");
  }
  // Ctrl+C: one-shot. Only the main/CLI context — whose interrupt_flag IS the
  // sigint flag, or is null under a borrowed JIT RuntimeScope — consumes it. An
  // isolate thread that merely saw the wake leaves the flag for the main thread.
  if (culebra_g_sigint.load(std::memory_order_relaxed) &&
      (!f || is_sigint_flag(f))) {
    _consume_sigint();
    throw Interrupted("interrupted");
  }
}

// Put back an interrupt a cleanup path caught and cannot re-throw: a drop
// body's cascade runs under a release, a dispose runs under an unwind, and
// throwing from either would cross what is already in flight. The next
// safepoint raises it instead. Only a Ctrl+C needs this — it is one-shot and
// the throw consumed it; an isolate's cancel flag is sticky and still set, so
// re-arming the process flag there would hand the main thread a press nobody
// made.
inline void rearm_interrupt() {
  auto* f = current_runtime().interrupt_flag;
  if (!f || is_sigint_flag(f)) request_interrupt();
}

// Whether a Ctrl+C or `flag`'s cancel is pending. `flag` is the watched
// thread's, captured by it: a watcher on another thread cannot read
// current_runtime() — it would get its own.
inline bool interrupt_fired(std::atomic<bool>* flag) {
  return culebra_g_sigint.load(std::memory_order_relaxed) ||
         (flag && flag->load(std::memory_order_relaxed));
}

// The same, for the current thread. Read-only: the one-shot consume + throw is
// throw_if_interrupted(), once a blocking loop has cleaned up.
inline bool interrupt_pending() {
  return interrupt_fired(current_runtime().interrupt_flag);
}

// --- Interruptible stdin --------------------------------------------------
//
// A plain `std::cin` read is not a cooperative safepoint: a program blocked
// waiting for stdin couldn't be stopped by a single Ctrl+C (only the second,
// force-killing press). These read the raw fd in a `poll` loop that wakes every
// ~200ms to honor the interrupt flag, throwing Interrupted if it fires — so a
// single Ctrl+C breaks a stdin wait too. `IO.stdin()` (read / lines) / `IO.input`
// (both backends) route through here. A thread-local buffer holds bytes read past a
// line so the next read sees them. POSIX only; Windows keeps the blocking
// `std::cin`/stdio path (not a current build target).

#if !defined(_WIN32)
inline std::string& _stdin_leftover() {
  static thread_local std::string buf;
  return buf;
}

// Wait for more bytes on fd 0, appending one chunk to the leftover buffer.
// Returns false at EOF. Polls the interrupt flag between (and on) waits.
inline bool _stdin_fill() {
  char chunk[65536];
  for (;;) {
    throw_if_interrupted();
    struct pollfd pfd{/*fd=*/0, /*events=*/POLLIN, /*revents=*/0};
    int r = ::poll(&pfd, 1, 200);
    if (r < 0) {
      if (errno == EINTR) continue;  // signal arrived → re-check the flag
      return false;                  // real poll error → treat as EOF
    }
    if (r == 0) continue;            // timeout → re-check the flag
    ssize_t n = ::read(0, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;        // EOF
    _stdin_leftover().append(chunk, static_cast<size_t>(n));
    return true;
  }
}
#endif

// Read all of stdin to EOF, interruptibly.
inline std::string read_stdin_all_interruptible() {
#if defined(_WIN32)
  std::string out;
  char chunk[65536];
  size_t n;
  while ((n = std::fread(chunk, 1, sizeof(chunk), stdin)) > 0)
    out.append(chunk, n);
  return out;
#else
  std::string out;
  out.swap(_stdin_leftover());       // take anything already buffered
  while (_stdin_fill()) {
    out += _stdin_leftover();
    _stdin_leftover().clear();
  }
  return out;
#endif
}

// Read up to `n` bytes from stdin, interruptibly. Returns fewer than `n` only
// at EOF (an empty string means immediate EOF). Shares the leftover buffer
// with the line reader, so the two interleave correctly.
inline std::string read_stdin_n_interruptible(size_t n) {
#if defined(_WIN32)
  // `n` is a ceiling, not a size to reserve: the String grows with what
  // arrives, as it does below.
  std::string out;
  int c;
  while (out.size() < n && (c = std::fgetc(stdin)) != EOF)
    out.push_back(static_cast<char>(c));
  return out;
#else
  std::string out;
  auto& buf = _stdin_leftover();
  while (out.size() < n) {
    if (buf.empty() && !_stdin_fill()) break;  // EOF
    size_t take = std::min(n - out.size(), buf.size());
    out.append(buf, 0, take);
    buf.erase(0, take);
  }
  return out;
#endif
}

// Read one line (without the trailing newline) interruptibly. Returns false at
// EOF with nothing read; a final unterminated line is returned once.
inline bool read_stdin_line_interruptible(std::string& out) {
  out.clear();
#if defined(_WIN32)
  int c;
  bool any = false;
  while ((c = std::fgetc(stdin)) != EOF) {
    any = true;
    if (c == '\n') break;
    out.push_back(static_cast<char>(c));
  }
  if (!out.empty() && out.back() == '\r') out.pop_back();
  return any;
#else
  auto& buf = _stdin_leftover();
  for (;;) {
    auto nl = buf.find('\n');
    if (nl != std::string::npos) {
      out.assign(buf, 0, nl);
      buf.erase(0, nl + 1);
      if (!out.empty() && out.back() == '\r') out.pop_back();
      return true;
    }
    if (!_stdin_fill()) {            // EOF
      if (buf.empty()) return false;
      out.swap(buf);                 // trailing line with no newline
      buf.clear();
      if (!out.empty() && out.back() == '\r') out.pop_back();
      return true;
    }
  }
#endif
}

// Serializes stdout/stderr writes so concurrent isolates don't interleave
// mid-line (`inspect` once = one atomic line). Process-wide.
inline std::mutex& stdio_mutex() {
  static std::mutex m;
  return m;
}

// Lazy-init a default-constructible T into a Runtime slot. The two-argument
// form is for a caller that already resolved the current Runtime — one
// thread-local lookup serving several substates instead of one apiece.
template <class T>
inline T& runtime_substate(Runtime& rt, RuntimeSlot slot) {
  if (!rt.substate[slot]) {
    rt.substate[slot] = new T();
    rt.substate_deleter[slot] = [](void* p) { delete static_cast<T*>(p); };
  }
  return *static_cast<T*>(rt.substate[slot]);
}
template <class T>
inline T& runtime_substate(RuntimeSlot slot) {
  return runtime_substate<T>(current_runtime(), slot);
}

// --- PRNG: one engine per Runtime ---

inline std::mt19937_64& random_engine() {
  auto& rt = current_runtime();
  if (!rt.random)
    rt.random.emplace(rt.random_seed ? *rt.random_seed
                                     : std::random_device{}());
  return *rt.random;
}

// Start this Runtime's draws over from `seed` (Random.seed, a Parallel
// element's own seed).
inline void reseed_random(Runtime& rt, uint64_t seed) {
  rt.random_seed = seed;
  rt.random.reset();
}

// The seed a worker spawned from this thread starts from: the next draw of
// this Runtime's engine, so after `Random.seed(n)` here, workers spawned in
// the same order draw the same numbers.
inline uint64_t child_random_seed() { return random_engine()(); }

// The `i`th of a family of seeds drawn once as `base` (a Parallel element's, a
// server pool thread's, an Audio noise stream's): base and index mixed by
// SplitMix64's finalizer, so neighbouring indices give unrelated streams.
inline uint64_t derive_random_seed(uint64_t base, uint64_t i) {
  uint64_t z = base + i * 0x9E3779B97F4A7C15ull;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

// --- Well-known property contract ---

// The release hook's name, and the method call that reaches it early. These
// are the only spellings of either in the runtime and the compiler
// (check_protocol_member_door.sh). `drop` itself is an ordinary member name:
// `x.drop()` releases only a receiver that has the hook and no `drop` of its
// own (Compiler::compile_release_call).
inline constexpr const char kDropHook[] = "__drop__";
inline constexpr const char kDropCall[] = "drop";

// Property names the runtime invokes behind the scenes:
//   __drop__  - release hook (called on last release / cycle break)
//   iter      - iterator constructor (returns an Iterator Object)
//   has_next  - iterator gate (Bool, called before each next)
//   next      - iterator advance (returns the next element)
// A Function bound to one of them must take no arguments. Anything else
// bound there is data that happens to use the name (a parsed
// `{"next": "…"}`), not a protocol member. The name set and error wording
// live here so the two backends can't drift.
//
// So a name's presence says nothing: the question every consumer asks is
// "is a Function there?", and it is answered in one place — the runtime's
// _protocol_member, with the two shape questions built on it
// (is_iterator_shaped asks it; has_iter_method asks the special table, which
// is filled through it). `has_next` once missed the binding
// check and a broken one reached a raw closure cast in the JIT (a jump
// through a Long payload); that cannot recur by omission now, because no
// cast happens off a bare key lookup — check_protocol_member_door.sh fails
// a probe that names one of these keys anywhere else.
inline bool is_well_known_prop(std::string_view name) {
  return name == kDropHook || name == "iter" || name == "has_next" ||
         name == "next";
}

// The two name-keyed answers a property store owes, packed for a site whose
// key is a compile-time literal: bit 0 — the well-known contract applies;
// bit 1 — the name is the release hook's, so the store registers the object
// for it.
inline int8_t prop_key_kind(std::string_view name) {
  return static_cast<int8_t>((is_well_known_prop(name) ? 1 : 0) |
                             (name == kDropHook ? 2 : 0));
}

// The effects transform (effects_transform.h) rewrites a body into a
// synthesized class and moves the variables of every scope a suspension
// splits to fields on the instance (PromotedLocals, state_lowering.h). These
// are the class names it emits; what tells such a class apart is not its
// name but its mark (is_lowered_state_class, parser.h).
inline constexpr std::string_view kEffectComputationClassPrefix = "_EffComp_";
inline constexpr std::string_view kEffectBodyClassPrefix = "_EffBody_";

// An effect fn's computation class is named for the fn and the place it is
// declared at; an error's trace names the class's frames by the fn again.
inline std::string effect_computation_class_name(std::string_view fn,
                                                 int64_t line, int64_t col) {
  return std::format("{}{}_{}_{}", kEffectComputationClassPrefix, fn, line,
                     col);
}
inline std::string_view effect_fn_of_computation_class(std::string_view cls) {
  if (!cls.starts_with(kEffectComputationClassPrefix)) return {};
  cls.remove_prefix(kEffectComputationClassPrefix.size());
  for (int i = 0; i < 2; i++) {  // the `_<line>_<col>` the name ends in
    auto at = cls.rfind('_');
    if (at == std::string_view::npos) return {};
    cls = cls.substr(0, at);
  }
  return cls;
}

// Whether `parse_path`, an AST node's parse label, is a lowering's: one
// re-parses its synthesized source under a `<stem#N>` label
// (next_fragment_label), which no user file path can be.
inline bool is_lowering_fragment(std::string_view parse_path) {
  return parse_path.starts_with('<') &&
         parse_path.find('#') != std::string_view::npos;
}

// The intrinsics the effect lowering writes and the compiler compiles in a
// lowering's fragment (Compiler::compile_lowering_intrinsic). A lowering
// re-parses the user's own text under the same label, so the names are
// reserved: no program declares one (lint::scope_diagnostics).
inline constexpr std::string_view kLoweringIntrinsics[] = {
    "__unbound", "__bound",   "__bound_in",     "__var",
    "__let",     "__declare", "__lowered_frame", "__lowered_storage"};
inline bool is_lowering_intrinsic(std::string_view name) {
  for (auto n : kLoweringIntrinsics)
    if (n == name) return true;
  return false;
}

// The packable scalars: each one's spellings and the fixed-width scalar its
// bytes are (scalar_bytes.h), whose width is both its size and its alignment
// in a record. The same names are the scalars a typed field is checked as.
struct PackableScalar {
  std::string_view name;
  std::string_view alias;  // a second spelling, or empty
  const scalar_bytes::Type* wire;
};
inline constexpr PackableScalar kPackableScalars[] = {
    {"Float32", "", scalar_bytes::find_type("f32")},
    {"Float64", "Float", scalar_bytes::find_type("f64")},
    {"Int8", "", scalar_bytes::find_type("i8")},
    {"Int16", "", scalar_bytes::find_type("i16")},
    {"Int32", "", scalar_bytes::find_type("i32")},
    {"Int64", "Long", scalar_bytes::find_type("i64")},
    {"Byte", "", scalar_bytes::find_type("u8")},
    {"Bool", "", scalar_bytes::find_type("bool")},
    {"UInt16", "", scalar_bytes::find_type("u16")},
    {"UInt32", "", scalar_bytes::find_type("u32")},
};
inline const PackableScalar* find_packable_scalar(std::string_view t) {
  for (const auto& s : kPackableScalars)
    if (t == s.name || (!s.alias.empty() && t == s.alias)) return &s;
  return nullptr;
}

// The zero value a typed instance field (`x: T` with no initializer) takes
// at construction, which the compiler writes into the bytecode every lane
// runs. A scalar's follows its bytes' kind, String's is '', and any other
// name's is nil.
enum class ZeroKind { Float, Bool, String, Long, Nil };
inline ZeroKind zero_kind_for_type(std::string_view type) {
  if (type == "String") return ZeroKind::String;
  const auto* scalar = find_packable_scalar(type);
  if (!scalar) return ZeroKind::Nil;
  switch (scalar->wire->kind) {
    case scalar_bytes::Kind::Float: return ZeroKind::Float;
    case scalar_bytes::Kind::Bool: return ZeroKind::Bool;
    case scalar_bytes::Kind::Signed:
    case scalar_bytes::Kind::Unsigned: return ZeroKind::Long;
  }
  return ZeroKind::Nil;
}

// The declared type of an instance field, in the form a Shape stores per slot
// and the emitter reads back. The scalars a tag alone decides are named here;
// `Named` is any other annotation a write is checked against, which the slot
// carries beside it (field_checked_by_name); `Any` checks nothing.
enum class FieldType : uint8_t { Any = 0, Float, Long, Bool, Named, Count };

inline FieldType field_type_for_annotation(std::string_view type) {
  if (type.empty()) return FieldType::Any;
  switch (zero_kind_for_type(type)) {
    case ZeroKind::Float: return FieldType::Float;
    case ZeroKind::Long: return FieldType::Long;
    case ZeroKind::Bool: return FieldType::Bool;
    case ZeroKind::String:
    case ZeroKind::Nil: break;
  }
  return FieldType::Any;
}

inline const char* field_type_name(FieldType t) {
  switch (t) {
    case FieldType::Float: return "Float";
    case FieldType::Long: return "Long";
    case FieldType::Bool: return "Bool";
    case FieldType::Any:
    case FieldType::Named:
    case FieldType::Count: break;
  }
  return "Any";
}

// The annotation a write to a field declared `type` (lowered against the
// Generic parameters in scope) is checked against by name, as an argument is
// against its parameter's — each fixed-width spelling in it written as the
// scalar it stands for (`Int32?` is `Long?`) — or empty: for a scalar alone
// (its tag decides), for none, and for one that admits `Any`.
inline std::string field_checked_annotation(std::string_view type) {
  if (type.empty() || field_type_for_annotation(type) != FieldType::Any)
    return {};
  std::string out;
  for (auto alt : split_union_types(type)) {
    bool optional = !alt.empty() && alt.back() == '?';
    if (optional) alt.remove_suffix(1);
    if (alt == "Any") return {};
    auto scalar = field_type_for_annotation(alt);
    if (!out.empty()) out += " | ";
    out += scalar != FieldType::Any ? field_type_name(scalar) : alt;
    if (optional) out += '?';
  }
  return out;
}

// What the runtime does with a well-known name, as the contract error and
// lint say it: a method written under one for another purpose is told why
// the name is taken.
inline std::string_view well_known_prop_use(std::string_view name) {
  if (name == kDropHook)
    return "the runtime calls it when the object is released";
  if (name == "iter") return "a `for` calls it for the iterator it walks";
  if (name == "has_next") return "a `for` calls it before each element";
  if (name == "next") return "a `for` calls it for each element";
  return {};  // not one of is_well_known_prop's names
}

inline std::string well_known_prop_contract_text(std::string_view name) {
  return culebra::format(
      "'{}' must be a Function taking no arguments: {}. Give a function that "
      "takes arguments another name.",
      name, well_known_prop_use(name));
}

[[noreturn]] inline void throw_well_known_prop_contract_error(
    std::string_view name) {
  throw CulebraError("DropContractError",
                     "type error: " + well_known_prop_contract_text(name));
}

// A trait default under the release hook's name would never run: a class
// releases by its own hook, and no default stands in for one (a trait is
// declared, and redeclared, after instances exist). Refused where it is
// declared (a DropContractError, "type error: " and this) instead of being
// accepted and silent.
inline std::string drop_hook_trait_default_text() {
  const std::string hook = kDropHook;
  return "'" + hook +
         "' cannot be a trait default: the runtime runs a class's own `" +
         hook + "`, never a default. Define it on the class.";
}

// --- Iterator protocol diagnostics (docs/language.md §18.5) ---
//
// Raised where an iterator is OPENED — the for-in iterable expression, or
// the point a lazy chain first drives its upstream. Single-sourced here so
// interp and JIT/AOT report the identical kind and wording; each backend
// supplies the position (0/0 leaves it to the positionless-error backfill).
[[noreturn]] inline void throw_iter_not_object(int64_t line = 0, int64_t col = 0) {
  throw CulebraError("TypeError",
                     "type error: iter() did not return an Object", line, col);
}

[[noreturn]] inline void throw_iter_missing_protocol(int64_t line = 0,
                                                     int64_t col = 0) {
  throw CulebraError("TypeError",
                     "type error: iterator missing has_next()/next()", line,
                     col);
}

// --- trait / protocol registry (§15) ---
//
// A trait declares a set of required methods. A class conforms to a
// trait when it has every required method (matching arity) — Go /
// Python `__str__` style structural conformance, no `impl` block.
// Default methods (`has_default = true`) are supplied by the trait
// itself and do NOT need to be on the class.

struct TraitMethod {
  std::string name;
  size_t arity;          // declared positional arity (excluding `self`)
  bool has_default;
};

struct TraitDef {
  std::string name;
  std::vector<TraitMethod> methods;
  // Supertrait names (`trait Ord: Eq` → {"Eq"}); their methods are
  // flattened into `methods` at register_trait time so conformance and
  // dispatch stay single-set look-ups. Empty on the JIT/AOT path, which
  // flattens at runtime via culebra_runtime_register_trait_super.
  std::vector<std::string> supertraits;
};

// Process-wide registry. Trait declarations register here; type_matches
// / multifn_specificity consult it on each lookup. Keyed by trait name.
// Guarded by trait_mutex(): host threads can declare traits and look
// them up concurrently (mt_smoke exercises this).
inline std::shared_mutex& trait_mutex() {
  static std::shared_mutex m;
  return m;
}

inline std::unordered_map<std::string, TraitDef>& trait_registry() {
  static std::unordered_map<std::string, TraitDef> reg;
  return reg;
}

// Which traits one class conforms to, answered on first ask (the walk over
// its method set is not free). It hangs off the class's meta
// (JitSpecialTable::conformance), not off a table keyed by class name: two
// classes can share a name — a wrapped C++ class and a declared one, or the
// same declaration re-entered in two scopes — and would otherwise share an
// answer. `gen` stamps the answers with trait_generation() so a later trait
// declaration, which can flip an earlier "no", discards them. Guarded by
// trait_mutex().
struct TraitConformance {
  std::unordered_map<std::string, bool> by_trait;
  uint64_t gen = 0;
};

// Bumped on every trait registration; see TraitConformance.
inline uint64_t& trait_generation() {
  static uint64_t gen = 1;
  return gen;
}

// Bumped on every trait registration and every default method registered or
// dropped, in any Runtime: stamps the defaults a class's special table holds
// (JitSpecialTable::defaults_gen). Atomic, as a table is checked against it
// without trait_mutex().
inline std::atomic<uint64_t>& trait_default_generation() {
  static std::atomic<uint64_t> gen{1};
  return gen;
}

// Merge a supertrait's methods into `def` (dedup by name, keeping
// `def`'s own entries). The supertrait must already be registered —
// declaration order guarantees this for `trait Ord: Eq`. Unknown
// supers are silently skipped (best-effort). Caller holds trait_mutex().
inline void merge_supertrait_into(TraitDef& def, const std::string& super) {
  auto& reg = trait_registry();
  auto it = reg.find(super);
  if (it == reg.end()) return;
  for (const auto& m : it->second.methods) {
    bool present = false;
    for (const auto& e : def.methods)
      if (e.name == m.name) { present = true; break; }
    if (!present) def.methods.push_back(m);
  }
}

inline void register_trait(TraitDef def) {
  std::unique_lock lock(trait_mutex());
  // Flatten supertrait methods (trait inheritance) so conformance is a
  // single-set check. JIT/AOT carries empty supertraits and instead
  // merges via culebra_runtime_register_trait_super after registration.
  for (const auto& super : def.supertraits) merge_supertrait_into(def, super);
  trait_registry()[def.name] = std::move(def);
  ++trait_generation();
  trait_default_generation().fetch_add(1, std::memory_order_relaxed);
}

inline const TraitDef* lookup_trait(std::string_view name) {
  std::shared_lock lock(trait_mutex());
  auto& reg = trait_registry();
  auto it = reg.find(std::string(name));
  return it == reg.end() ? nullptr : &it->second;
}

// Snapshot every registered trait name under a read lock so the caller
// can iterate the names without holding trait_mutex. Used by interp /
// JIT multifn warm-up where the inner `type_matches` call re-acquires
// the mutex for cache writes — holding it across the loop would
// deadlock. Returns an empty vector with no allocation if the registry
// is empty (= the common case for trait-free programs).
inline std::vector<std::string> snapshot_trait_names() {
  std::shared_lock lock(trait_mutex());
  auto& reg = trait_registry();
  if (reg.empty()) return {};
  std::vector<std::string> names;
  names.reserve(reg.size());
  for (const auto& [n, _] : reg) names.push_back(n);
  return names;
}

// Built-in conformance: hard-coded table of which primitive type
// labels conform to which built-in traits. Lets `fn show(x: Stringer)`
// accept Long / String / Array / ... without each builtin needing a
// class-instance wrapper. Only the three built-in traits are
// supported here — user-declared traits still operate solely on
// class instances. Returns false for unknown traits, leaving
// type_matches to fall back to the registered-trait path.
inline bool builtin_conforms_to_trait(std::string_view type_label,
                                       std::string_view trait_name) {
  if (trait_name == "Stringer") {
    // Every value culebra can produce has a `to_string` interpretation
    // via the runtime display path; expose that uniformly.
    return type_label == "Nil" || type_label == "Bool" ||
           type_label == "Long" || type_label == "Float" ||
           type_label == "String" || type_label == "StringView" ||
           type_label == "Array" || type_label == "Tuple" ||
           type_label == "Set" || type_label == "Tensor" ||
           type_label == "Function";
  }
  if (trait_name == "Eq") {
    // Equality is defined on every primitive (value-based) and
    // reference types compare by identity — covers all builtins.
    return type_label == "Nil" || type_label == "Bool" ||
           type_label == "Long" || type_label == "Float" ||
           type_label == "String" || type_label == "StringView" ||
           type_label == "Array" || type_label == "Tuple" ||
           type_label == "Set" || type_label == "Tensor";
  }
  if (trait_name == "Comparable") {
    // What `<` orders: the value primitives, and a Tuple pair by pair
    // (as it is Hashable element by element).
    return type_label == "Bool" || type_label == "Long" ||
           type_label == "Float" || type_label == "String" ||
           type_label == "StringView" || type_label == "Tuple";
  }
  if (trait_name == "StringLike") {
    // Byte-readable string flavors: owning `String` and the borrowed
    // `StringView`. User classes that want to be string-substitutable
    // also satisfy this via structural conformance on `to_string_view`.
    return type_label == "String" || type_label == "StringView";
  }
  if (trait_name == "Hashable") {
    // Mirrors what _jit_try_hash actually hashes: every value
    // primitive plus Tuple (hash combines element hashes). Mutable
    // containers (Array / Set / Object / Function / Tensor) stay out
    // — they throw at hash time today and shouldn't pretend otherwise.
    return type_label == "Nil" || type_label == "Bool" ||
           type_label == "Long" || type_label == "Float" ||
           type_label == "String" || type_label == "StringView" ||
           type_label == "Tuple";
  }
  if (trait_name == "Iterable") {
    // Anything `for x in y` accepts. Primitive collections expose
    // `iter()` — String/StringView via string_builtins, Array via the
    // array iterator wrapper, Object via ObjectValue::builtins() (a
    // bare `{...}` literal still has the default key iterator), Set
    // and Tuple via their runtime-built iterator wrappers.
    return type_label == "String" || type_label == "StringView" ||
           type_label == "Array" || type_label == "Tuple" ||
           type_label == "Set" || type_label == "Object";
  }
  return false;
}

// An enum variant is `Eq` and `Hashable` by construction: it has no method
// table to supply them, and its identity is the (enum, variant, payload)
// tuple — hashed and compared as a class deriving both would be.
inline bool enum_variant_conforms_to_trait(std::string_view trait_name) {
  return trait_name == "Eq" || trait_name == "Hashable";
}

// A `desc(x)` is `x` turned round (Rust's `Reverse<T>`): it compares, hashes
// and orders as `x` does, so it conforms to the three traits that say so,
// whatever `x` is — a `desc` of an Array raises where its hash is asked, as
// a variant holding one does.
inline bool desc_conforms_to_trait(std::string_view trait_name) {
  return trait_name == "Eq" || trait_name == "Hashable" ||
         trait_name == "Comparable";
}

// Structural conformance check: `class_methods` maps method name to
// arity for the class under test. The class conforms when every
// non-default method on `trait` is matched by name and the class
// method accepts at least `trait_arity` positional args. Default
// methods don't need a class-side definition — the trait provides
// them and the dispatcher falls through.
//
// The arity check is one-sided (`class_arity >= trait_arity`) to
// accept class methods that carry extra parameters with defaults
// or a `**kwargs` rest. Strict equality would reject `class C {
// foo(a, **rest) }` against `trait T { foo(a) }`, since the
// class-side walk on the JIT path counts the `**rest` toward
// JitClosure::arity. The runtime call site still verifies actual
// argument counts, so an over-strict class signature surfaces as
// ArityError at call time rather than DispatchError.
inline bool class_conforms_to_trait(
    const std::unordered_map<std::string, size_t>& class_methods,
    const TraitDef& trait) {
  for (const auto& m : trait.methods) {
    if (m.has_default) continue;
    auto it = class_methods.find(m.name);
    if (it == class_methods.end() || it->second < m.arity) return false;
  }
  return true;
}

// Built-in trait declarations evaluated at the top of every program
// (interp + JIT): the ones with no default worth leaving out — `Stringer`,
// `StringLike`, `Hashable`, `Iterator`, `Iterable` — small enough to inline
// as a const string, structurally usable by any class that ships the right
// methods. A built-in trait whose defaults no program should carry unless it
// can use them is a unit instead (builtin_trait_units below).
inline std::string_view builtin_traits_preamble() {
  static constexpr std::string_view src = R"culebra(
trait Stringer {
  to_s() -> String
}
trait StringLike {
  to_string_view() -> StringView
}
trait Hashable {
  hash() -> Long
}
trait Iterator {
  has_next() -> Bool
  next() -> Any
  dispose() {}
}
trait Iterable {
  iter() -> Iterator
}
)culebra";
  return src;
}

// A built-in trait whose defaults a program should carry only if it can reach
// one (Dir's alone are a third of a built hello). The stdlib splice declares
// it ahead of its modules, in every lane, where the program can
// (stdlib/preamble.h, builtin_trait_unit_selected); a program still reaches
// it the way it reaches the traits above, with no import. A default runs
// when something calls it by name: the program, through one of `called`, or
// the library itself, through one of `library_calls` on a value that
// conforms — and then wherever such a value can exist, which is where the
// program names every method `required` lists (those without a default).
// culebra_preamble_cc holds the lists to the declaration.
struct BuiltinTraitUnit {
  std::string_view name;  // the splice entry, baked as culebra_preamble_<name>
  std::string_view trait;
  std::span<const std::string_view> required;
  std::span<const std::string_view> called;
  std::span<const std::string_view> library_calls;
  std::string_view source;
};

inline constexpr std::string_view kEqTraitSource = R"culebra(
trait Eq {
  eq(other) -> Bool
  neq(other) -> Bool { !self.eq(other) }
}
)culebra";

inline constexpr std::string_view kComparableTraitSource = R"culebra(
trait Comparable {
  cmp(other) -> Long
  lt(other) -> Bool { self.cmp(other) < 0 }
  le(other) -> Bool { self.cmp(other) <= 0 }
  gt(other) -> Bool { self.cmp(other) > 0 }
  ge(other) -> Bool { self.cmp(other) >= 0 }
}
)culebra";

inline constexpr std::string_view kDirTraitSource = R"culebra(
trait Dir {
  read(path) -> String
  list_dir(path) -> Array
  exists(path) -> Bool
  is_file(path) -> Bool
  is_dir(path) -> Bool
  files() -> Array {
    mut out = []
    mut todo = ['']
    while !todo.empty() {
      let dir = todo.pop()
      for name in self.list_dir(dir) {
        let p = dir == '' ? name : "{dir}/{name}"
        if self.is_dir(p) {
          todo.push(p)
        } else if self.is_file(p) {
          out.push(p)
        }
      }
    }
    out.sorted()
  }
  glob(pattern: StringLike) -> Array {
    let pat = to_string(pattern)
    let segs = pat.split('/').filter(|s| s != '' && s != '.').map(|s| to_string(s))
    if pat.starts_with('/') || pat.starts_with("\\") || segs.any(|s| s == '..') {
      return []
    }
    let pchars = segs.map(|s| s.code_points().collect())
    let seg_match = fn (p, n) {
      mut pi = 0
      mut ni = 0
      mut star = -1
      mut mark = 0
      while ni < n.size() {
        mut step = 0
        if pi < p.size() && p[pi] == 42 {
          star = pi
          mark = ni
          pi += 1
          continue
        }
        mut close = p.size()
        if pi < p.size() && p[pi] == 91 {
          close = pi + 1
          while close < p.size() && p[close] != 93 {
            close += 1
          }
        }
        if close < p.size() {
          mut k = pi + 1
          let neg = k < close && (p[k] == 33 || p[k] == 94)
          k += 1 if neg
          mut hit = false
          while k < close {
            if k + 2 < close && p[k + 1] == 45 {
              hit = hit || (n[ni] >= p[k] && n[ni] <= p[k + 2])
              k += 3
            } else {
              hit = hit || p[k] == n[ni]
              k += 1
            }
          }
          step = hit != neg ? close + 1 - pi : 0
        } else if pi < p.size() && (p[pi] == 63 || p[pi] == n[ni]) {
          step = 1
        }
        if step > 0 {
          pi += step
          ni += 1
        } else if star >= 0 {
          mark += 1
          pi = star + 1
          ni = mark
        } else {
          return false
        }
      }
      while pi < p.size() && p[pi] == 42 {
        pi += 1
      }
      pi == p.size()
    }
    let path_match = fn (pi, ns, ni) {
      return ni == ns.size() if pi == segs.size()
      if segs[pi] == '**' {
        for k in ni..=ns.size() {
          return true if fn(pi + 1, ns, k)
        }
        return false
      }
      ni < ns.size() && seg_match(pchars[pi], ns[ni].code_points().collect()) && fn(pi + 1, ns, ni + 1)
    }
    self.files().filter(|f| path_match(0, f.split('/'), 0))
  }
  size(path) -> Long {
    if !self.is_file(path) {
      __raise('IOError', self.is_dir(path) ? "Dir.size: '{path}' is a directory" : "Dir.size: no such file '{path}'")
    }
    self.read(path).size()
  }
  read_at(path, at: Long, size: Long) -> String {
    if !self.is_file(path) {
      __raise('IOError', self.is_dir(path) ? "Dir.read_at: '{path}' is a directory" : "Dir.read_at: no such file '{path}'")
    }
    let all = self.read(path)
    let len = all.size()
    if at < 0 || size < 0 || at > len || size > len - at {
      __raise('IndexError', "Dir.read_at: {size} bytes from {at} are not all in '{path}' ({len} bytes)")
    }
    to_string(all.slice(at, at + size))
  }
  copy_to(dest: String | Path) {
    let root = to_string(dest)
    let win = FS.sep() == "\\"
    let paths = self.files().map(|f| to_string(f))
    for path in paths {
      let segs = (win ? path.tr("\\", '/') : path).split('/')
      if path.starts_with('/') || path.starts_with("\\") || (win && path.contains(':')) || segs.any(|s| s == '' || s == '.' || s == '..') {
        __raise('ValueError', "copy_to: '{path}' is not a path inside the directory")
      }
    }
    FS.mkdir(root)
    for path in paths {
      let target = FS.join(root, path)
      FS.mkdir(FS.dirname(target))
      FS.write(target, self.read(path))
    }
  }
}
)culebra";

inline std::span<const BuiltinTraitUnit> builtin_trait_units() {
  // The operators read a class's own `eq` and `cmp` (JitSpecialTable), so
  // nothing but the program calls these two traits' defaults.
  static constexpr std::string_view kEqRequired[] = {"eq"};
  static constexpr std::string_view kEqCalled[] = {"neq"};
  static constexpr std::string_view kComparableRequired[] = {"cmp"};
  static constexpr std::string_view kComparableCalled[] = {"lt", "le", "gt",
                                                          "ge"};
  static constexpr std::string_view kDirRequired[] = {
      "read", "list_dir", "exists", "is_file", "is_dir"};
  // Compress.zip asks a Dir for its files(), server.static for a size().
  static constexpr std::string_view kDirLibraryCalls[] = {"files", "size"};
  static constexpr BuiltinTraitUnit kUnits[] = {
      {"__EqTrait", "Eq", kEqRequired, kEqCalled, {}, kEqTraitSource},
      {"__ComparableTrait", "Comparable", kComparableRequired,
       kComparableCalled, {}, kComparableTraitSource},
      {"__DirTrait", "Dir", kDirRequired, {}, kDirLibraryCalls,
       kDirTraitSource}};
  return kUnits;
}

// The unit that declares `trait`, or null.
inline const BuiltinTraitUnit* builtin_trait_unit_for(std::string_view trait) {
  for (const auto& u : builtin_trait_units())
    if (u.trait == trait) return &u;
  return nullptr;
}


// The kinds of error the engine and the standard library raise. As a type
// name each takes an error of that kind — `catch IOError`, `e: TypeError` —
// which is an Object carrying the kind and not an instance of a class: the
// Object a handler makes of an engine error (the library's culebra-source
// modules raise those too, with `__raise`), and the one a program throws as
// `{kind: 'IOError', ...}`. The list is
// closed because a type name answers for the fields every class of that name
// declares: a name a classless Object also answers to can promise nothing
// about a program's class of the same name (vm::Compiler::
// settle_class_names), like a stdlib type's. An error of a kind this list
// lacks is still caught by its shape, `catch {kind: 'X'}`. Sorted;
// tools/checks/check_error_kinds.sh holds it to the kinds the sources raise.
inline bool is_error_kind_name(std::string_view name) {
  static constexpr std::string_view kNames[] = {
      "ArgParseError", "ArgParseHelp", "ArityError", "AssertionError",
      "AttributeError",
      "CapacityError", "ChannelError", "ClosedError", "CycleError",
      "DispatchError", "DropContractError", "EffectError", "ExitError",
      "FSTError", "HttpError", "IOError", "ImmutableError",
      "ImportError", "IndexError", "InternalError", "Interrupted", "IrError",
      "KauaiError", "KeyError", "LLMError", "LlamaError", "NameError", "NetError",
      "NilError",
      "PEGError", "ParallelError", "ProcessError", "RecursionError",
      "RegexError", "RuntimeError", "SQLiteError", "SearchError", "SendError",
      "ShadowError", "StateMachineError", "SyntaxError", "TypeError",
      "ValueError", "VmError", "ZeroDivisionError"};
  static_assert(std::ranges::is_sorted(kNames));
  return std::ranges::binary_search(kNames, name);
}

// --- Multimethod dispatch (shared between interp and JIT) ---

// The names of the built-in types (rt's _culebra_type_tags keys the same set
// to their tags). As a parameter's annotation such a name takes only its own
// values, and those of the built-in types that are part of it
// (builtin_supertype_of), whatever a class or variant is called.
inline bool is_builtin_type_name(std::string_view n) {
  return n == "Nil" || n == "Bool" || n == "Long" || n == "Float" ||
         n == "String" || n == "StringView" || n == "Array" ||
         n == "Object" || n == "Function" || n == "Tensor" || n == "Tuple" ||
         n == "Set";
}

// The built-in type whose values a built-in type's values also are, or
// empty: a StringView is a String in its other representation
// (docs/language.md §18.1), so whatever asks for a `String` takes one. The
// dispatch scorer reads it here and rt's _culebra_type_tags as tags.
constexpr std::string_view builtin_supertype_of(std::string_view n) {
  return n == "StringView" ? std::string_view("String") : std::string_view{};
}

// One argument as dispatch sees it: the dynamic type label plus, for an
// enum variant, its parent enum. The enum rides on the argument because
// two enums may declare the same variant name, so only the value knows
// which one this is (docs/language.md §14, "Sum types").
struct ArgType {
  std::string_view name;
  std::string_view enum_name;  // empty unless `name` is an enum variant
  // The conformance cache of the class this argument is an instance of, so
  // scoring a trait param can read what _jit_conforms_to_trait already
  // resolved (the warm-up in _jit_multifn_resolve). Null for a primitive or a
  // bare Object literal: neither has a class meta, and both are answered by
  // the built-in table instead.
  TraitConformance* conformance = nullptr;
  // The error kind a classless Object carries (is_error_kind_name), which
  // its label — `Object` — does not say.
  std::string_view error_kind = {};
  // Whether the value is an Object. Its label is then its class's or
  // variant's name, which may be a built-in type's (`class Long`), and no
  // Object is that type.
  bool object = false;
  // A class instance whose traits are its own, not its class's (a function
  // in a field): `conformance` is its class's and does not answer for it,
  // so a trait param scores no match until a table made for this argument
  // takes its place (_jit_multifn_resolve's warm-up).
  bool answers_itself = false;
};

// A (param_type, arg) pair's score: the tier (higher = more specific, -1 =
// no match) and, where a union demoted its matched alternative to the union
// tier, that alternative's own tier (`within`; 0 otherwise).
struct DispatchScore {
  int tier = -1;
  int within = 0;
};

// Specificity score for a (param_type, arg) pair. multifn_pick compares
// tiers, and reads `within` only to separate two overloads the tiers and
// arities leave even.
//
// See the tier table below for the order. A concrete `Long` param wins
// over `Long | Float`; `Array<Long>` wins over bare `Array` when both
// happen to match.
//
// `Object` param is a catch-all for class instances ONLY (matches
// type_matches: primitives stay -1 so pick doesn't claim a match
// that the post-pick check_type would reject).
//
// Generic param (`Array<Long>`) matches an arg whose type label
// equals the outer name (`Array`) — element info isn't on the arg
// side in the MVP, so it tie-breaks only against bare `Array`.
inline DispatchScore multifn_specificity(std::string_view param_type,
                                         ArgType arg) {
  // Tiers (×2 from the pre-trait era so trait can slot strictly
  // between Object and Union):
  //   0  Any
  //   2  Object catch-all (class instance via `Object` param)
  //   3  trait conformance
  //   4  Union exact (downgrade from any alt above this tier)
  //   5  the type an argument's type is part of: the parent enum of a
  //      variant arg, `String` for a StringView arg
  //   6  concrete exact / Generic outer-only / bare dict via Object param
  //   7  `Enum.Variant` — the variant of that one enum; an error Object
  //      under its kind's name
  //   8  Generic full match (param has args and outer matches concrete)
  //
  // A union scores its best alternative. One that matched above the union
  // tier comes down to it, so the same name spelled bare outranks the
  // union, and keeps what it scored as `within`; lower tiers pass through.
  auto in_union = [](DispatchScore best) {
    return best.tier >= 5 ? DispatchScore{4, best.tier} : best;
  };
  auto better = [](DispatchScore a, DispatchScore b) {
    return a.tier != b.tier ? a.tier > b.tier : a.within > b.within;
  };
  if (param_type.empty() || param_type == "Any") return {0};
  // Union branch must use the depth-aware top-level check — a bare
  // `find('|')` on `Array<Long | Float>` triggers the branch but
  // split_union_types yields one candidate, causing self-recursion.
  if (has_toplevel_pipe(param_type)) {
    DispatchScore best;
    for (auto cand : split_union_types(param_type)) {
      auto s = multifn_specificity(cand, arg);
      if (better(s, best)) best = s;
    }
    return in_union(best);
  }
  // Composite bound (`A + B`): all-of. The arg must satisfy every
  // part; score is the best part's tier (parts are traits → 3).
  if (has_toplevel_plus(param_type)) {
    int best = -1;
    for (auto part : split_intersection_types(param_type)) {
      int s = multifn_specificity(part, arg).tier;
      if (s < 0) return {};
      if (s > best) best = s;
    }
    return {best};
  }
  // Function type `fn(...) -> R`: ranks as `Function` does (structural
  // callable). Checked before `?` so an `fn(A) -> B?` param isn't read as
  // optional.
  if (is_fn_type(param_type)) return multifn_specificity("Function", arg);
  // `T?` Optional sugar = `T | Nil`, scored as that two-alt Union: a Nil
  // arg is the `Nil` alternative's exact match, anything else scores `T`.
  if (!param_type.empty() && param_type.back() == '?') {
    if (!arg.object && arg.name == "Nil") return in_union({6});
    return in_union(
        multifn_specificity(param_type.substr(0, param_type.size() - 1), arg));
  }
  // Generic: outer-match against arg label (arg side carries no
  // type args today, so the args part only tie-breaks against bare
  // outer-only annotations).
  if (param_type.find('<') != std::string_view::npos) {
    auto base = multifn_specificity(parse_generic_head(param_type).outer, arg);
    if (base.tier == 6) base.tier = 8;
    return base;
  }
  if (param_type == "Object") {
    if (!arg.object) return {};
    return {arg.conformance ? 2 : 6};  // instance catch, else bare dict exact
  }
  // A built-in type takes its own values (type_matches), and those of the
  // built-in type that is part of it one tier down, as a variant's enum
  // takes the variant: a StringView under `String`, so a `StringView`
  // overload outranks a `String` one for a view. An Object labeled with
  // the name, a class or variant called `Long`, is no `Long`.
  // A callable class instance satisfies `Function` (Option A: structural
  // callable), so any Object scores at the Object-catch tier there and the
  // value-aware post-pick check_type confirms it has `__call__`; an exact
  // class overload (6) still outranks this catch.
  if (is_builtin_type_name(param_type)) {
    if (!arg.object) {
      if (param_type == arg.name) return {6};
      if (param_type == builtin_supertype_of(arg.name)) return {5};
      return {};
    }
    return param_type == "Function" ? DispatchScore{2} : DispatchScore{};
  }
  if (param_type == arg.name) return {6};
  // An error under its kind's name: a narrower claim than the Object it also
  // is, so it outranks an `Object` param taking the same value — and only
  // that. How the Object scores anywhere else is what it was before the
  // kind had a name, a dict that merely carries a `kind` included. A
  // program's trait of that name is answered as a trait, below.
  if (!arg.error_kind.empty() && param_type == arg.error_kind &&
      !lookup_trait(param_type))
    return {7};
  // The two enum spellings. `Result` takes any of its variants, so it
  // ranks below the variant named outright; `Result.Ok` answers both
  // halves, so it outranks the bare `Ok` any enum's variant satisfies.
  if (!arg.enum_name.empty()) {
    if (param_type == arg.enum_name) return {5};
    auto q = parse_qualified_variant(param_type);
    if (!q.enum_name.empty()) {
      return q.enum_name == arg.enum_name && q.variant == arg.name
                 ? DispatchScore{7}
                 : DispatchScore{};
    }
  }
  // Trait conformance: a registered trait scores below concrete and
  // below Union exact, but above the bare-Object catch.
  if (lookup_trait(param_type)) {
    // No class meta (a primitive, or a bare Object literal whose builtins
    // lend it `iter` and the like): the built-in table answers, as
    // _jit_conforms_to_trait has it.
    if (!arg.conformance)
      return builtin_conforms_to_trait(arg.name, param_type)
                 ? DispatchScore{3}
                 : DispatchScore{};
    if (arg.answers_itself) return {};
    // Read-only path: `multifn_specificity` only reads the class's cache and
    // returns -1 on miss (the warm-up in _jit_multifn_resolve is what fills
    // it, through _jit_conforms_to_trait). Take a shared lock so dispatchers
    // don't serialize on this hot path.
    std::shared_lock lock(trait_mutex());
    if (arg.conformance->gen != trait_generation()) return {};
    auto it = arg.conformance->by_trait.find(std::string(param_type));
    if (it != arg.conformance->by_trait.end())
      return it->second ? DispatchScore{3} : DispatchScore{};
    return {};
  }
  return {};
}

// Can this annotation reach the `lookup_trait` branch above? Mirrors the
// decomposition arm for arm — kept here so a new arm there is a line away
// from the answer. A dispatcher warms the conformance cache only for tables
// where this is true, and the trait branch reads that cache read-only, so a
// shallower test (is the whole annotation a trait name?) would stop warming
// for a trait spelled inside a union and mis-score class instances there.
inline bool param_type_mentions_trait(std::string_view t) {
  if (t.empty() || t == "Any") return false;
  if (has_toplevel_pipe(t)) {
    for (auto cand : split_union_types(t))
      if (param_type_mentions_trait(cand)) return true;
    return false;
  }
  if (has_toplevel_plus(t)) {
    for (auto part : split_intersection_types(t))
      if (param_type_mentions_trait(part)) return true;
    return false;
  }
  if (is_fn_type(t)) return false;
  if (t.back() == '?') return param_type_mentions_trait(t.substr(0, t.size() - 1));
  if (t.find('<') != std::string_view::npos)
    return param_type_mentions_trait(parse_generic_head(t).outer);
  if (is_builtin_type_name(t)) return false;  // scored before the trait arm
  return lookup_trait(t) != nullptr;
}

// Pick the most specific matching entry. Returns:
//   idx >= 0  : matching entry index
//   -1        : no match
//   -2        : ambiguous (tie at the top)
// `params_of(entry)` must return a container of (regular) param-type
// strings; `is_variadic_of(entry)` reports whether the entry has a
// `*args` catch-all. A variadic entry matches any arity >= its regular
// count; the surplus positions score as Any (0), and on an otherwise
// exact tie a non-variadic (fixed-arity) entry wins.
// `min_arity_of(entry)` returns how many regular params are *required* (have no
// default). A fixed-arity entry matches arg counts in `[min, params.size()]`;
// the unsupplied tail is filled by each param's default at call time. A
// variadic entry matches any arity >= its required count. Among equal-
// type-specificity fixed-arity matches, the entry that fills fewer params by
// default (smaller regular count) wins. Entries still even are compared by
// what their union alternatives scored on their own (DispatchScore::within),
// and a genuine tie there is ambiguous.
//
// `names_of(entry)` returns the regular param names (parallel to params_of) and
// `kwarg_keys` lists the keyword-argument names supplied at the call. A required
// param not covered by a positional argument may instead be covered by a kwarg
// of the same name (CLOS-style: keywords contribute to *applicability* only).
// Selection still scores on positional args, so overloads that differ only by
// keyword are ambiguous — a deliberate, runtime-dispatch-friendly choice.
template <class Entry, class ParamsOf, class IsVariadic, class MinArityOf,
          class NamesOf>
inline int64_t multifn_pick(const std::vector<Entry>& methods,
                             const std::vector<ArgType>& arg_types,
                             const std::vector<std::string_view>& kwarg_keys,
                             ParamsOf params_of, IsVariadic is_variadic_of,
                             MinArityOf min_arity_of, NamesOf names_of) {
  auto has_kwarg = [&](std::string_view n) {
    for (auto k : kwarg_keys) if (k == n) return true;
    return false;
  };
  std::vector<DispatchScore> score(arg_types.size());
  std::vector<DispatchScore> best_score(arg_types.size());
  size_t best_idx = 0;
  bool have_best = false;
  bool best_variadic = false;
  size_t best_regular = 0;
  bool ambiguous = false;
  for (size_t i = 0; i < methods.size(); i++) {
    const auto& params = params_of(methods[i]);
    bool variadic = is_variadic_of(methods[i]);
    size_t min_a = min_arity_of(methods[i]);
    // Too many positional args (a fixed-arity entry can't absorb them).
    if (!variadic && arg_types.size() > params.size()) continue;
    // Every required param past the positional prefix must be named by a kwarg
    // (defaults are trailing, so required params are the leading [0, min_a)).
    if (arg_types.size() < min_a) {
      const auto& names = names_of(methods[i]);
      bool covered = true;
      for (size_t r = arg_types.size(); r < min_a; r++) {
        if (r >= names.size() || !has_kwarg(names[r])) { covered = false; break; }
      }
      if (!covered) continue;
    }
    bool ok = true;
    for (size_t p = 0; p < arg_types.size(); p++) {
      // Positions beyond the regular params are absorbed by `*args` and
      // score as Any (0) so concrete fixed-arity matches outrank them.
      auto s = p < params.size()
                   ? multifn_specificity(params[p], arg_types[p])
                   : DispatchScore{0};
      if (s.tier < 0) { ok = false; break; }
      score[p] = s;
    }
    if (!ok) continue;
    if (!have_best) {
      best_idx = i;
      best_score = score;
      best_variadic = variadic;
      best_regular = params.size();
      have_best = true;
      continue;
    }
    // Whether this entry beats the best on some argument, and loses on some,
    // by one field of their scores.
    auto compare = [&](int DispatchScore::*field) {
      bool better = false, worse = false;
      for (size_t p = 0; p < arg_types.size(); p++) {
        if (score[p].*field > best_score[p].*field) better = true;
        if (score[p].*field < best_score[p].*field) worse = true;
      }
      return std::pair{better, worse};
    };
    auto take = [&] {
      best_idx = i;
      best_score = score;
      best_variadic = variadic;
      best_regular = params.size();
      ambiguous = false;
    };
    // Even on every tier and on arity: what a union's matched alternatives
    // scored on their own is compared the way the tiers were (`E.A?` over
    // `E?`), and only what it leaves even too is a tie.
    auto settle_by_within = [&] {
      auto [better, worse] = compare(&DispatchScore::within);
      if (better && !worse) take();
      else if (!better && !worse) ambiguous = true;
    };
    auto [better_any, worse_any] = compare(&DispatchScore::tier);
    if (better_any && !worse_any) {
      take();
    } else if (!better_any && !worse_any) {
      // Equal type-specificity. Break the tie by, in order: a fixed-arity
      // entry beats a variadic one (`*args` is the fallback); among two
      // variadic entries, the one with more regular params is more
      // specific. What is still even goes to settle_by_within.
      if (best_variadic && !variadic) {
        take();
      } else if (best_variadic && variadic) {
        if (params.size() > best_regular) take();
        else if (params.size() == best_regular) settle_by_within();
      } else if (!best_variadic && !variadic) {
        // Both fixed-arity, equal type-specificity: prefer the entry that
        // fills fewer params by default (the more exact arity match).
        if (params.size() < best_regular) take();
        else if (params.size() == best_regular) settle_by_within();
      }
    }
  }
  if (!have_best) return -1;
  if (ambiguous)  return -2;
  return static_cast<int64_t>(best_idx);
}

// Normalize a slice range against a sequence length: resolve negative
// indices from the end, apply the inclusive end (`..=`), then clamp both
// ends to [0, len] and force an empty window when start > end. Returns a
// half-open [start, end). Shared by interp + JIT slicing so the two
// backends stay symmetric.
inline std::pair<size_t, size_t> _slice_bounds(int64_t lo, int64_t hi,
                                               bool inclusive, size_t len) {
  int64_t n = static_cast<int64_t>(len);
  if (lo < 0) lo += n;
  if (hi < 0) hi += n;
  // `..=` includes the end. Skip the increment at LONG_MAX so a huge
  // endpoint (`xs[0..=<LONG_MAX>]`) doesn't signed-overflow; it clamps to
  // `n` below either way, so the result is unchanged for every other input.
  if (inclusive && hi != std::numeric_limits<int64_t>::max()) hi += 1;
  if (lo < 0) lo = 0;
  if (lo > n) lo = n;
  if (hi < 0) hi = 0;
  if (hi > n) hi = n;
  if (hi < lo) hi = lo;
  return {static_cast<size_t>(lo), static_cast<size_t>(hi)};
}

}  // namespace culebra
