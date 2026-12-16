#pragma once

// Canonical native-signature tables: what every stdlib native (Ns.method,
// bare global) and every value-type built-in method (.map / .split / ...)
// declares — parameter names, types, defaults, keyword-only/rest markers,
// and positional arity bounds. This is the compiled lanes' single source for
// binding and diagnostics; it was derived from the tree-walker's own
// parameter tables while both engines existed (Phase 4 B7-a), and the data
// lives in canon_sigs_table.h, maintained by hand since B7-f (the generator
// read the deleted engine; a signature change edits the table directly,
// one parameter array per signature).
//
// Nothing here touches the interpreter, LLVM, or the GC — plain std types
// over constexpr arrays — so vm::Compiler, the JIT runtime, and the AOT
// archive can all read one copy of the binder's facts.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace culebra {

// A parameter default's payload discriminator. Canonical stdlib defaults are
// only ever these literal scalars; the generator emits the enumerator names,
// and _jit_default_from_canon (stdlib_rt.h) decodes them.
enum class CanonDefault : int8_t { None, Nil, Bool, Long, Float, Str };

// One declared parameter. Field names/types intentionally match the uses the
// JIT binder grew against the old binder's Parameter (`.name`,
// `.has_default`, `.kw_only`, `.type` as string_views), so the resolver and
// trampoline read it unchanged.
struct CanonParam {
  std::string_view name;
  bool has_default = false;
  bool kw_only = false;
  bool kwargs_rest = false;
  bool args_rest = false;
  bool mut = false;
  // Declared type annotation ("String" / "Function" / ...); empty = untyped.
  std::string_view type;
  // Default payload: `default_bits` carries Bool/Long values and a Float's
  // bit pattern; `default_str` a Str's text.
  CanonDefault default_kind = CanonDefault::None;
  int64_t default_bits = 0;
  std::string_view default_str;
};

// One method's full signature, made from its parameters: everything but
// ns/sub/name/return_type is derived from them here, so a row names its
// parameters and nothing that counts them. `max_arity` counts the regular
// parameters (not keyword-only, `*args` or `**kwargs`), `min_arity` those
// of them without a default, `variadic` whether there is a `*args`; the
// three indices are first-occurrence positions (-1 = none).
struct CanonSig {
  std::string_view ns;    // "" = bare global / value-type table entry
  std::string_view sub;   // "" = no nested sub-namespace
  std::string_view name;
  const CanonParam* params = nullptr;
  int n_params = 0;
  std::string_view return_type;  // "" = none declared
  int min_arity = 0;
  int max_arity = 0;
  bool variadic = false;
  int kwargs_rest_idx = -1;
  int first_kw_only_idx = -1;
  int args_rest_idx = -1;

  constexpr CanonSig(std::string_view ns, std::string_view sub,
                     std::string_view name, std::span<const CanonParam> ps,
                     std::string_view return_type)
      : ns(ns), sub(sub), name(name),
        params(ps.empty() ? nullptr : ps.data()),
        n_params(static_cast<int>(ps.size())), return_type(return_type) {
    for (int i = 0; i < n_params; i++) {
      const CanonParam& p = ps[static_cast<size_t>(i)];
      if (p.kwargs_rest && kwargs_rest_idx < 0) kwargs_rest_idx = i;
      if (p.kw_only && first_kw_only_idx < 0) first_kw_only_idx = i;
      if (p.args_rest) {
        variadic = true;
        if (args_rest_idx < 0) args_rest_idx = i;
      }
      if (p.kw_only || p.kwargs_rest || p.args_rest) continue;
      max_arity++;
      if (!p.has_default) min_arity++;
    }
  }
};

// The first keyword-only parameter's name, which a surplus positional's
// error names; empty when there is none (a `**rest` is not one to name).
inline std::string_view canon_kw_only_name(const CanonSig& s) {
  int i = s.first_kw_only_idx;
  if (i < 0 || i == s.kwargs_rest_idx || i >= s.n_params) return {};
  return s.params[i].name;
}

}  // namespace culebra

#include "stdlib/canon_sigs_table.h"

namespace culebra {

using CanonSigTable = std::unordered_map<std::string_view, const CanonSig*>;

namespace _canon_detail {
inline CanonSigTable build(std::span<const CanonSig> sigs) {
  CanonSigTable m;
  m.reserve(sigs.size());
  for (const auto& s : sigs) m.emplace(s.name, &s);
  return m;
}

// A Set's or a Tuple's table: its own rows, then every iterator method it has
// no row of its own for — it is walked by them (docs/language.md §18.5).
inline CanonSigTable build_walked(std::span<const CanonSig> own) {
  CanonSigTable m = build(own);
  for (const auto& s : kCanonIteratorSigs) m.emplace(s.name, &s);
  return m;
}
}  // namespace _canon_detail

// The one spelling of the (ns, sub, name) map key — every builder and every
// lookup goes through this, so the encoding cannot drift between them.
inline std::string canon_sig_key(std::string_view ns, std::string_view sub,
                                 std::string_view name) {
  std::string key;
  key.reserve(ns.size() + sub.size() + name.size() + 2);
  key.append(ns).push_back('\0');
  key.append(sub).push_back('\0');
  key.append(name);
  return key;
}

// The value-type built-in method tables, keyed by method name — the exact
// receiver split interp's eval_property dispatched on (String and StringView
// share one table by construction; the generator emits it once). The
// stdlib-native rows (kCanonSigs_<Ns>, kCanonSigs_Bare) have no accessor
// here: their one reader is stdlib_rt.h's _canon_sig, which merges them
// with the wrap-declared rows into a single registry.
inline const CanonSigTable& canon_object_sigs() {
  static const CanonSigTable t = _canon_detail::build(kCanonObjectSigs);
  return t;
}
inline const CanonSigTable& canon_array_sigs() {
  static const CanonSigTable t = _canon_detail::build(kCanonArraySigs);
  return t;
}
inline const CanonSigTable& canon_string_sigs() {
  static const CanonSigTable t = _canon_detail::build(kCanonStringSigs);
  return t;
}
inline const CanonSigTable& canon_set_sigs() {
  static const CanonSigTable t = _canon_detail::build_walked(kCanonSetSigs);
  return t;
}
inline const CanonSigTable& canon_tuple_sigs() {
  static const CanonSigTable t = _canon_detail::build_walked(kCanonTupleSigs);
  return t;
}
inline const CanonSigTable& canon_tensor_sigs() {
  static const CanonSigTable t = _canon_detail::build(kCanonTensorSigs);
  return t;
}
inline const CanonSigTable& canon_iterator_sigs() {
  static const CanonSigTable t = _canon_detail::build(kCanonIteratorSigs);
  return t;
}

}  // namespace culebra
