#pragma once

// The compiled lanes' implementation of the Culebra standard library.
//
// Independent header. Include from main.cc (or any embedder). Provides the
// runtime functions compiled code calls and the `JitExtension` struct that
// fills `culebra::ExtensionHooks`. Embedders install the stdlib by calling
// `culebra::install_jit_stdlib()` once before running a program.
//
// Only one member needs LLVM — `declare_runtime`, which declares those
// functions on the module being built — so the body of this header sits on
// rt.h and a build without the JIT gets the whole stdlib anyway.

#include <base/read_rest.h>
#include <stdlib/compress.h>
#include <stdlib/csv.h>
#include <stdlib/env.h>
#include <stdlib/hash.h>
#include <stdlib/json.h>
#include <stdlib/toml.h>
#include <stdlib/xml.h>
#include <stdlib/uuid.h>
#include <stdlib/vfs.h>
#include <stdlib/zip.h>  // Dir.zip / Compress.zip
#include <base/monotonic.h>  // Time.monotonic, Sys.time
#include <base/os_info.h>         // Sys.os
#include <base/process_memory.h>  // Sys.memory_footprint
#include <base/io_record.h>  // --record-io: the FS rows, Env.load, Dir.zip
#include <rt/rt.h>
#include <stdlib/net.h>
#include <stdlib/proc.h>
#include <stdlib/audio.h>
#include <stdlib/canvas.h>
#include <stdlib/font_ttf.h>
#include <stdlib/image.h>
#include <stdlib/term.h>
#include <stdlib/ws_link.h>  // a WebSocket handle's connection, Http or not
#if defined(CULEBRA_HTTP_ENABLED)
#include <stdlib/http.h>
#endif
#if defined(CULEBRA_SQLITE_ENABLED)
#include <stdlib/sqlite.h>
#endif
#if defined(CULEBRA_LLAMA_ENABLED)
#include <stdlib/llama.h>
#endif
#include <stdlib/canon_sigs.h>  // the canonical native/built-in signature tables
#include <stdlib/fswatcher.h>   // FS.watch core (fswatch::)
#include <interop/wrap_registry.h>  // the wrap.h compiled-lane rows
#include <stdlib/kernels.h>  // File/FS/Time/Net/Regex kernels shared with interp
#include <base/shared.h>
#include <base/scalar_bytes.h>  // String.pack/unpack, Math.f32's rounding
#include <base/stdout_capture.h>  // program_out() / ProgramOutCapture (IO.capture)
#include <base/exit_hooks.h>  // end_process (Sys.exit)
#include <stdlib/fst.h>    // the value-neutral FST choke
#include <stdlib/search.h>  // the value-neutral Search choke (the Search AOT axis)
#include <stdlib/search_model.h>  // the models Search.segmenter knows by name
#include <stdlib/peg.h>    // the value-neutral PEG choke
#include <stdlib/regex.h>  // the value-neutral Regex choke (the Regex AOT axis)
#include <conc/sendable.h>  // JIT isolate transfer (jit_serialize, spawn, handle)
#include <stdlib/math.h>   // Math kernels shared with the interp
#ifdef CULEBRA_JIT_ENABLED
#include <jit/jit.h>  // JitExtension::declare_runtime emits on the module
#endif

#include <algorithm>
#include <bit>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>  // std::numbers::pi / ::e (Math.pi / Math.e; portable vs M_PI)
#include <ranges>   // _ns_adapt::string_array over any sized range
#include <set>      // builtin_global_names (the lint's name universe)
#include <base/confirm.h>    // confirm_on_tty (Search.segmenter asks before a fetch)
#include <base/os_compat.h>  // os_setenv / os_strptime (setenv / strptime shims)
#include <system_error>
#include <unistd.h>  // isatty (IO.*_is_terminal)

using culebra::parse_double_strict;
using culebra::parse_long_strict;

extern "C" {

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_to_long(
    const char* s, int64_t line, int64_t col) {
  if (!s) culebra::throw_type_mismatch("String", "Nil", line, col);
  return parse_long_strict(s, line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_to_long_any(
    int8_t tag, int64_t data, int64_t line, int64_t col, int64_t base) {
  bool str = tag == TAG_STRING || tag == TAG_STRINGVIEW;
  // A base only means something for a string to parse (see the interp's
  // to_long); naming one for a number is a mistake, not an ignored arg.
  if (!str && base != 10) {
    throw culebra::CulebraError("TypeError",
                                "to_long() base is only valid for a String",
                                line, col);
  }
  if (tag == TAG_LONG) return {TAG_LONG, data};
  if (tag == TAG_FLOAT) {
    return {TAG_LONG,
            culebra::double_to_long(_culebra_float_to_double(data), line, col)};
  }
  if (str) {
    auto sv = _culebra_str_view(tag, data);
    return {TAG_LONG,
            parse_long_strict(std::string(sv).c_str(), line, col, base)};
  }
  culebra::throw_type_mismatch("Long, Float, or String", _culebra_tag_name(tag),
                               line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_to_float_any(
    int8_t tag, int64_t data, int64_t line, int64_t col) {
  if (tag == TAG_FLOAT) return {TAG_FLOAT, data};
  if (tag == TAG_LONG) {
    return {TAG_FLOAT, _culebra_double_to_bits(static_cast<double>(data))};
  }
  if (tag == TAG_STRING || tag == TAG_STRINGVIEW) {
    auto sv = _culebra_str_view(tag, data);
    auto d = parse_double_strict(std::string(sv).c_str(), line, col);
    return {TAG_FLOAT, _culebra_double_to_bits(d)};
  }
  culebra::throw_type_mismatch("Long, Float, or String", _culebra_tag_name(tag),
                               line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_type_of(int8_t tag) {
  // _culebra_tag_name returns a static C-string literal (no length header).
  // Intern it so the surfaced TAG_STRING value carries a header like any
  // other String.
  return _intern_str(_culebra_tag_name(tag));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_print(int8_t type,
                                                        int64_t data) {
  auto& out = culebra::program_out();  // std::cout, or this thread's capture
  if (auto s = _try_str_special(type, data)) {
    out << *s;
    return;
  }
  if (type == TAG_STRING) {
    auto* p = reinterpret_cast<const char*>(data);
    out.write(p, static_cast<std::streamsize>(_str_len(p)));
  } else if (type == TAG_STRINGVIEW) {
    auto* v = reinterpret_cast<const JitStringView*>(data);
    out.write(v->ptr, static_cast<std::streamsize>(v->len));
  } else {
    out << _culebra_value_to_str_impl(type, data);
  }
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_println(int8_t type,
                                                        int64_t data) {
  culebra_runtime_print(type, data);
  culebra::program_out() << std::endl;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_input() {
  std::string line;
  // Interruptible; empty string at EOF (unchanged behaviour).
  culebra::read_stdin_line_interruptible(line);
  return _culebra_heap_str(line);
}

// A directory opens as a stream on POSIX and then reads as nothing, so it is
// refused by name first.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_read_file(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec)) {
    throw culebra::CulebraError("IOError",
        culebra::format("FS.read: '{}' is a directory", path), line, col);
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs) {
    throw culebra::CulebraError("IOError",
        culebra::format("FS.read: cannot open '{}'", path), line, col);
  }
  std::string s;
  culebra::read_rest(ifs, s);
  return _culebra_heap_str(s);
}

// The content arrives as (tag, data), not a bare `const char*`: a culebra
// String is a BYTE string, so its length has to come from the string's own
// header rather than strlen — which stopped at the first NUL and truncated
// every binary write (a PNG, a gzip blob) to its first few bytes under the
// JIT while the interp wrote it whole.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_write_file(
    const char* path, int8_t tag, int64_t data, int64_t line, int64_t col) {
  std::ofstream ofs(path, std::ios::binary);
  if (!ofs) {
    throw culebra::CulebraError("IOError",
        culebra::format("FS.write: cannot open '{}'", path), line, col);
  }
  auto sv = _culebra_str_view(tag, data);
  ofs.write(sv.data(), static_cast<std::streamsize>(sv.size()));
}

// The Math bodies below delegate to the kernels in stdlib/math.h — the
// same ones every backend uses — so the semantic
// decisions (Long/Float promotion, exact Long comparison, edge-case
// errors) exist once across backends. These shims only translate the JIT
// value representation to and from culebra::math::Num.
inline culebra::math::Num _math_num(int8_t tag, int64_t data, int64_t line,
                                    int64_t col) {
  if (tag == TAG_LONG) return culebra::math::num_long(data);
  if (tag == TAG_FLOAT)
    return culebra::math::num_float(_culebra_float_to_double(data));
  culebra::throw_type_mismatch("Long or Float", _culebra_tag_name(tag),
                               line, col);
}
inline JitValue _math_out(const culebra::math::Num& n) {
  return n.is_float ? JitValue{TAG_FLOAT, _culebra_double_to_bits(n.d)}
                    : JitValue{TAG_LONG, n.l};
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_math_pow(
    int64_t base, int64_t exp, int64_t line, int64_t col) {
  return culebra::math::pow_long(base, exp,
                                 [&] { return std::pair(line, col); });
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_math_wrap(
    int64_t x, int64_t n, int64_t line, int64_t col) {
  return culebra::math::wrap(x, n, [&] { return std::pair(line, col); });
}

#define CUL_MATH_F2F(name, fn)                                          \
  CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_##name(    \
      int8_t tag, int64_t data, int64_t line, int64_t col) {            \
    return {TAG_FLOAT,                                                  \
            _culebra_double_to_bits(culebra::math::f2f(                 \
                _math_num(tag, data, line, col),                        \
                [](double x) { return fn(x); }))};                      \
  }
CUL_MATH_F2F(log,  cr_log)
CUL_MATH_F2F(log2, cr_log2)
CUL_MATH_F2F(f32,  culebra::scalar_bytes::round_f32)
CUL_MATH_F2F(exp,  cr_exp)
CUL_MATH_F2F(sqrt, std::sqrt)
CUL_MATH_F2F(sin,  cr_sin)
CUL_MATH_F2F(cos,  cr_cos)
CUL_MATH_F2F(tan,  cr_tan)
CUL_MATH_F2F(asin, cr_asin)
CUL_MATH_F2F(acos, cr_acos)
CUL_MATH_F2F(atan, cr_atan)
#undef CUL_MATH_F2F

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_atan2(
    int8_t yt, int64_t yd, int8_t xt, int64_t xd, int64_t line, int64_t col) {
  return {TAG_FLOAT, _culebra_double_to_bits(culebra::math::atan2(
                         _math_num(yt, yd, line, col),
                         _math_num(xt, xd, line, col)))};
}

#define CUL_MATH_F2L(name, fn)                                          \
  CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_##name(    \
      int8_t tag, int64_t data, int64_t line, int64_t col) {            \
    return _math_out(culebra::math::f2l(                                \
        _math_num(tag, data, line, col),                                \
        [](double x) { return fn(x); },                                 \
        [&] { return std::pair(line, col); }));                         \
  }
CUL_MATH_F2L(floor, std::floor)
CUL_MATH_F2L(ceil,  std::ceil)
CUL_MATH_F2L(round, std::rint)
#undef CUL_MATH_F2L

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_abs(
    int8_t tag, int64_t data, int64_t line, int64_t col) {
  return _math_out(culebra::math::abs(_math_num(tag, data, line, col)));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_min(
    const JitValue* args, int64_t n, int64_t line, int64_t col) {
  return _math_out(culebra::math::reduce_min_max(
      n, /*pick_less=*/true,
      [&](int64_t i) { return _math_num(args[i].tag, args[i].data, line, col); },
      [&] { return std::pair(line, col); }));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_max(
    const JitValue* args, int64_t n, int64_t line, int64_t col) {
  return _math_out(culebra::math::reduce_min_max(
      n, /*pick_less=*/false,
      [&](int64_t i) { return _math_num(args[i].tag, args[i].data, line, col); },
      [&] { return std::pair(line, col); }));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_math_clamp(
    int8_t xt, int64_t xd, int8_t lot, int64_t lod, int8_t hit, int64_t hid,
    int64_t line, int64_t col) {
  return _math_out(culebra::math::clamp(_math_num(xt, xd, line, col),
                                        _math_num(lot, lod, line, col),
                                        _math_num(hit, hid, line, col)));
}

// The one dispatch both engines call for Op::NsCall (the ids are NsFn,
// rt_runtime.inc.h; the rows vm.h's nsfn_specs), and what the Math closure
// adapters below forward to with no position of their own. The arguments
// are borrowed; the result is the helper's fresh scalar. A typed parameter
// (pow, sign and wrap take Longs) was checked at its argument before the
// call — by the compiler's ChkTypeAt, or by the closure trampoline — so
// the Long reads here take the payload as is.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_ns_call(
    int32_t id, const JitValue* a, int64_t n, int64_t line, int64_t col) {
  auto tag = [&](int64_t i) { return static_cast<int8_t>(a[i].tag); };
  auto unary = [&](JitValue (*f)(int8_t, int64_t, int64_t, int64_t)) {
    return f(tag(0), a[0].data, line, col);
  };
  switch (static_cast<NsFn>(id)) {
    case NsFn::MathAbs: return unary(culebra_runtime_math_abs);
    case NsFn::MathMin: return culebra_runtime_math_min(a, n, line, col);
    case NsFn::MathMax: return culebra_runtime_math_max(a, n, line, col);
    case NsFn::MathPow:
      return {TAG_LONG,
              culebra_runtime_math_pow(a[0].data, a[1].data, line, col)};
    case NsFn::MathSign: return {TAG_LONG, culebra::math::sign(a[0].data)};
    case NsFn::MathClamp:
      return culebra_runtime_math_clamp(tag(0), a[0].data, tag(1), a[1].data,
                                        tag(2), a[2].data, line, col);
    case NsFn::MathWrap:
      return {TAG_LONG,
              culebra_runtime_math_wrap(a[0].data, a[1].data, line, col)};
    case NsFn::MathLog: return unary(culebra_runtime_math_log);
    case NsFn::MathExp: return unary(culebra_runtime_math_exp);
    case NsFn::MathLog2: return unary(culebra_runtime_math_log2);
    case NsFn::MathSqrt: return unary(culebra_runtime_math_sqrt);
    case NsFn::MathF32: return unary(culebra_runtime_math_f32);
    case NsFn::MathSin: return unary(culebra_runtime_math_sin);
    case NsFn::MathCos: return unary(culebra_runtime_math_cos);
    case NsFn::MathTan: return unary(culebra_runtime_math_tan);
    case NsFn::MathAsin: return unary(culebra_runtime_math_asin);
    case NsFn::MathAcos: return unary(culebra_runtime_math_acos);
    case NsFn::MathAtan: return unary(culebra_runtime_math_atan);
    case NsFn::MathAtan2:
      return culebra_runtime_math_atan2(tag(0), a[0].data, tag(1), a[1].data,
                                        line, col);
    case NsFn::MathFloor: return unary(culebra_runtime_math_floor);
    case NsFn::MathCeil: return unary(culebra_runtime_math_ceil);
    case NsFn::MathRound: return unary(culebra_runtime_math_round);
  }
  throw culebra::CulebraError("InternalError", "no such Math function", line,
                              col);  // an id the compiler never emits
}

// --- Random ---

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_random_seed(int64_t n) {
  culebra::reseed_random(culebra::current_runtime(), static_cast<uint64_t>(n));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_random_int(
    int64_t lo, int64_t hi, int64_t line, int64_t col) {
  if (hi <= lo)
    throw culebra::CulebraError(
        "TypeError", "Random.int: hi must be above lo", line, col);
  std::uniform_int_distribution<int64_t> d(lo, hi - 1);
  return d(culebra::random_engine());
}

#define CUL_RANDOM_PAIR(name, Dist)                                     \
  CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_random_##name(  \
      int8_t lt, int64_t ld, int8_t rt, int64_t rd,                     \
      int64_t line, int64_t col) {                                      \
    /* Reject non-numeric operands with a positioned error (the inline  \
       fast path passes the call site; the as-value adapter passes 0,0  \
       and the dispatch backfills). */                                  \
    auto a = _culebra_coerce_num(lt, ld, line, col);                    \
    auto b = _culebra_coerce_num(rt, rd, line, col);                    \
    Dist d(a, b);                                                       \
    return {TAG_FLOAT,                                                  \
            _culebra_double_to_bits(d(culebra::random_engine()))};      \
  }
CUL_RANDOM_PAIR(uniform, std::uniform_real_distribution<double>)
CUL_RANDOM_PAIR(gauss,   std::normal_distribution<double>)
#undef CUL_RANDOM_PAIR

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_random_shuffle(
    JitArray* arr) {
  std::shuffle(arr->items, arr->items + arr->size, culebra::random_engine());
}

// weighted_choice(pop, weights): returns one element from pop. Pop
// and weights must be equal-length Arrays. Returned value is +1 owned
// by the caller (we retain the picked element before returning).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_random_weighted_choice(
    JitArray* pop, JitArray* weights, int64_t line, int64_t col) {
  if (!pop || !weights || pop->size == 0 ||
      pop->size != weights->size) {
    throw culebra::CulebraError(
        "TypeError",
        "Random.weighted_choice: pop and weights must be Arrays of one "
        "length, and not empty",
        line, col);
  }
  // Reused between calls to avoid a heap allocation per draw (the
  // microgpt inference path calls this per token).
  thread_local std::vector<double> scratch;
  scratch.clear();
  scratch.reserve(weights->size);
  for (size_t i = 0; i < weights->size; i++) {
    const auto& v = weights->items[i];
    scratch.push_back(_culebra_coerce_num(v.tag, v.data, line, col));
  }
  // std::discrete_distribution leaves a negative or non-finite weight, and a
  // sum of zero, undefined; the draw would be a silent wrong answer.
  double total = 0;
  for (double w : scratch) {
    if (!(w >= 0 && std::isfinite(w))) {
      throw culebra::CulebraError(
          "ValueError",
          "Random.weighted_choice: weights must be finite and not negative",
          line, col);
    }
    total += w;
  }
  if (!std::isfinite(total)) {  // finite weights that overflow when summed
    throw culebra::CulebraError(
        "ValueError", "Random.weighted_choice: the weights sum past what a Float holds",
        line, col);
  }
  if (!(total > 0)) {
    throw culebra::CulebraError(
        "ValueError", "Random.weighted_choice: weights are all zero", line,
        col);
  }
  std::discrete_distribution<size_t> d(scratch.begin(), scratch.end());
  auto picked = pop->items[d(culebra::random_engine())];
  culebra_runtime_value_retain(picked.tag, picked.data);
  return picked;
}

// choice(pop): returns one uniformly-random element from pop. Returned
// value is +1 owned by the caller (we retain the picked element before
// returning).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_random_choice(
    JitArray* pop, int64_t line, int64_t col) {
  if (!pop || pop->size == 0) {
    throw culebra::CulebraError(
        "TypeError", "Random.choice: pop must be an Array, and not empty", line,
        col);
  }
  std::uniform_int_distribution<size_t> d(0, pop->size - 1);
  auto picked = pop->items[d(culebra::random_engine())];
  culebra_runtime_value_retain(picked.tag, picked.data);
  return picked;
}

// --- IO.exists ---

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_io_exists(
    const char* path) {
  if (!path) return 0;
  std::error_code ec;
  return std::filesystem::exists(path, ec) ? 1 : 0;
}

// --- FS namespace ---

[[noreturn]] inline void _fs_throw_io(const std::string& msg, int64_t line,
                                      int64_t col,
                                      const std::error_code& ec) {
  throw culebra::CulebraError(
      "IOError",
      culebra::format("{}: {}.", msg, ec.message()), line, col);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_join(
    const JitValue* args, int64_t n, int64_t line, int64_t col) {
  std::filesystem::path out;
  for (int64_t i = 0; i < n; ++i) {
    // PathLike per component: String as-is, Path via __str__ (symmetric with
    // the adapter `take_path`).
    if (args[i].tag == TAG_STRING) {
      out /= reinterpret_cast<const char*>(args[i].data);
    } else if (args[i].tag == TAG_STRINGVIEW ||
               _culebra_value_matches_type(args[i].tag, args[i].data, "Path")) {
      out /= culebra_runtime_value_to_display(args[i].tag, args[i].data);
    } else {
      culebra::throw_runtime_error_at(
          "TypeError",
          culebra::type_mismatch_message("String|Path",
                                         culebra_runtime_type_of(args[i].tag)),
          line, col);
    }
  }
  return _culebra_heap_str(out.string());
}

// What FS.join and Path's `/` put between components — `/` everywhere but
// Windows, where it is `\`. Lets a program that must compare against a joined
// path do so without hard-coding one platform's separator.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_sep() {
  char sep = static_cast<char>(std::filesystem::path::preferred_separator);
  return _culebra_heap_str(std::string_view(&sep, 1));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_basename(
    const char* path) {
  std::filesystem::path p(path ? path : "");
  return _culebra_heap_str(p.filename().string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_dirname(
    const char* path) {
  std::filesystem::path p(path ? path : "");
  return _culebra_heap_str(p.parent_path().string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_extension(
    const char* path) {
  std::filesystem::path p(path ? path : "");
  return _culebra_heap_str(p.extension().string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_stem(
    const char* path) {
  std::filesystem::path p(path ? path : "");
  return _culebra_heap_str(p.stem().string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_fs_is_file(
    const char* path) {
  if (!path) return 0;
  std::error_code ec;
  return std::filesystem::is_regular_file(path, ec) ? 1 : 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_fs_is_dir(
    const char* path) {
  if (!path) return 0;
  std::error_code ec;
  return std::filesystem::is_directory(path, ec) ? 1 : 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_fs_size(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  auto sz = std::filesystem::file_size(path ? path : "", ec);
  if (ec) _fs_throw_io(culebra::format("FS.size('{}')", path ? path : ""),
                                line, col, ec);
  return static_cast<int64_t>(sz);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_fs_list_dir(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  auto it = std::filesystem::directory_iterator(path ? path : "", ec);
  if (ec) _fs_throw_io(
      culebra::format("FS.list_dir('{}')", path ? path : ""), line, col, ec);
  auto* arr = culebra_runtime_array_new();
  for (const auto& entry : it) {
    auto* s = _culebra_heap_str(entry.path().filename().string());
    culebra_runtime_array_push(arr, TAG_STRING,
                                reinterpret_cast<int64_t>(s));
  }
  return arr;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_mkdir(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  std::filesystem::create_directories(path ? path : "", ec);
  if (ec) _fs_throw_io(
      culebra::format("FS.mkdir('{}')", path ? path : ""), line, col, ec);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_remove(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  if (!std::filesystem::remove(path ? path : "", ec) || ec) {
    _fs_throw_io(
        culebra::format("FS.remove('{}')", path ? path : ""), line, col, ec);
  }
}

// recursive remove (`FS.remove(path, recursive: true)`).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_remove_all(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  if (std::filesystem::remove_all(path ? path : "", ec) ==
          static_cast<std::uintmax_t>(-1) || ec) {
    _fs_throw_io(culebra::format("FS.remove('{}', recursive: true)",
                                 path ? path : ""), line, col, ec);
  }
}

// `FS.stat(path)` -> Object{size, is_dir, is_file, is_symlink, mtime, mode,
// uid, gid}.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject* culebra_runtime_fs_stat(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  auto st = std::filesystem::symlink_status(path ? path : "", ec);
  if (ec || st.type() == std::filesystem::file_type::not_found) {
    _fs_throw_io(culebra::format("FS.stat('{}')", path ? path : ""), line, col, ec);
  }
  bool is_link = st.type() == std::filesystem::file_type::symlink;
  auto fst = std::filesystem::status(path ? path : "", ec);
  std::uintmax_t sz = 0;
  if (std::filesystem::is_regular_file(fst)) {
    sz = std::filesystem::file_size(path ? path : "", ec);
    if (ec) sz = 0;
  }
  int64_t mtime = culebra::_fs_mtime_secs(path ? path : "");
  auto* o = culebra_runtime_object_new();
  culebra_runtime_object_set(o, "size", false, TAG_LONG,
                             static_cast<int64_t>(sz), line, col);
  culebra_runtime_object_set(o, "is_dir", false, TAG_BOOL,
                             std::filesystem::is_directory(fst) ? 1 : 0,
                             line, col);
  culebra_runtime_object_set(o, "is_file", false, TAG_BOOL,
                             std::filesystem::is_regular_file(fst) ? 1 : 0,
                             line, col);
  culebra_runtime_object_set(o, "is_symlink", false, TAG_BOOL,
                             is_link ? 1 : 0, line, col);
  culebra_runtime_object_set(o, "mtime", false, TAG_LONG, mtime, line, col);
  int64_t mode = static_cast<int64_t>(
      fst.permissions() & std::filesystem::perms::mask);
  culebra_runtime_object_set(o, "mode", false, TAG_LONG, mode, line, col);
  // Omitted rather than reported as a sentinel where there is no POSIX owner
  // model (Windows): -1 is chown's "leave unchanged", so it would read as a
  // real id. `st.uid` is nil there, and `st.has("uid")` answers the question.
  int64_t uid = -1, gid = -1;
  if (culebra::_fs_owner(path ? path : "", uid, gid)) {
    culebra_runtime_object_set(o, "uid", false, TAG_LONG, uid, line, col);
    culebra_runtime_object_set(o, "gid", false, TAG_LONG, gid, line, col);
  }
  return o;
}

// `FS.chmod(path, mode)` — set permission bits, e.g. 0o755. `mode` is masked
// to the low 12 bits (rwx + setuid/setgid/sticky).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_chmod(
    const char* path, int64_t mode, int64_t line, int64_t col) {
  std::error_code ec;
  std::filesystem::permissions(
      path ? path : "",
      static_cast<std::filesystem::perms>(
          mode & static_cast<int64_t>(std::filesystem::perms::mask)),
      std::filesystem::perm_options::replace, ec);
  if (ec) _fs_throw_io(
      culebra::format("FS.chmod('{}')", path ? path : ""), line, col, ec);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_rename(
    const char* src, const char* dst, int64_t line, int64_t col) {
  std::error_code ec;
  std::filesystem::rename(src ? src : "", dst ? dst : "", ec);
  if (ec) _fs_throw_io(culebra::format("FS.rename('{}', '{}')", src ? src : "",
                                       dst ? dst : ""), line, col, ec);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_copy(
    const char* src, const char* dst, int64_t recursive,
    int64_t line, int64_t col) {
  std::error_code ec;
  auto opts = std::filesystem::copy_options::overwrite_existing;
  if (recursive) opts |= std::filesystem::copy_options::recursive;
  std::filesystem::copy(src ? src : "", dst ? dst : "", opts, ec);
  if (ec) _fs_throw_io(culebra::format("FS.copy('{}', '{}')", src ? src : "",
                                       dst ? dst : ""), line, col, ec);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_normpath(
    const char* path) {
  return _culebra_heap_str(
      std::filesystem::path(path ? path : "").lexically_normal().string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_fs_is_abs(
    const char* path) {
  return std::filesystem::path(path ? path : "").is_absolute() ? 1 : 0;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_abspath(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  auto out = std::filesystem::absolute(path ? path : "", ec);
  if (ec) _fs_throw_io(culebra::format("FS.abspath('{}')", path ? path : ""),
                       line, col, ec);
  return _culebra_heap_str(out.lexically_normal().string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_realpath(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  auto out = std::filesystem::weakly_canonical(path ? path : "", ec);
  if (ec) _fs_throw_io(culebra::format("FS.realpath('{}')", path ? path : ""),
                       line, col, ec);
  return _culebra_heap_str(out.string());
}

// The directory this machine names for scratch files: `$TMPDIR` and its
// fallbacks on POSIX, `GetTempPath` on Windows. Returned without a trailing
// separator, which Windows supplies and FS.join would double.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_temp_dir(
    int64_t line, int64_t col) {
  std::error_code ec;
  auto dir = std::filesystem::temp_directory_path(ec);
  if (ec) _fs_throw_io("FS.temp_dir()", line, col, ec);
  if (!dir.empty() && dir.filename().empty()) dir = dir.parent_path();
  return _culebra_heap_str(dir.string());
}

// A directory no one else holds, created rather than named: the gap between
// picking a free name and creating it is what lets two programs land on the
// same one. The suffix is drawn from std::random_device, not the `Random`
// engine, so `Random.seed(n)` cannot make two runs agree on a directory.
// Nothing removes it but the caller.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_mkdtemp(
    const char* prefix, int64_t line, int64_t col) {
  auto name = std::string(prefix ? prefix : "");
  std::error_code ec;
  auto base = std::filesystem::temp_directory_path(ec);
  if (ec) _fs_throw_io(culebra::format("FS.mkdtemp('{}')", name), line, col, ec);
  std::random_device rd;
  for (int attempt = 0; attempt < 64; ++attempt) {
    auto dir = base / culebra::format("{}{:08x}{:08x}", name, rd(), rd());
    if (std::filesystem::create_directory(dir, ec))
      return _culebra_heap_str(dir.string());
    if (ec) break;  // an unusable base; a name already taken sets no code
  }
  if (!ec) ec = std::make_error_code(std::errc::file_exists);
  _fs_throw_io(culebra::format("FS.mkdtemp('{}')", name), line, col, ec);
}

#ifdef _WIN32
// A Windows symlink is a reparse point carrying IO_REPARSE_TAG_SYMLINK, and
// its target lives in the reparse data rather than in the directory entry.
// libstdc++'s MinGW filesystem reads neither — symlink_status does not report
// one as a link, and read_symlink answers "Function not implemented" — so
// FS.symlink could create a link that FS.is_symlink then denied was one.
// These two read what CreateSymbolicLinkW writes.
namespace _win_symlink {

// The reparse buffer's layout is fixed by the filesystem, but the struct for
// it lives in the DDK's ntifs.h, which a MinGW toolchain does not ship. This
// is that layout, narrowed to the symlink case.
struct ReparseHeader {
  DWORD tag;
  WORD data_len;
  WORD reserved;
  WORD subst_offset;  // bytes into PathBuffer, and its length, for the
  WORD subst_len;     // substitute name (what the link resolves through)
  WORD print_offset;  // and for the print name (what a user typed)
  WORD print_len;
  ULONG flags;        // SYMLINK_FLAG_RELATIVE when the target is relative
  WCHAR path[1];
};

// Open the link itself rather than what it points at.
inline HANDLE open_reparse(const char* path) {
  return CreateFileW(std::filesystem::path(path ? path : "").wstring().c_str(),
                     0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     nullptr, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                     nullptr);
}

inline bool is_symlink(const char* path) {
  DWORD attrs = GetFileAttributesW(
      std::filesystem::path(path ? path : "").wstring().c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES ||
      !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
    return false;
  }
  // A reparse point is not necessarily a symlink (a mount point is one too),
  // so the tag decides.
  WIN32_FIND_DATAW fd{};
  HANDLE find = FindFirstFileW(
      std::filesystem::path(path ? path : "").wstring().c_str(), &fd);
  if (find == INVALID_HANDLE_VALUE) return false;
  FindClose(find);
  return fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK;
}

// The link's target, or an empty string when `path` is not a symlink or the
// reparse data cannot be read. `ec` distinguishes the two for the caller.
inline std::string read_link(const char* path, std::error_code& ec) {
  HANDLE h = open_reparse(path);
  if (h == INVALID_HANDLE_VALUE) {
    ec = std::error_code(static_cast<int>(GetLastError()),
                         std::system_category());
    return {};
  }
  std::vector<BYTE> buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
  DWORD got = 0;
  BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(),
                            static_cast<DWORD>(buf.size()), &got, nullptr);
  DWORD err = ok ? 0 : GetLastError();
  CloseHandle(h);
  if (!ok) {
    ec = std::error_code(static_cast<int>(err), std::system_category());
    return {};
  }
  auto* rp = reinterpret_cast<ReparseHeader*>(buf.data());
  if (rp->tag != IO_REPARSE_TAG_SYMLINK) {
    ec = std::make_error_code(std::errc::invalid_argument);
    return {};
  }
  // Prefer the print name: it is the target as it was written, where the
  // substitute name carries the \??\ prefix the object manager wants.
  WORD off = rp->print_len ? rp->print_offset : rp->subst_offset;
  WORD len = rp->print_len ? rp->print_len : rp->subst_len;
  std::wstring w(reinterpret_cast<const WCHAR*>(
                     reinterpret_cast<const BYTE*>(rp->path) + off),
                 len / sizeof(WCHAR));
  return std::filesystem::path(w).string();
}

}  // namespace _win_symlink
#endif  // _WIN32

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_fs_is_symlink(
    const char* path) {
#ifdef _WIN32
  return _win_symlink::is_symlink(path) ? 1 : 0;
#else
  std::error_code ec;
  return std::filesystem::is_symlink(
      std::filesystem::symlink_status(path ? path : "", ec)) ? 1 : 0;
#endif
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_fs_symlink(
    const char* target, const char* link, int64_t line, int64_t col) {
  std::error_code ec;
#ifdef _WIN32
  // libstdc++'s MinGW filesystem does not implement create_symlink — it
  // answers "Function not implemented" — but Windows itself has symlinks.
  // Two things POSIX's single call does not need: a link whose target is a
  // directory must say so, and an unprivileged process needs
  // ALLOW_UNPRIVILEGED_CREATE plus Developer Mode (a Windows that predates
  // the flag rejects the whole call, which is the pre-existing failure).
  std::filesystem::path tp(target ? target : ""), lp(link ? link : "");
  DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
  std::error_code dir_ec;
  if (std::filesystem::is_directory(tp, dir_ec))
    flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
  if (!CreateSymbolicLinkW(lp.wstring().c_str(), tp.wstring().c_str(), flags)) {
    ec = std::error_code(static_cast<int>(GetLastError()),
                         std::system_category());
  }
#else
  std::filesystem::create_symlink(target ? target : "", link ? link : "", ec);
#endif
  if (ec) _fs_throw_io(culebra::format("FS.symlink('{}', '{}')",
                                       target ? target : "", link ? link : ""),
                       line, col, ec);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_fs_readlink(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
#ifdef _WIN32
  auto out = _win_symlink::read_link(path, ec);  // see the namespace above
#else
  auto out = std::filesystem::read_symlink(path ? path : "", ec).string();
#endif
  if (ec) _fs_throw_io(culebra::format("FS.readlink('{}')", path ? path : ""),
                       line, col, ec);
  return _culebra_heap_str(out);
}

// `FS.walk(path)` -> Array<String>, recursive depth-first. A directory it may
// not read is listed but not entered, as FS.glob passes one by; any other
// failure mid-walk throws rather than returning the part read so far.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_fs_walk(
    const char* path, int64_t line, int64_t col) {
  // The directory asked for is opened once without the skip, so one it may
  // not read raises instead of walking as empty.
  const char* root = path ? path : "";
  std::error_code ec;
  { std::filesystem::directory_iterator probe(root, ec); }
  std::filesystem::recursive_directory_iterator it;
  if (!ec)
    it = std::filesystem::recursive_directory_iterator(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec) _fs_throw_io(culebra::format("FS.walk('{}')", root), line, col, ec);
  JitOwnedVal owned{TAG_ARRAY, reinterpret_cast<int64_t>(culebra_runtime_array_new())};
  auto* arr = reinterpret_cast<JitArray*>(owned.borrow().data);
  for (auto end = std::filesystem::recursive_directory_iterator(); it != end;) {
    std::string entry = it->path().string();
    culebra_runtime_array_push(arr, TAG_STRING,
                               reinterpret_cast<int64_t>(_culebra_heap_str(entry)));
    it.increment(ec);
    if (ec) _fs_throw_io(culebra::format("FS.walk('{}')", entry), line, col, ec);
  }
  return reinterpret_cast<JitArray*>(owned.consume().data);
}

// `FS.glob(pattern)` -> Array<String>, shares culebra::_fs_glob with interp.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_fs_glob(
    const char* pattern) {
  auto* arr = culebra_runtime_array_new();
  for (auto& m : culebra::_fs_glob(pattern ? pattern : "")) {
    auto* s = _culebra_heap_str(m);
    culebra_runtime_array_push(arr, TAG_STRING, reinterpret_cast<int64_t>(s));
  }
  return arr;
}

// --- _Time primitives ---
// Calendar logic is shared with the interpreter via `culebra::_time_detail`
// (stdlib_kernels.h). The user-facing `Time` module (Instant /
// Duration classes) is built from culebra source (`TIME_MODULE_SOURCE`
// as a lazy source module) — the engines register its
// builder ahead of every module via `splice_stdlib_preamble`.
// Timestamps are
// i64 nanos since Unix epoch; `monotonic` / `sleep` stay Float
// (measurement, precision-insensitive).

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_now_nanos() {
  using clock = std::chrono::system_clock;
  auto d = clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE double culebra_runtime_time_monotonic() {
  return culebra::monotonic_seconds();
}

#if defined(__EMSCRIPTEN__) && defined(CULEBRA_WASM_JSPI)
// A browser's worker sleeps by giving itself back to its event loop (JSPI),
// so what the page sends it (MIDI, input) comes in meanwhile, as a native
// program's other threads go on while it sleeps.
EM_ASYNC_JS(void, _wasm_time_sleep, (double ms), {
  await new Promise((done) => setTimeout(done, ms));
});
#endif

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_time_sleep(double secs) {
  if (secs > 0) {
#if defined(__EMSCRIPTEN__) && defined(CULEBRA_WASM_JSPI)
    _wasm_time_sleep(secs * 1000.0);
#else
    std::this_thread::sleep_for(std::chrono::duration<double>(secs));
#endif
  }
}

// --- _Term primitives ---
// Terminal-control thin wrappers (logic in term.h, shared with interp).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_term_cols() {
  return culebra::_term_detail::cols();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_term_rows() {
  return culebra::_term_detail::rows();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_term_raw_on() {
  culebra::_term_detail::raw_on();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_term_raw_off() {
  culebra::_term_detail::raw_off();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_term_flush() {
  culebra::_term_detail::flush();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_term_resized() {
  return culebra::_term_detail::take_resize();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_term_width(
    const char* s) {
  return culebra::display_width(s ? s : "");
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_term_color_level() {
  return culebra::_term_detail::color_level();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_term_read_key(
    double timeout) {
  return _culebra_heap_str(culebra::_term_detail::read_key(timeout));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_term_attach_tty() {
  return culebra::_term_detail::attach_tty();
}

// --- _Canvas primitives ---
// Immediate-mode 2D framebuffer thin wrappers (logic in canvas.h, shared with
// interp). All positional. sprite_load reads its pixels straight off the
// JitArray runtime struct (packed-RGBA Longs), mirroring tensor_from.
// A Float geometry argument goes through canvas_coord — the same canvas.h
// rule interp uses — rather than an inlined fptosi, so rounding can't drift
// between backends.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_coord(
    double d) {
  return culebra::_canvas_detail::coord(d);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_init(
    int64_t w, int64_t h, int64_t line, int64_t col) {
  if (!culebra::_canvas_detail::init(
          culebra::_canvas_detail::canvas_size(w, h, "Canvas.init", line, col)))
    throw culebra::CulebraError("RuntimeError",
                                culebra::_canvas_detail::kBusyError, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_clear(
    int64_t rgba) {
  culebra::_canvas_detail::clear(static_cast<uint32_t>(rgba));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_set_pixel(
    int64_t x, int64_t y, int64_t rgba) {
  culebra::_canvas_detail::set_pixel(static_cast<int>(x), static_cast<int>(y),
                                     static_cast<uint32_t>(rgba));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_get_pixel(
    int64_t x, int64_t y) {
  return static_cast<int64_t>(
      culebra::_canvas_detail::get_pixel(static_cast<int>(x),
                                         static_cast<int>(y)));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_line(
    int64_t x1, int64_t y1, int64_t x2, int64_t y2, int64_t rgba) {
  culebra::_canvas_detail::line(x1, y1, x2, y2,
                                static_cast<uint32_t>(rgba));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_ellipse(
    int64_t cx, int64_t cy, int64_t rx, int64_t ry, int64_t rgba,
    int64_t fill) {
  culebra::_canvas_detail::ellipse(cx, cy, rx, ry,
                                   static_cast<uint32_t>(rgba), fill != 0);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_rect(
    int64_t x, int64_t y, int64_t w, int64_t h, int64_t rgba, int64_t fill) {
  culebra::_canvas_detail::rect(static_cast<int>(x), static_cast<int>(y),
                                static_cast<int>(w), static_cast<int>(h),
                                static_cast<uint32_t>(rgba), fill != 0);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_triangle(
    int64_t x1, int64_t y1, int64_t x2, int64_t y2, int64_t x3, int64_t y3,
    int64_t rgba, int64_t fill) {
  culebra::_canvas_detail::triangle(x1, y1, x2, y2, x3, y3,
                                    static_cast<uint32_t>(rgba), fill != 0);
}
// The `points` elements carry the same Long|Float contract the scalar geometry
// arguments do, so the tags are checked here rather than narrowed blindly.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_polygon(
    JitArray* points, int64_t rgba, int64_t fill, int64_t line, int64_t col) {
  std::vector<int64_t> pts;
  if (points) {
    pts.reserve(points->size);
    for (size_t i = 0; i < points->size; i++) {
      const auto& e = points->items[i];
      if (e.tag == TAG_LONG) {
        pts.push_back(e.data);
      } else if (e.tag == TAG_FLOAT) {
        double d;
        std::memcpy(&d, &e.data, sizeof(d));
        pts.push_back(culebra::_canvas_detail::coord(d));
      } else {
        throw culebra::CulebraError(
            "TypeError", culebra::_canvas_detail::kPolygonPointsError, line,
            col);
      }
    }
  }
  culebra::_canvas_detail::polygon(pts.data(),
                                   static_cast<int64_t>(pts.size() / 2),
                                   static_cast<uint32_t>(rgba), fill != 0);
}
// A JitArray of Longs as a packed integer vector (null or empty -> empty), the
// upload-once shape both Canvas table prims take. The shims around it are the
// C-linkage runtime ABI; a template can't join that, so it names its own.
extern "C++" template <typename T>
inline std::vector<T> _jit_canvas_int_array(JitArray* a) {
  std::vector<T> out;
  if (!a) return out;
  out.reserve(a->size);
  for (size_t i = 0; i < a->size; i++)
    out.push_back(static_cast<T>(a->items[i].data));
  return out;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_font_load(
    JitArray* rows) {
  auto bytes = _jit_canvas_int_array<uint8_t>(rows);
  return culebra::_canvas_detail::font_load(
      bytes.data(), static_cast<int64_t>(bytes.size()));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_glyph(
    int64_t font, int64_t index, int64_t x, int64_t y, int64_t rgba,
    int64_t scale) {
  culebra::_canvas_detail::glyph(font, index, static_cast<int>(x),
                                 static_cast<int>(y),
                                 static_cast<uint32_t>(rgba), scale);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_sprite_load(
    JitArray* pixels, int64_t w, int64_t h) {
  auto size = culebra::_canvas_detail::canvas_size(w, h, "Canvas.Sprite", 0, 0);
  auto px = _jit_canvas_int_array<uint32_t>(pixels);
  return culebra::_canvas_detail::sprite_load(
      px.data(), static_cast<int64_t>(px.size()), size);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t
culebra_runtime_canvas_sprite_from_png(uint8_t tag, int64_t data, int64_t line,
                                       int64_t col) {
  auto d = culebra::image::decode_png(_culebra_str_view(tag, data));
  if (!d.error.empty())
    throw culebra::CulebraError("ValueError", d.error, line, col);
  auto size = culebra::PixelSize::checked(d.w, d.h, "Canvas.Sprite", line, col);
  return culebra::_canvas_detail::sprite_adopt(std::move(d.px), size);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char*
culebra_runtime_canvas_sprite_to_png(
    int64_t id, int64_t line, int64_t col) {
  auto t = culebra::_canvas_detail::readback_target(id);
  if (t.px == nullptr) {
    auto r = culebra::_canvas_detail::refusal();
    throw culebra::CulebraError(r.kind, r.message, line, col);
  }
  auto e = culebra::image::encode_png(t.px, t.w, t.h);
  if (!e.error.empty())
    throw culebra::CulebraError("ValueError", e.error, line, col);
  return _culebra_heap_str(e.data);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_sprite_blank(
    int64_t w, int64_t h, int64_t rgba) {
  return culebra::_canvas_detail::sprite_blank(
      culebra::_canvas_detail::canvas_size(w, h, "Canvas.Sprite", 0, 0),
      static_cast<uint32_t>(rgba));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_sprite_free(
    int64_t id, int64_t line, int64_t col) {
  if (!culebra::_canvas_detail::sprite_free(id))
    throw culebra::CulebraError(
        "ValueError", culebra::_canvas_detail::kFreeTargetError, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_ttf_load(
    uint8_t tag, int64_t data, int64_t line, int64_t col) {
  auto r = culebra::_canvas_detail::ttf_load(_culebra_str_view(tag, data));
  if (!r.error.empty())
    throw culebra::CulebraError("ValueError", r.error, line, col);
  return r.id;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_ttf_free(
    int64_t id) {
  culebra::_canvas_detail::ttf_free(id);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_ttf_glyph(
    int64_t font, int64_t codepoint, int64_t x, int64_t y, int64_t rgba,
    int64_t size) {
  return culebra::_canvas_detail::ttf_glyph(
      font, codepoint, static_cast<int>(x), static_cast<int>(y),
      static_cast<uint32_t>(rgba), size);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t
culebra_runtime_canvas_ttf_glyph_screen(int64_t font, int64_t codepoint,
                                        int64_t x, int64_t y, int64_t rgba,
                                        int64_t size) {
  return culebra::_canvas_detail::ttf_glyph_screen(
      font, codepoint, static_cast<int>(x), static_cast<int>(y),
      static_cast<uint32_t>(rgba), size);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_screen_width() {
  return culebra::_canvas_detail::screen_width();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t
culebra_runtime_canvas_screen_height() {
  return culebra::_canvas_detail::screen_height();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t
culebra_runtime_canvas_get_screen_pixel(int64_t x, int64_t y) {
  return culebra::_canvas_detail::get_screen_pixel(static_cast<int>(x),
                                                   static_cast<int>(y));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE double
culebra_runtime_canvas_screen_scale() {
  return culebra::_canvas_detail::screen_scale();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_ttf_advance(
    int64_t font, int64_t codepoint, int64_t size) {
  return culebra::_canvas_detail::ttf_advance(font, codepoint, size);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_ttf_ascent(
    int64_t font, int64_t size) {
  return culebra::_canvas_detail::ttf_ascent(font, size);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_target(
    int64_t id, int64_t line, int64_t col) {
  int64_t prev = culebra::_canvas_detail::target(id);
  if (prev < 0) {
    auto r = culebra::_canvas_detail::refusal();
    throw culebra::CulebraError(r.kind, r.message, line, col);
  }
  return prev;
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_sprite_width(
    int64_t id) {
  return culebra::_canvas_detail::sprite_width(id);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_sprite_height(
    int64_t id) {
  return culebra::_canvas_detail::sprite_height(id);
}
inline void _culebra_canvas_blit_check(
    bool ok, int64_t line, int64_t col) {
  if (!ok)
    throw culebra::CulebraError(
        "ValueError", culebra::_canvas_detail::kSelfBlitError, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_blit(
    int64_t id, int64_t dx, int64_t dy, int64_t sx, int64_t sy, int64_t sw,
    int64_t sh, int64_t flags, int64_t line, int64_t col) {
  _culebra_canvas_blit_check(
      culebra::_canvas_detail::blit(id, static_cast<int>(dx),
                                    static_cast<int>(dy), static_cast<int>(sx),
                                    static_cast<int>(sy), static_cast<int>(sw),
                                    static_cast<int>(sh), flags),
      line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_blit_scaled(
    int64_t id, int64_t dx, int64_t dy, int64_t dw, int64_t dh, int64_t sx,
    int64_t sy, int64_t sw, int64_t sh, int64_t flags, int64_t alpha,
    int64_t line, int64_t col) {
  _culebra_canvas_blit_check(
      culebra::_canvas_detail::blit_scaled(id, dx, dy, dw, dh, sx, sy, sw, sh,
                                           flags, alpha),
      line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_present(
    int64_t line, int64_t col) {
  culebra::_canvas_detail::present();
  if (const char* e = culebra::_canvas_detail::window_error())
    throw culebra::CulebraError("RuntimeError", e, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_buttons() {
  return culebra::_canvas_detail::buttons();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_mouse_x() {
  return culebra::_canvas_detail::mouse_x();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_mouse_y() {
  return culebra::_canvas_detail::mouse_y();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t
culebra_runtime_canvas_mouse_buttons() {
  return culebra::_canvas_detail::mouse_buttons();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_key(uint8_t tag,
                                                                  int64_t data) {
  auto sv = _culebra_str_view(tag, data);
  return culebra::_canvas_detail::key(std::string(sv).c_str());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_title(
    uint8_t tag, int64_t data) {
  auto sv = _culebra_str_view(tag, data);
  culebra::_canvas_detail::set_title(std::string(sv).c_str());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_canvas_key_pop() {
  return _culebra_heap_str(culebra::_canvas_detail::key_pop());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_canvas_char_pop() {
  return _culebra_heap_str(culebra::_canvas_detail::char_pop());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_closing() {
  return culebra::_canvas_detail::closing();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_windowed() {
  return culebra::_canvas_detail::windowed();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_toggle_fullscreen() {
  culebra::_canvas_detail::toggle_fullscreen();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_is_fullscreen() {
  return culebra::_canvas_detail::is_fullscreen();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_show_cursor() {
  culebra::_canvas_detail::show_cursor();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_hide_cursor() {
  culebra::_canvas_detail::hide_cursor();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_cursor_hidden() {
  return culebra::_canvas_detail::cursor_hidden();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_canvas_clipboard_get() {
  return _culebra_heap_str(culebra::_canvas_detail::clipboard_get());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_clipboard_set(
    uint8_t tag, int64_t data) {
  auto sv = _culebra_str_view(tag, data);
  culebra::_canvas_detail::clipboard_set(std::string(sv).c_str());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_set_resizable(
    bool enabled) {
  culebra::_canvas_detail::set_resizable(enabled);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_window_resized() {
  return culebra::_canvas_detail::window_resized();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE double culebra_runtime_canvas_dt() {
  return culebra::_canvas_detail::dt();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_set_target_fps(
    int64_t fps) {
  culebra::_canvas_detail::set_target_fps(fps);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_fps() {
  return culebra::_canvas_detail::fps();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE double culebra_runtime_canvas_mouse_wheel() {
  return culebra::_canvas_detail::mouse_wheel();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_pad_available(
    int64_t index) {
  return culebra::_canvas_detail::pad_available(index);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE double culebra_runtime_canvas_pad_axis(
    int64_t index, int64_t axis) {
  return culebra::_canvas_detail::pad_axis(index, axis);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_pad_button(
    int64_t index, int64_t button) {
  return culebra::_canvas_detail::pad_button(index, button);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_pad_pressed(
    int64_t index, int64_t button) {
  return culebra::_canvas_detail::pad_pressed(index, button);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_canvas_pad_name(
    int64_t index) {
  return _culebra_heap_str(culebra::_canvas_detail::pad_name(index));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_pad_rumble(
    int64_t index, double left, double right, double sec) {
  culebra::_canvas_detail::pad_rumble(index, left, right, sec);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_pad_mappings(
    uint8_t tag, int64_t data) {
  auto sv = _culebra_str_view(tag, data);
  return culebra::_canvas_detail::pad_mappings(std::string(sv).c_str());
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_joy_count() {
  return culebra::_canvas_detail::joy_count();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_canvas_joy_name(
    int64_t index) {
  return _culebra_heap_str(culebra::_canvas_detail::joy_name(index));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_canvas_joy_guid(
    int64_t index) {
  return _culebra_heap_str(culebra::_canvas_detail::joy_guid(index));
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_joy_axes(
    int64_t index) {
  return culebra::_canvas_detail::joy_axes(index);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_joy_buttons(
    int64_t index) {
  return culebra::_canvas_detail::joy_buttons(index);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_joy_hats(
    int64_t index) {
  return culebra::_canvas_detail::joy_hats(index);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE double culebra_runtime_canvas_joy_axis(
    int64_t index, int64_t axis) {
  return culebra::_canvas_detail::joy_axis(index, axis);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_joy_button(
    int64_t index, int64_t button) {
  return culebra::_canvas_detail::joy_button(index, button);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_joy_hat(
    int64_t index, int64_t hat) {
  return culebra::_canvas_detail::joy_hat(index, hat);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_canvas_quit() {
  culebra::_canvas_detail::quit();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE bool culebra_runtime_canvas_can_quit() {
  return culebra::_canvas_detail::can_quit();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_width() {
  return culebra::_canvas_detail::width();
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_canvas_height() {
  return culebra::_canvas_detail::height();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_from_iso_nanos(
    const char* s, int64_t line, int64_t col) {
  auto r = culebra::_time_detail::parse_iso_nanos(s ? s : "");
  if (!r) {
    throw culebra::CulebraError("ValueError",
        culebra::format("Time.from_iso: invalid ISO 8601 '{}'",
                        s ? s : ""),
        line, col);
  }
  return *r;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_parse_nanos(
    const char* s, const char* fmt, int64_t line, int64_t col) {
  // A field `fmt` leaves out defaults as in `from_parts`; the whole of `s` must
  // be read, and the fields must name one date rather than carry into the next.
  std::tm tm{};
  tm.tm_year = 70;
  tm.tm_mday = 1;
  auto* end = culebra::os_strptime(s ? s : "", fmt ? fmt : "", &tm);
  if (!end || *end) {
    throw culebra::CulebraError("ValueError",
        culebra::format("Time.parse: '{}' does not match '{}'",
                        s ? s : "", fmt ? fmt : ""),
        line, col);
  }
  if (auto bad = culebra::_time_detail::civil_out_of_range(
          tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
          tm.tm_sec, 0))
    culebra::_time_detail::throw_value(
        culebra::format("Time.parse: '{}' must be between {} and {}, got {}",
                        bad->name, bad->lo, bad->hi, bad->got),
        line, col);
  return culebra::_time_detail::from_tm_nanos(tm, 0, /*utc=*/false);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_time_iso_nanos(
    int64_t nanos, int64_t utc) {
  return _culebra_heap_str(culebra::_time_detail::format_iso_nanos(nanos, utc != 0));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_time_format_nanos(
    int64_t nanos, const char* fmt, int64_t utc) {
  return _culebra_heap_str(culebra::_time_detail::format_strftime_nanos(
      nanos, fmt ? fmt : "", utc != 0));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_weekday_nanos(
    int64_t nanos, int64_t utc) {
  return culebra::_time_detail::iso_weekday(
      culebra::_time_detail::to_tm_nanos(nanos, utc != 0));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitObject*
culebra_runtime_time_parts_nanos(int64_t nanos, int64_t utc) {
  auto tm = culebra::_time_detail::to_tm_nanos(nanos, utc != 0);
  auto sub = culebra::_time_detail::split_nanos(nanos).second;
  auto* o = culebra_runtime_object_new();
  auto put = [&](JitKeyName k, int64_t v) {
    _jit_object_set_named(o, k, /*mut=*/false, TAG_LONG, v, 0, 0);
  };
  put("year",       tm.tm_year + 1900);
  put("month",      tm.tm_mon + 1);
  put("day",        tm.tm_mday);
  put("hour",       tm.tm_hour);
  put("minute",     tm.tm_min);
  put("second",     tm.tm_sec);
  put("nanosecond", sub);
  put("weekday",    culebra::_time_detail::iso_weekday(tm));
  put("dayofyear",  tm.tm_yday + 1);
  return o;
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_from_parts_nanos(
    JitObject* o, int64_t utc) {
  // Each part is a Long in its calendar range (civil_out_of_range): the
  // inverse of `parts` names one date.
  auto get_long = [&](JitKeyName k, int64_t fallback) -> int64_t {
    auto* entry = _find_property(o, k);
    if (!entry) return fallback;
    if (entry->value.tag != TAG_LONG)
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("Time.from_parts: '{}' must be a Long, got {}",
                          k.view(),
                          culebra_runtime_type_of(entry->value.tag)),
          0, 0);
    return entry->value.data;
  };
  int64_t y = get_long("year", 1970), mo = get_long("month", 1), d = get_long("day", 1),
          h = get_long("hour", 0), mi = get_long("minute", 0),
          se = get_long("second", 0), ns = get_long("nanosecond", 0);
  if (auto bad = culebra::_time_detail::civil_out_of_range(y, mo, d, h, mi, se, ns))
    culebra::_time_detail::throw_value(
        culebra::format("Time.from_parts: '{}' must be between {} and {}, got {}",
                        bad->name, bad->lo, bad->hi, bad->got),
        0, 0);
  std::tm tm{};
  tm.tm_year = static_cast<int>(y - 1900);
  tm.tm_mon  = static_cast<int>(mo - 1);
  tm.tm_mday = static_cast<int>(d);
  tm.tm_hour = static_cast<int>(h);
  tm.tm_min  = static_cast<int>(mi);
  tm.tm_sec  = static_cast<int>(se);
  return culebra::_time_detail::from_tm_nanos(tm, ns, utc != 0);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_add_nanos(
    int64_t nanos, int64_t years, int64_t months,
    int64_t days, int64_t hours, int64_t minutes, int64_t seconds,
    int64_t utc) {
  // The fields are Longs but std::tm's are ints: fold the sub-day ones into
  // whole days plus a remainder, and refuse anything past the ±292-year range
  // (a span of under 600 years, 220000 days) before narrowing.
  auto beyond = [](int64_t v, int64_t limit) { return v < -limit || v > limit; };
  int64_t clock, minute_secs, whole_days;
  if (__builtin_mul_overflow(hours, int64_t{3600}, &clock) ||
      __builtin_mul_overflow(minutes, int64_t{60}, &minute_secs) ||
      __builtin_add_overflow(clock, minute_secs, &clock) ||
      __builtin_add_overflow(clock, seconds, &clock) ||
      __builtin_add_overflow(days, clock / 86400, &whole_days) ||
      beyond(years, 600) || beyond(months, 600 * 12) || beyond(whole_days, 220000))
    culebra::_time_detail::throw_out_of_range();
  auto tm = culebra::_time_detail::to_tm_nanos(nanos, utc != 0);
  auto sub = culebra::_time_detail::split_nanos(nanos).second;
  if (years || months) {
    int target_year = tm.tm_year + 1900 + static_cast<int>(years);
    int target_month_total = tm.tm_mon + static_cast<int>(months);
    target_year += target_month_total / 12;
    int target_month = target_month_total % 12;
    if (target_month < 0) { target_month += 12; target_year -= 1; }
    int last = culebra::_time_detail::days_in_month(target_year, target_month + 1);
    int target_day = tm.tm_mday > last ? last : tm.tm_mday;
    tm.tm_year = target_year - 1900;
    tm.tm_mon = target_month;
    tm.tm_mday = target_day;
  }
  tm.tm_mday += static_cast<int>(whole_days);
  tm.tm_sec  += static_cast<int>(clock % 86400);
  return culebra::_time_detail::from_tm_nanos(tm, sub, utc != 0);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE int64_t culebra_runtime_time_start_of_nanos(
    int64_t nanos, const char* unit, int64_t utc, int64_t line, int64_t col) {
  auto tm = culebra::_time_detail::to_tm_nanos(nanos, utc != 0);
  std::string_view u(unit ? unit : "");
  if      (u == "year")   { tm.tm_mon = 0; tm.tm_mday = 1; tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = 0; }
  else if (u == "month")  { tm.tm_mday = 1; tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = 0; }
  else if (u == "day")    { tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = 0; }
  else if (u == "hour")   { tm.tm_min = 0; tm.tm_sec = 0; }
  else if (u == "minute") { tm.tm_sec = 0; }
  else {
    throw culebra::CulebraError(
        "ValueError",
        culebra::format("Instant.start_of: unknown unit '{}' "
                        "(year/month/day/hour/minute)",
                        std::string(u)),
        line, col);
  }
  return culebra::_time_detail::from_tm_nanos(tm, 0, utc != 0);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_sys_exit(int64_t code) {
  culebra::end_process(static_cast<int>(code));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_sys_env(
    const char* name) {
  const char* v = std::getenv(name);
  return _culebra_heap_str(std::string(v ? v : ""));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE double culebra_runtime_sys_time() {
  return culebra::monotonic_seconds();
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_sys_getcwd(
    int64_t line, int64_t col) {
  std::error_code ec;
  auto p = std::filesystem::current_path(ec);
  if (ec) _fs_throw_io("Sys.getcwd", line, col, ec);
  return _culebra_heap_str(p.string());
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_sys_chdir(
    const char* path, int64_t line, int64_t col) {
  std::error_code ec;
  std::filesystem::current_path(std::filesystem::path(path ? path : ""), ec);
  if (ec) _fs_throw_io(
      culebra::format("Sys.chdir('{}')", path ? path : ""), line, col, ec);
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_sys_data_dir(
    const char* app, int64_t line, int64_t col) {
  return _culebra_heap_str(
      culebra::_sys_data_dir(app ? app : "", line, col));
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_sys_set_env(
    const char* name, const char* value, int64_t line, int64_t col) {
  if (culebra::os_setenv(name ? name : "", value ? value : "", 1) != 0) {
    std::error_code ec(errno, std::generic_category());
    _fs_throw_io(culebra::format("Sys.set_env('{}')", name ? name : ""),
                 line, col, ec);
  }
}

CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitArray* culebra_runtime_sys_argv() {
  // A source Isolate.spawn_source runs reads what it was handed.
  if (const auto& source_argv = culebra::current_source_slot().argv)
    return source_argv();
  auto& argv = culebra::sys_argv();
  auto* r = culebra_runtime_array_new();
  for (const auto& s : argv) {
    auto* str = _culebra_heap_str(s);
    culebra_runtime_array_push(r, TAG_STRING,
                               reinterpret_cast<int64_t>(str));
  }
  return r;
}

// --- JSON ---

// JSON logic lives in json.h (culebra::json), shared with the interp
// (stdlib_kernels.h) so values, error texts, and positions stay
// byte-identical across backends. These policies adapt the neutral core
// to JitValues.

struct _JitJsonReader {
  using Value = JitValue;
  // What a value is read as: itself, or for a view the value it reads as.
  struct Plain {
    JitOwnedVal held{TAG_NIL, 0};  // the view's value, when `v` is one
    JitValue v;
    explicit Plain(const JitValue& in) : v(in) {
      JitValue whole;
      if (in.tag != TAG_OBJECT ||
          !_jit_view_plain(reinterpret_cast<JitObject*>(in.data), &whole, 0, 0))
        return;
      held = JitOwnedVal(whole);
      v = held.v;
    }
  };
  static culebra::json::Kind kind(const JitValue& v) {
    using culebra::json::Kind;
    switch (v.tag) {
      case TAG_NIL:    return Kind::Nil;
      case TAG_BOOL:   return Kind::Bool;
      case TAG_LONG:   return Kind::Long;
      case TAG_FLOAT:  return Kind::Float;
      case TAG_STRING:
      case TAG_STRINGVIEW: return Kind::String;
      // Array and Tuple share JitArray storage; Set renders in insertion
      // order — all three are JSON arrays.
      case TAG_ARRAY:
      case TAG_TUPLE:
      case TAG_SET:    return Kind::Seq;
      // A handle that is not a view of plain data (Plain above) is a
      // resource, with nothing to write: refused rather than written as {}.
      case TAG_OBJECT:
        return reinterpret_cast<JitObject*>(v.data)->has_handle ? Kind::Other
                                                                 : Kind::Object;
    }
    return Kind::Other;
  }
  static bool as_bool(const JitValue& v) { return v.data != 0; }
  static int64_t as_long(const JitValue& v) { return v.data; }
  static double as_double(const JitValue& v) {
    return _culebra_float_to_double(v.data);
  }
  static std::string_view as_string(const JitValue& v) {
    return _culebra_str_view(v.tag, v.data);
  }
  static size_t seq_size(const JitValue& v) {
    if (v.tag == TAG_SET) return reinterpret_cast<JitSet*>(v.data)->members.size();
    return reinterpret_cast<JitArray*>(v.data)->size;
  }
  static const JitValue& seq_at(const JitValue& v, size_t i) {
    if (v.tag == TAG_SET)
      return reinterpret_cast<JitSet*>(v.data)->members[i].value();
    return reinterpret_cast<JitArray*>(v.data)->items[i];
  }
  static bool object_has_non_string_keys(const JitValue& v) {
    auto* obj = reinterpret_cast<JitObject*>(v.data);
    return obj->non_string_props && !obj->non_string_props->empty();
  }
  static std::vector<std::pair<std::string_view, const JitValue*>>
  object_entries(const JitValue& v) {
    auto* obj = reinterpret_cast<JitObject*>(v.data);
    std::vector<std::pair<std::string_view, const JitValue*>> entries;
    if (!obj->shape) return entries;
    entries.reserve(obj->prop_size());
    for (size_t i = 0; i < obj->prop_size(); i++) {
      entries.emplace_back(obj->prop_name(i), &obj->slots[i].value);
    }
    return entries;
  }
  static std::string type_name(const JitValue& v) {
    if (v.tag == TAG_OBJECT)
      if (auto* h = reinterpret_cast<JitObject*>(v.data)->handle_of())
        return h->what();
    return _culebra_tag_name(v.tag);
  }
};

// Each built heap object (JitArray, JitObject, allocated String) is +1
// owned by the caller, who hands ownership to the user binding.
struct _JitJsonBuilder {
  using Value = JitValue;
  using Object = JitObject*;
  using Array = JitArray*;
  static JitValue make_null() { return {TAG_NIL, 0}; }
  static JitValue boolean(bool b) { return {TAG_BOOL, b ? 1 : 0}; }
  static JitValue integer(int64_t n) { return {TAG_LONG, n}; }
  static JitValue real(double d) {
    return {TAG_FLOAT, _culebra_double_to_bits(d)};
  }
  static JitValue string(std::string&& s) {
    return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(s))};
  }
  static JitObject* object_new() { return culebra_runtime_object_new(); }
  static void object_set(JitObject*& o, const std::string& key, JitValue&& v) {
    // is_init: a repeated key replaces the earlier one, as in an object literal.
    _jit_object_set_keyed(o, key, false, v.tag, v.data, 0, 0,
                          /*is_init=*/true);
  }
  static JitValue object_done(JitObject*&& o) {
    return {TAG_OBJECT, reinterpret_cast<int64_t>(o)};
  }
  static JitArray* array_new() { return culebra_runtime_array_new(); }
  static void array_push(JitArray*& a, JitValue&& v) {
    culebra_runtime_array_push(a, v.tag, v.data);
  }
  static JitValue array_done(JitArray*&& a) {
    return {TAG_ARRAY, reinterpret_cast<int64_t>(a)};
  }
  // Raw +1 heap objects: release the partial container / finished value
  // when a parse throws mid-way. The container abandons funnel through the
  // single value releaser so there is exactly one bare RC site here (the
  // release is a no-op for non-heap tags).
  static void object_abandon(JitObject*& o) {
    JitValue v{TAG_OBJECT, reinterpret_cast<int64_t>(o)};
    abandon_value(v);
  }
  static void array_abandon(JitArray*& a) {
    JitValue v{TAG_ARRAY, reinterpret_cast<int64_t>(a)};
    abandon_value(v);
  }
  static void abandon_value(JitValue& v) {
    culebra_runtime_value_release(v.tag, v.data);
  }
};

// RAII guard for a transferred-+1 JitValue. Releases on scope exit
// (normal or throw), so adapter code that takes ownership of a
// positional argument doesn't have to plumb the release through every
// error path. Use `.disarm()` to opt out of the auto-release when the
// value is forwarded into a callee that consumes it.
struct _JitValueGuard {
  int8_t tag;
  int64_t data;
  bool armed = true;
  ~_JitValueGuard() {
    if (armed) _culebra_value_release_impl(tag, data);
  }
  void disarm() { armed = false; }
};

// Splat / explicit kwarg resolver shared between every built-in
// Append an `env` Object's String-keyed entries as name/value pairs.
// `obj` is borrowed (no ref drop). Returns false on the first non-String
// value (partial fill left in `out`) so the caller can release its owned
// refs before throwing; true if every value was a String.
inline bool _ns_env_object_pairs(
    JitObject* obj, std::vector<std::pair<std::string, std::string>>& out) {
  if (!obj->shape) return true;
  for (size_t k = 0; k < obj->prop_size(); k++) {
    const JitValue& sv = obj->slots[k].value;
    if (sv.tag != TAG_STRING && sv.tag != TAG_STRINGVIEW) return false;
    out.emplace_back(std::string(obj->prop_name(k)),
                     std::string(_culebra_str_view(sv.tag, sv.data)));
  }
  return true;
}

// kwarg adapter. The constructor merges splats+kwargs into a single
// name-keyed map (same algorithm as the user-fn runtime resolver:
// splats merge left-to-right with later wins, then explicit kwargs
// layer on top regardless of order). Each map entry owns a +1 ref to
// its value — the destructor drops any leftover entries on every
// exit path, so error throws during typed-take don't leak.

// A `share` Object (name -> SharedBuffer) resolved for a child process, in
// two halves so each caller keeps its own cleanup discipline: collect the
// (name, buffer) pairs while nothing has been allocated yet, then turn
// them into the CULEBRA_SHARE_* env entries and the fds the child inherits.
// Borrows the Object. Shared by the kwarg resolver and the positional
// adapters below — `share:` reached only the resolver before, so a call the
// compile-time keyword peephole did not handle (the VM's direct call, or
// `let f = Proc.run; f(cmd, share: ...)` on any backend) dropped it silently
// and the child could not attach the buffer.
using JitShareList =
    std::vector<std::pair<std::string, culebra::SharedBufferRef>>;
inline std::string _ns_proc_share_bufs(JitValue raw, std::string_view ctx,
                                      JitShareList& out) {
  if (raw.tag != TAG_OBJECT)
    return std::string(ctx) +
           ": share must be an Object of name -> SharedBuffer";
  auto* obj = reinterpret_cast<JitObject*>(raw.data);
  if (!obj->shape) return {};
  for (size_t k = 0; k < obj->prop_size(); k++) {
    std::string name(obj->prop_name(k));
    const JitValue& bv = obj->slots[k].value;
    auto* buf = _jit_as_shared_buffer(bv);
    if (!buf)
      return culebra::format("{}: share `{}` must be a SharedBuffer", ctx, name);
    out.emplace_back(name, _jit_shared_buf(buf)->core);
  }
  return {};
}

inline void _ns_proc_share_apply(
    const JitShareList& bufs,
    std::vector<std::pair<std::string, std::string>>& env_out,
    std::vector<int>& fds_out) {
  for (const auto& [name, buf] : bufs) {
    auto [fd, env_val] = culebra::prepare_share_buffer(buf, name);
    env_out.emplace_back(culebra::share_env_key(name), std::move(env_val));
    fds_out.push_back(fd);
  }
}

class _JitKwargResolver {
 public:
  _JitKwargResolver(int64_t n_kw, const char* const* kw_keys,
                    JitValue* kw_vals, int64_t n_splat,
                    JitValue* splat_objs, int64_t line, int64_t col,
                    std::string_view ctx)
      : line_(line), col_(col), ctx_(ctx) {
    try {
      build_merged(n_kw, kw_keys, kw_vals, n_splat, splat_objs);
    } catch (...) {
      // build_merged threw mid-loop (both throw sites are in the splat
      // pass, which runs before any kwarg slot is moved into the map).
      // The map holds only splat-retained copies — release those, then
      // the caller-side +1s nobody consumed yet: every kwarg slot and
      // every splat operand. The JIT callers emit no slab cleanup of
      // their own (consume-at-store, callee-consumes), so this is
      // the sole releaser on the throw edge.
      release_merged();
      for (int64_t i = 0; i < n_kw; i++) {
        _culebra_value_release_impl(kw_vals[i].tag, kw_vals[i].data);
      }
      for (int64_t i = 0; i < n_splat; i++) {
        _culebra_value_release_impl(splat_objs[i].tag, splat_objs[i].data);
      }
      throw;
    }
    // Splat operand +1s served their purpose (we retained the values
    // they contained); drop them now.
    for (int64_t i = 0; i < n_splat; i++) {
      _culebra_value_release_impl(splat_objs[i].tag, splat_objs[i].data);
    }
  }
  ~_JitKwargResolver() { release_merged(); }

  _JitKwargResolver(const _JitKwargResolver&) = delete;
  _JitKwargResolver& operator=(const _JitKwargResolver&) = delete;

  // Look up `name` and verify its tag matches `want_tag`. On a tag
  // mismatch raises a TypeError via `fail`. Absent → nullopt.
  std::optional<JitValue> take_typed(std::string_view name, int8_t want_tag,
                                      std::string_view want_name) {
    auto it = merged_.find(name);
    if (it == merged_.end()) return std::nullopt;
    auto v = it->second;
    merged_.erase(it);
    if (v.tag != want_tag) {
      _culebra_value_release_impl(v.tag, v.data);
      // Canonical typed-param message, matching the interp binder
      // (`parameter '<name>' expects <Type>`). `ctx_` is kept for the
      // ad-hoc Proc messages that still build their own strings.
      fail(culebra::param_type_error_message(name, want_name));
    }
    return v;
  }

  // Like take_typed but accepts String or StringView and returns the bytes
  // as an owned std::string (StringView is non-refcounted, so the release is
  // a no-op). Absent → nullopt. Lets built-ins accept either string flavor.
  std::optional<std::string> take_string(std::string_view name) {
    auto it = merged_.find(name);
    if (it == merged_.end()) return std::nullopt;
    auto v = it->second;
    merged_.erase(it);
    if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW) {
      _culebra_value_release_impl(v.tag, v.data);
      fail(culebra::param_type_error_message(name, "String"));
    }
    std::string s(_culebra_str_view(v.tag, v.data));
    _culebra_value_release_impl(v.tag, v.data);
    return s;
  }

  // Like take_string but for an optional (`String?`) kwarg: an explicit nil is
  // treated as absent (→ nullopt), matching interp's nil-default params (cwd).
  // A non-String / non-Nil value fails with the `String?` message.
  std::optional<std::string> take_string_or_nil(std::string_view name) {
    auto it = merged_.find(name);
    if (it == merged_.end()) return std::nullopt;
    auto v = it->second;
    merged_.erase(it);
    if (v.tag == TAG_NIL) return std::nullopt;
    if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW) {
      _culebra_value_release_impl(v.tag, v.data);
      fail(culebra::param_type_error_message(name, "String?"));
    }
    std::string s(_culebra_str_view(v.tag, v.data));
    _culebra_value_release_impl(v.tag, v.data);
    return s;
  }

  // Resolve an `env` (`Object?`) kwarg into name/value pairs (appended to
  // `out`). Returns true if a non-nil Object was present. An explicit nil is
  // absent (interp's nil default); a non-Object / non-Nil fails `Object?`; a
  // non-String value inside is tagged with ctx_.
  bool take_env(std::vector<std::pair<std::string, std::string>>& out) {
    auto it = merged_.find("env");
    if (it == merged_.end()) return false;
    auto raw = it->second;
    merged_.erase(it);
    if (raw.tag == TAG_NIL) return false;
    if (raw.tag != TAG_OBJECT) {
      _culebra_value_release_impl(raw.tag, raw.data);
      fail("parameter 'env' expects Object?");
    }
    bool ok = _ns_env_object_pairs(reinterpret_cast<JitObject*>(raw.data), out);
    _culebra_value_release_impl(raw.tag, raw.data);
    if (!ok) fail(std::string(ctx_) + ": env values must be String", "TypeError");
    return true;
  }

  // Resolve a `share` Object (name -> SharedBuffer handle) into CULEBRA_SHARE_*
  // env entries (appended to `env_out`) plus the fds the child inherits
  // (appended to `fds_out`). Returns true if `share` was present.
  bool take_share(std::vector<std::pair<std::string, std::string>>& env_out,
                  std::vector<int>& fds_out) {
    // `share` is an optional Object (nil = absent, like interp's nil default);
    // a non-Object / non-Nil reuses interp's descriptive top-level message.
    auto it = merged_.find("share");
    if (it == merged_.end()) return false;
    auto raw = it->second;
    merged_.erase(it);
    if (raw.tag == TAG_NIL) return false;
    // Collect (name, buffer) first so a validation throw can't leak `raw`.
    JitShareList entries;
    std::string err = _ns_proc_share_bufs(raw, ctx_, entries);
    _culebra_value_release_impl(raw.tag, raw.data);
    if (!err.empty()) fail(err);
    _ns_proc_share_apply(entries, env_out, fds_out);
    return true;
  }

  // The stdin / stdout / stderr words of Proc.run and Proc.spawn into
  // `words`, each left as it is ("pipe") when absent.
  void take_stdio(std::string (&words)[3]) {
    static constexpr std::string_view kNames[3] = {"stdin", "stdout", "stderr"};
    for (int k = 0; k < 3; k++) {
      if (auto v = take_string(kNames[k])) words[k] = std::move(*v);
    }
  }

  // Throw if any kwargs went unread — i.e. unknown to this built-in.
  void validate_consumed() {
    if (merged_.empty()) return;
    fail(culebra::unknown_kwarg_message(culebra::canonical_unknown_kwarg(merged_)));
  }

  // Throw a CulebraError at the call's position. Releases the merged map's
  // remaining values before throwing.
  [[noreturn]] void fail(const std::string& msg,
                          std::string_view kind = "TypeError") {
    release_merged();
    throw culebra::CulebraError(std::string(kind), msg, line_, col_);
  }

 private:
  void build_merged(int64_t n_kw, const char* const* kw_keys,
                    JitValue* kw_vals, int64_t n_splat,
                    JitValue* splat_objs) {
    for (int64_t i = 0; i < n_splat; i++) {
      auto sv = splat_objs[i];
      if (auto err = _jit_splat_operand_error(sv); !err.empty())
        throw culebra::CulebraError("TypeError", err, line_, col_);
      auto* obj = reinterpret_cast<JitObject*>(sv.data);
      if (!obj->shape) continue;
      for (size_t k = 0; k < obj->prop_size(); k++) {
        auto& v = obj->slots[k].value;
        culebra_runtime_value_retain(v.tag, v.data);
        insert_or_replace(obj->prop_name(k), v);
      }
    }
    for (int64_t i = 0; i < n_kw; i++) {
      insert_or_replace(kw_keys[i], kw_vals[i]);
    }
  }
  void insert_or_replace(std::string_view name, JitValue v) {
    auto it = merged_.find(name);
    if (it == merged_.end()) {
      merged_.emplace(name, v);
    } else {
      _culebra_value_release_impl(it->second.tag, it->second.data);
      it->second = v;
    }
  }
  void release_merged() {
    for (auto& [_, v] : merged_) {
      _culebra_value_release_impl(v.tag, v.data);
    }
    merged_.clear();
  }

  std::unordered_map<std::string_view, JitValue> merged_;
  int64_t line_;
  int64_t col_;
  std::string_view ctx_;
};

// Single dispatcher for the JIT side: `lines != 0` switches into the
// JSON-Lines emitter (requires Array/Tuple/Set, rejects indent > 0).
CULEBRA_RT_KEEP CULEBRA_RT_INLINE const char* culebra_runtime_json_stringify(
    int8_t tag, int64_t data, int64_t indent, int8_t sort_keys,
    int8_t lines) {
  if (!lines) {
    return _culebra_heap_str(culebra::json::stringify<_JitJsonReader>(
        {tag, data}, indent, sort_keys != 0));
  }
  if (indent > 0) {
    throw culebra::CulebraError("TypeError",
        "JSON.stringify: lines=true is incompatible with indent>0");
  }
  return _culebra_heap_str(culebra::json::stringify_lines<_JitJsonReader>(
      {tag, data}, sort_keys != 0));
}

// Parse driver: the shared core builds JitValues directly through
// _JitJsonBuilder; the returned root is +1 owned by the caller, who
// hands ownership to the user binding.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_json_parse(
    const char* s, int64_t len, const char* number_mode, int8_t lines,
    int8_t jsonc) {
  std::string_view src(s, static_cast<size_t>(len));
  if (!lines) {
    return culebra::json::parse<_JitJsonBuilder>(src, number_mode, jsonc != 0);
  }
  return culebra::json::parse_lines<_JitJsonBuilder>(src, number_mode,
                                                     jsonc != 0);
}

// Build the `{code, stdout, stderr, ok, signal, error}` result Object shared
// by Proc.run/all/race. Spawned => process result with `error` nil; a spawn
// failure => `ok:false` with the message in `error` (Proc.all's allSettled
// error representation).
inline JitObject* _culebra_proc_outcome_to_object(
    const culebra::proc::RunOutcome& oc, int64_t line, int64_t col) {
  auto* o = culebra_runtime_object_new();
  if (oc.spawned) {
    const auto& r = oc.result;
    culebra_runtime_object_set(o, "code", false, TAG_LONG, r.code, line, col);
    culebra_runtime_object_set(o, "stdout", false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(r.out)), line, col);
    culebra_runtime_object_set(o, "stderr", false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(r.err)), line, col);
    culebra_runtime_object_set(o, "ok", false, TAG_BOOL, r.ok ? 1 : 0, line, col);
    if (r.signal.empty()) {
      culebra_runtime_object_set(o, "signal", false, TAG_NIL, 0, line, col);
    } else {
      culebra_runtime_object_set(o, "signal", false, TAG_STRING,
          reinterpret_cast<int64_t>(_culebra_heap_str(r.signal)), line, col);
    }
    culebra_runtime_object_set(o, "error", false, TAG_NIL, 0, line, col);
    culebra_runtime_object_set(o, "timed_out", false, TAG_BOOL,
        r.timed_out ? 1 : 0, line, col);
  } else {
    culebra_runtime_object_set(o, "code", false, TAG_LONG, -1, line, col);
    culebra_runtime_object_set(o, "stdout", false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(std::string(""))), line, col);
    culebra_runtime_object_set(o, "stderr", false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(std::string(""))), line, col);
    culebra_runtime_object_set(o, "ok", false, TAG_BOOL, 0, line, col);
    culebra_runtime_object_set(o, "signal", false, TAG_NIL, 0, line, col);
    std::string msg = culebra::format("{} failed: {}", oc.err_what,
                                      std::system_category().message(oc.err_no));
    culebra_runtime_object_set(o, "error", false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(msg)), line, col);
    culebra_runtime_object_set(o, "timed_out", false, TAG_BOOL, 0, line, col);
  }
  return o;
}

// Parse a TAG_ARRAY of TAG_ARRAY<String> into argv vectors (for Proc.all/race).
// Elements accept String or StringView. Empty inner command => ValueError.
inline std::vector<std::vector<std::string>> _culebra_proc_parse_commands(
    int8_t commands_tag, int64_t commands_data, const char* ctx,
    int64_t line, int64_t col) {
  if (commands_tag != TAG_ARRAY) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: commands must be Array", ctx), line, col);
  }
  auto* outer = reinterpret_cast<JitArray*>(commands_data);
  std::vector<std::vector<std::string>> commands;
  commands.reserve(outer->size);
  for (size_t i = 0; i < outer->size; i++) {
    const JitValue& cv = outer->items[i];
    if (cv.tag != TAG_ARRAY) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: each command must be an Array of String", ctx),
          line, col);
    }
    auto* inner = reinterpret_cast<JitArray*>(cv.data);
    if (inner->size == 0) {
      throw culebra::CulebraError("ValueError",
          culebra::format("{}: empty command", ctx), line, col);
    }
    std::vector<std::string> argv;
    argv.reserve(inner->size);
    for (size_t j = 0; j < inner->size; j++) {
      const JitValue& e = inner->items[j];
      if (e.tag != TAG_STRING && e.tag != TAG_STRINGVIEW) {
        throw culebra::CulebraError("TypeError",
            culebra::format("{}: command elements must be String", ctx),
            line, col);
      }
      argv.emplace_back(_culebra_str_view(e.tag, e.data));
    }
    commands.push_back(std::move(argv));
  }
  return commands;
}

// Where a child's standard stream goes, from the word Proc.run's and
// Proc.spawn's stdin / stdout / stderr take: "pipe", "inherit" or "null".
// Any other word raises; on stdin it says where the text a child reads goes
// (stdin: took that text before it took a word).
inline culebra::proc::Stream _culebra_proc_stream(
    std::string_view word, std::string_view which, const char* ctx,
    int64_t line, int64_t col) {
  if (word == "pipe") return culebra::proc::Stream::Pipe;
  if (word == "inherit") return culebra::proc::Stream::Inherit;
  if (word == "null") return culebra::proc::Stream::Null;
  throw culebra::CulebraError("ValueError",
      culebra::format("{}: {} is \"pipe\", \"inherit\" or \"null\", not \"{}\"{}",
                      ctx, which, word,
                      which == "stdin" ? " (the text a child reads is input:)" : ""),
      line, col);
}

// The three streams from their words (stdin, stdout, stderr), with `input`
// held to them: a child reads it only through a stdin pipe, so input with
// stdin "inherit" or "null" says two things.
inline culebra::proc::Stdio _culebra_proc_stdio(
    const std::string (&words)[3], const std::string& input, const char* ctx,
    int64_t line, int64_t col) {
  culebra::proc::Stdio io{
      _culebra_proc_stream(words[0], "stdin", ctx, line, col),
      _culebra_proc_stream(words[1], "stdout", ctx, line, col),
      _culebra_proc_stream(words[2], "stderr", ctx, line, col)};
  if (io.in != culebra::proc::Stream::Pipe && !input.empty()) {
    throw culebra::CulebraError("ValueError",
        culebra::format("{}: input is read through stdin \"pipe\", not \"{}\"",
                        ctx, words[0]),
        line, col);
  }
  return io;
}

// The argv of one command (Proc.run / spawn / exec's `cmd`): a non-empty
// Array of String, else TypeError / ValueError naming `ctx`. Does not consume
// `cmd`.
inline std::vector<std::string> _culebra_proc_argv(
    int8_t cmd_tag, int64_t cmd_data, const char* ctx,
    int64_t line, int64_t col) {
  if (cmd_tag != TAG_ARRAY) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: cmd must be Array", ctx), line, col);
  }
  auto* cmd = reinterpret_cast<JitArray*>(cmd_data);
  std::vector<std::string> argv;
  argv.reserve(cmd->size);
  for (size_t i = 0; i < cmd->size; i++) {
    const JitValue& e = cmd->items[i];
    if (e.tag != TAG_STRING && e.tag != TAG_STRINGVIEW) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: command elements must be String", ctx),
          line, col);
    }
    argv.emplace_back(_culebra_str_view(e.tag, e.data));
  }
  if (argv.empty()) {
    throw culebra::CulebraError("ValueError",
        culebra::format("{}: empty command", ctx), line, col);
  }
  return argv;
}

// Shared core for both Proc.run JIT paths (positional trampoline + kwarg
// adapter). `cmd` must be a TAG_ARRAY of TAG_STRING; cwd/env_over may be
// null. A spawn failure (or `check` on a non-ok result) throws ProcessError;
// a normal non-zero exit / signal death is a `{ok:false}` result Object.
// Does not consume `cmd` — the compile side / trampoline releases it.
inline JitValue _culebra_proc_run_impl(
    int8_t cmd_tag, int64_t cmd_data, const std::string* cwd,
    const culebra::proc::EnvSpec* env_over,
    const std::string& input, bool check, int64_t timeout,
    int64_t line, int64_t col,
    const std::vector<int>* inherit_fds = nullptr,
    const culebra::proc::Stdio& io = {}) {
  auto argv = _culebra_proc_argv(cmd_tag, cmd_data, "Proc.run", line, col);
  auto oc = culebra::proc::run_command(argv, cwd, env_over, input,
                                       timeout > 0 ? timeout : 0, inherit_fds,
                                       io);
  if (!oc.spawned) {
    throw culebra::CulebraError("ProcessError",
        culebra::format("Proc.run: {} failed: {}.", oc.err_what,
                        std::system_category().message(oc.err_no)),
        line, col);
  }
  if (check && !oc.result.ok) {
    throw culebra::CulebraError("ProcessError",
        culebra::format("Proc.run: command {}",
                        culebra::proc::failure_detail(oc.result)), line, col);
  }

  return {TAG_OBJECT,
          reinterpret_cast<int64_t>(_culebra_proc_outcome_to_object(oc, line, col))};
}

// Positional Proc.run(cmd) (no kwargs) — used by the trampoline and AOT.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_run(
    int8_t cmd_tag, int64_t cmd_data, int64_t line, int64_t col) {
  return _culebra_proc_run_impl(cmd_tag, cmd_data, nullptr, nullptr,
                                std::string(), false, 0, line, col);
}

// Kwarg adapter for Proc.run. Resolves cwd/env/stdin/check (plus `**splat`)
// via `_JitKwargResolver`, then runs the command. `cmd` is not consumed.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_run_kw(
    int8_t cmd_tag, int64_t cmd_data,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs,
    int64_t line, int64_t col) {
  _JitKwargResolver kw(n_kw, kw_keys, kw_vals, n_splat, splat_objs, line, col,
                       "Proc.run");
  // Resolve in param-declaration order (cwd, env, input, check, timeout,
  // share, inherit_env, stdin, stdout, stderr) so that when several kwargs
  // are ill-typed the *first* reported error is the one the canonical binder
  // reports.
  std::string cwd_str;
  const std::string* cwd_ptr = nullptr;
  if (auto v = kw.take_string_or_nil("cwd")) {
    cwd_str = std::move(*v);
    cwd_ptr = &cwd_str;
  }
  culebra::proc::EnvSpec env_spec;
  kw.take_env(env_spec.vars);
  std::string input;
  if (auto v = kw.take_string("input")) {
    input = std::move(*v);
  }
  bool check = false;
  if (auto v = kw.take_typed("check", TAG_BOOL, "Bool")) {
    check = v->data != 0;
  }
  int64_t timeout = 0;
  if (auto v = kw.take_typed("timeout", TAG_LONG, "Long")) timeout = v->data;
  std::vector<int> share_fds;
  // `share` rides in as env vars, so it must survive inherit_env:false — it
  // does, because these are the spec's own vars, not the parent's block.
  kw.take_share(env_spec.vars, share_fds);
  if (auto v = kw.take_typed("inherit_env", TAG_BOOL, "Bool")) {
    env_spec.inherit = v->data != 0;
  }
  const culebra::proc::EnvSpec* env_ptr =
      env_spec.is_default() ? nullptr : &env_spec;
  const std::vector<int>* fds_ptr = share_fds.empty() ? nullptr : &share_fds;
  std::string stdio[3] = {"pipe", "pipe", "pipe"};
  kw.take_stdio(stdio);
  kw.validate_consumed();
  auto io = _culebra_proc_stdio(stdio, input, "Proc.run", line, col);
  return _culebra_proc_run_impl(cmd_tag, cmd_data, cwd_ptr, env_ptr,
                                input, check, timeout, line, col, fds_ptr, io);
}

// Proc.all core (shared by trampoline + kwarg adapter). `commands` is not
// consumed. Returns an Array of result Objects (allSettled, input order).
inline JitValue _culebra_proc_all_impl(
    int8_t commands_tag, int64_t commands_data, int64_t limit, int64_t timeout,
    bool fail_fast, int64_t retries, int64_t line, int64_t col,
    const culebra::proc::EnvSpec* env = nullptr,
    const std::vector<int>* inherit_fds = nullptr) {
  auto commands = _culebra_proc_parse_commands(commands_tag, commands_data,
                                               "Proc.all", line, col);
  if (limit < 0) limit = 0;
  size_t failed = SIZE_MAX;
  auto outcomes = culebra::proc::run_all(
      commands, static_cast<size_t>(limit), nullptr, env, nullptr,
      timeout > 0 ? timeout : 0, fail_fast, &failed, retries > 0 ? retries : 0,
      inherit_fds);
  if (fail_fast && failed != SIZE_MAX) {
    throw culebra::CulebraError("ProcessError",
        culebra::format("Proc.all: command {} {}", failed,
                        culebra::proc::outcome_detail(outcomes[failed])),
        line, col);
  }
  auto* arr = culebra_runtime_array_new();
  for (auto& oc : outcomes) {
    auto* o = _culebra_proc_outcome_to_object(oc, line, col);
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return {TAG_ARRAY, reinterpret_cast<int64_t>(arr)};
}

// Positional Proc.all(commands) (no kwargs) — trampoline / AOT.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_all(
    int8_t commands_tag, int64_t commands_data, int64_t line, int64_t col) {
  return _culebra_proc_all_impl(commands_tag, commands_data, 0, 0, false, 0,
                                line, col);
}

// Kwarg adapter for Proc.all (resolves `limit`). `commands` is not consumed.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_all_kw(
    int8_t commands_tag, int64_t commands_data,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs, int64_t line, int64_t col) {
  _JitKwargResolver kw(n_kw, kw_keys, kw_vals, n_splat, splat_objs, line, col,
                       "Proc.all");
  int64_t limit = 0;
  if (auto v = kw.take_typed("limit", TAG_LONG, "Long")) limit = v->data;
  int64_t timeout = 0;
  if (auto v = kw.take_typed("timeout", TAG_LONG, "Long")) timeout = v->data;
  bool fail_fast = false;
  if (auto v = kw.take_typed("fail_fast", TAG_BOOL, "Bool"))
    fail_fast = v->data != 0;
  int64_t retries = 0;
  if (auto v = kw.take_typed("retries", TAG_LONG, "Long")) retries = v->data;
  culebra::proc::EnvSpec env_spec;
  std::vector<int> share_fds;
  kw.take_share(env_spec.vars, share_fds);
  if (auto v = kw.take_typed("inherit_env", TAG_BOOL, "Bool")) {
    env_spec.inherit = v->data != 0;
  }
  kw.validate_consumed();
  return _culebra_proc_all_impl(
      commands_tag, commands_data, limit, timeout, fail_fast, retries, line,
      col, env_spec.is_default() ? nullptr : &env_spec,
      share_fds.empty() ? nullptr : &share_fds);
}

// Proc.race(commands) — first to finish wins, the rest are killed. `commands`
// is not consumed. Empty list throws ValueError.
inline JitValue _culebra_proc_race_impl(
    int8_t commands_tag, int64_t commands_data, int64_t line, int64_t col,
    const culebra::proc::EnvSpec* env = nullptr,
    const std::vector<int>* inherit_fds = nullptr) {
  auto commands = _culebra_proc_parse_commands(commands_tag, commands_data,
                                               "Proc.race", line, col);
  if (commands.empty()) {
    throw culebra::CulebraError("ValueError",
        "Proc.race: empty command list", line, col);
  }
  auto [winner, oc] =
      culebra::proc::run_race(commands, 0, nullptr, env, nullptr, inherit_fds);
  (void)winner;
  return {TAG_OBJECT,
          reinterpret_cast<int64_t>(_culebra_proc_outcome_to_object(oc, line, col))};
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_race(
    int8_t commands_tag, int64_t commands_data, int64_t line, int64_t col) {
  return _culebra_proc_race_impl(commands_tag, commands_data, line, col);
}
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_race_kw(
    int8_t commands_tag, int64_t commands_data,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs, int64_t line, int64_t col) {
  _JitKwargResolver kw(n_kw, kw_keys, kw_vals, n_splat, splat_objs, line, col,
                       "Proc.race");
  culebra::proc::EnvSpec env_spec;
  std::vector<int> share_fds;
  kw.take_share(env_spec.vars, share_fds);
  if (auto v = kw.take_typed("inherit_env", TAG_BOOL, "Bool")) {
    env_spec.inherit = v->data != 0;
  }
  kw.validate_consumed();
  return _culebra_proc_race_impl(commands_tag, commands_data, line, col,
                                 env_spec.is_default() ? nullptr : &env_spec,
                                 share_fds.empty() ? nullptr : &share_fds);
}

// A Function the library keeps past the call that handed it over (a
// request's body producer, a part's stream, a response's stream, a parse's
// hooks): what it was read from can let it go meanwhile, so it takes its own
// +1, pinned because the collector does not count it, both dropped with the
// last copy of the handle.
// Only for a span that always ends: a pin is a root, so a native object that
// keeps a value for its own life keeps it in its handle instead (JitHandle),
// where the collector sees the edge (JitSearchIndex).
inline std::shared_ptr<JitClosure> _jit_keep_closure(JitValue fn) {
  auto* cls = reinterpret_cast<JitClosure*>(fn.data);
  culebra_runtime_value_retain(TAG_FUNC, fn.data);
  _gc_heap().pin(cls);
  return std::shared_ptr<JitClosure>(cls, [](JitClosure* p) {
    _gc_heap().unpin(p);
    culebra_runtime_value_release(TAG_FUNC, reinterpret_cast<int64_t>(p));
  });
}

#if defined(CULEBRA_HTTP_ENABLED)
// `r.json()` — parse the response body as JSON.
inline void _jit_http_json(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                          JitValue*) {
  JitValue self{self_tag, self_data};
  auto* o = reinterpret_cast<JitObject*>(self.data);
  size_t i = o->find_slot("body");
  std::string body;
  if (i != static_cast<size_t>(-1)) {
    JitValue b = o->slots[i].value;
    if (b.tag == TAG_STRING || b.tag == TAG_STRINGVIEW) {
      body = _culebra_str_view(b.tag, b.data);
    }
  }
  JitValue r = culebra_runtime_json_parse(
      body.data(), static_cast<int64_t>(body.size()), "auto", 0, 0);
  { *__ret = r; return; }
}

// Build the `{status, ok, body, headers}` response Object from an HttpResult,
// plus a `json()` method. `ok` is 2xx; a 4xx/5xx is a completed round-trip
// (ok:false). Transport failures never reach here — _http_run throws
// HttpError first.
inline JitObject* _culebra_http_result_to_object(
    culebra::http::HttpResult& r, int64_t line, int64_t col) {
  auto* o = culebra_runtime_object_new();
  culebra_runtime_object_set(o, "status", false, TAG_LONG, r.status, line, col);
  culebra_runtime_object_set(o, "ok", false, TAG_BOOL,
      (r.status >= 200 && r.status < 300) ? 1 : 0, line, col);
  culebra_runtime_object_set(o, "reason", false, TAG_STRING,
      reinterpret_cast<int64_t>(_culebra_heap_str(r.reason)), line, col);
  culebra_runtime_object_set(o, "body", false, TAG_STRING,
      reinterpret_cast<int64_t>(_culebra_heap_str(r.body)), line, col);
  // `headers`: one entry per name (case-insensitive), repeated fields joined
  // with ", " (RFC 9110 5.3, as Fetch's Headers.get). `header_pairs`: every
  // field as [name, value] in arrival order, for Set-Cookie, which a comma
  // join would corrupt.
  std::vector<std::pair<std::string, std::string>> joined;
  for (auto& [k, v] : r.headers) {
    auto it = std::find_if(joined.begin(), joined.end(), [&](auto& e) {
      return culebra::http::_iequals(e.first, k);
    });
    if (it == joined.end()) joined.emplace_back(k, v);
    else it->second += ", " + v;
  }
  auto* headers = culebra_runtime_object_new();
  if (!joined.empty()) headers->become_dict();   // peer-chosen names
  for (auto& [k, v] : joined) {
    _jit_object_set_keyed(headers, k, false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(v)), line, col);
  }
  culebra_runtime_object_set(o, "headers", false, TAG_OBJECT,
      reinterpret_cast<int64_t>(headers), line, col);
  auto* pairs = culebra_runtime_array_new();
  for (auto& [k, v] : r.headers) {
    auto* pair = culebra_runtime_array_new();
    culebra_runtime_array_push(pair, TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(k)));
    culebra_runtime_array_push(pair, TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(v)));
    culebra_runtime_array_push(pairs, TAG_ARRAY, reinterpret_cast<int64_t>(pair));
  }
  culebra_runtime_object_set(o, "header_pairs", false, TAG_ARRAY,
      reinterpret_cast<int64_t>(pairs), line, col);
  culebra_runtime_object_set(o, "json", false, TAG_FUNC,
      reinterpret_cast<int64_t>(_jit_make_handle_method(_jit_native<_jit_http_json>, 0)),
      line, col);
  return o;
}

// Backing state for a streamed response, owned by the adapter for the whole
// request: the `into:` output file, the `events:` decoder, and any callback
// exception (rethrown after the request returns).
struct JitHttpSink {
  std::ofstream ofs;
  culebra::http::SseDecoder sse;
  std::exception_ptr eptr;
};

// Call a sink's culebra callback with the value `make_arg` builds (consumed).
// A throw from either is kept in `st.eptr` and returns false, which aborts the
// transfer; the request's runner rethrows it as it is once the send is over.
extern "C++" template <class MakeArg>
inline bool _http_sink_call(JitClosure* cb, MakeArg make_arg, JitHttpSink& st) {
  try {
    JitValue r = _culebra_invoke1(cb, make_arg());
    _culebra_value_release_impl(r.tag, r.data);
    return true;
  } catch (...) {
    // thrown value: kept, and thrown again as it is after the send.
    st.eptr = std::current_exception();
    return false;
  }
}

// Configure `req.body_sink` from the `into` slab value: nil → buffer the body;
// TAG_STRING → write to that file path; TAG_FUNC → call per chunk. Else →
// TypeError.
inline void _http_setup_into(JitValue into, culebra::http::HttpRequest& req,
                             JitHttpSink& st, const char* ctx) {
  if (into.tag == TAG_NIL) return;
  if (into.tag == TAG_STRING || into.tag == TAG_STRINGVIEW) {
    std::string path(_culebra_str_view(into.tag, into.data));
    culebra::io_record(culebra::IoKind::Write, path);
    st.ofs.open(path, std::ios::binary);
    if (!st.ofs) {
      throw culebra::CulebraError(
          "IOError",
          culebra::format("{}: cannot open '{}' for writing", ctx, path), 0, 0);
    }
    req.body_sink = [&st](const char* d, size_t n) {
      st.ofs.write(d, static_cast<std::streamsize>(n));
      return static_cast<bool>(st.ofs);
    };
  } else if (into.tag == TAG_FUNC) {
    auto* cb = reinterpret_cast<JitClosure*>(into.data);
    req.body_sink = [cb, &st](const char* d, size_t n) {
      return _http_sink_call(cb, [&] {
        return JitValue{TAG_STRING, reinterpret_cast<int64_t>(
                                        _culebra_heap_str(std::string(d, n)))};
      }, st);
    };
  } else {
    throw culebra::CulebraError(
        "TypeError",
        culebra::format("{}: into must be a String path or a Function", ctx), 0, 0);
  }
}

// Configure `req.body_sink` to decode the body as Server-Sent Events and call
// `cb` with each {event, data, id}. Only an event stream (a 2xx of
// text/event-stream) is read as events; any other response keeps its body, so
// an error, or an answer that did not stream, stays readable. The request's
// own Accept wins over the one this asks for.
inline void _http_setup_events(JitClosure* cb, culebra::http::HttpRequest& req,
                               JitHttpSink& st) {
  req.sink_media_type = "text/event-stream";
  bool has_accept = false;
  for (auto& [k, v] : req.headers) {
    if (culebra::http::_iequals(k, "Accept")) has_accept = true;
  }
  if (!has_accept) req.headers.emplace_back("Accept", req.sink_media_type);
  st.sse.handler = [cb, &st](const culebra::http::SseEvent& e) {
    return _http_sink_call(cb, [&] {
      auto* ev = culebra_runtime_object_new();
      culebra_runtime_object_set(ev, "event", false, TAG_STRING,
          reinterpret_cast<int64_t>(_culebra_heap_str(e.type)), 0, 0);
      culebra_runtime_object_set(ev, "data", false, TAG_STRING,
          reinterpret_cast<int64_t>(_culebra_heap_str(e.data)), 0, 0);
      culebra_runtime_object_set(ev, "id", false, TAG_STRING,
          reinterpret_cast<int64_t>(_culebra_heap_str(e.id)), 0, 0);
      return JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(ev)};
    }, st);
  };
  req.body_sink = [&st](const char* d, size_t n) { return st.sse.feed(d, n); };
}

// The response sink of every Http request: `into` or `events`, at most one.
inline void _http_setup_sink(JitValue into, JitValue events,
                             culebra::http::HttpRequest& req, JitHttpSink& st,
                             const char* ctx) {
  if (events.tag == TAG_NIL) {
    _http_setup_into(into, req, st, ctx);
    return;
  }
  if (into.tag != TAG_NIL) {
    throw culebra::CulebraError(
        "TypeError",
        culebra::format("{}: pass at most one of into, events", ctx), 0, 0);
  }
  if (events.tag != TAG_FUNC) {
    throw culebra::CulebraError(
        "TypeError", culebra::format("{}: events must be a Function", ctx), 0, 0);
  }
  _http_setup_events(reinterpret_cast<JitClosure*>(events.data), req, st);
}

// Run a request (whose sink may have been set by _http_setup_sink): rethrow a
// callback exception first, then map a transport failure to HttpError, else
// return the response Object. Shared by every Http.* adapter.
inline JitValue _http_run(culebra::http::HttpRequest& req, JitHttpSink& st,
                          const char* ctx) {
  auto r = culebra::http::http_request(req);
  if (st.eptr) std::rethrow_exception(st.eptr);
  if (!r.ok) {
    throw culebra::CulebraError("HttpError", culebra::format("{}: {}", ctx, r.error),
                                0, 0);
  }
  return {TAG_OBJECT,
          reinterpret_cast<int64_t>(_culebra_http_result_to_object(r, 0, 0))};
}

// As _http_run, but against a persistent Http.client (id).
inline JitValue _http_run_client(int64_t id, culebra::http::HttpRequest& req,
                                 JitHttpSink& st, const char* ctx) {
  auto r = culebra::http::http_client_request(id, req);
  if (st.eptr) std::rethrow_exception(st.eptr);
  if (r.busy) {
    throw culebra::CulebraError("ValueError", r.error, _jit_thread.call_line,
                                _jit_thread.call_col);
  }
  if (!r.ok) {
    throw culebra::CulebraError("HttpError", culebra::format("{}: {}", ctx, r.error),
                                0, 0);
  }
  return {TAG_OBJECT,
          reinterpret_cast<int64_t>(_culebra_http_result_to_object(r, 0, 0))};
}

// Parse the `files` slab value into req.multipart for a multipart/form-data
// upload. Each Object entry is a part whose
// value is a String (text field), an Object ({content|path|stream, filename?,
// content_type?}), or an Array of those (repeated parts under one name). A
// path/stream part is streamed chunked so a big file or slow output never has to
// live in memory all at once.
inline void _http_setup_multipart(JitValue filesv,
                                  culebra::http::HttpRequest& req,
                                  JitHttpSink& st, const char* ctx) {
  if (filesv.tag != TAG_OBJECT) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: files must be an Object", ctx), 0, 0);
  }
  auto str_at = [&](JitObject* o, JitKeyName key,
                    bool& present) -> std::string {
    size_t i = o->find_slot(key);
    present = i != static_cast<size_t>(-1);
    if (!present) return std::string();
    JitValue v = o->slots[i].value;
    if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: files {} must be a String", ctx, key.view()), 0,
          0);
    }
    return std::string(_culebra_str_view(v.tag, v.data));
  };
  auto add_part = [&](const std::string& name, JitValue v) {
    culebra::http::MultipartPart part;
    part.name = name;
    if (v.tag == TAG_STRING || v.tag == TAG_STRINGVIEW) {  // bare String → field
      part.content = std::string(_culebra_str_view(v.tag, v.data));
      req.multipart.push_back(std::move(part));
      return;
    }
    if (v.tag != TAG_OBJECT) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: files['{}'] must be a String, Object, or Array",
                          ctx, name), 0, 0);
    }
    auto* o = reinterpret_cast<JitObject*>(v.data);
    bool dummy;
    part.filename = str_at(o, "filename", dummy);
    part.content_type = str_at(o, "content_type", dummy);
    // Detect the body source by presence only, count first, then type-check the
    // selected field inline — so the message + check order match interp exactly
    // (str_at would relocate the check earlier and drop the per-part name).
    size_t content_slot = o->find_slot("content");
    size_t path_slot = o->find_slot("path");
    size_t stream_slot = o->find_slot("stream");
    bool has_content = content_slot != static_cast<size_t>(-1);
    bool has_path = path_slot != static_cast<size_t>(-1);
    bool has_stream = stream_slot != static_cast<size_t>(-1);
    if (has_content + has_path + has_stream != 1) {
      throw culebra::CulebraError("TypeError",
          culebra::format(
              "{}: files['{}'] needs exactly one of content, path, stream",
              ctx, name), 0, 0);
    }
    if (has_content) {
      JitValue cv = o->slots[content_slot].value;
      if (cv.tag != TAG_STRING && cv.tag != TAG_STRINGVIEW) {
        throw culebra::CulebraError("TypeError",
            culebra::format("{}: files['{}'].content must be a String", ctx, name),
            0, 0);
      }
      part.content = std::string(_culebra_str_view(cv.tag, cv.data));
    } else if (has_path) {
      JitValue pv = o->slots[path_slot].value;
      if (pv.tag != TAG_STRING && pv.tag != TAG_STRINGVIEW) {
        throw culebra::CulebraError("TypeError",
            culebra::format("{}: files['{}'].path must be a String", ctx, name), 0,
            0);
      }
      std::string path(_culebra_str_view(pv.tag, pv.data));
      part.source = culebra::http::make_file_source(path);
      if (!part.source) {
        throw culebra::CulebraError("IOError",
            culebra::format("{}: cannot open '{}' for reading", ctx, path), 0, 0);
      }
      if (part.filename.empty()) {
        part.filename = std::filesystem::path(path).filename().string();
      }
    } else {  // stream: producer Function
      JitValue sv = o->slots[stream_slot].value;
      if (sv.tag != TAG_FUNC) {
        throw culebra::CulebraError("TypeError",
            culebra::format("{}: files['{}'].stream must be a Function (producer)",
                            ctx, name), 0, 0);
      }
      auto producer = _jit_keep_closure(sv);
      part.source = [producer, &st, ctx](std::string& out) -> bool {
        if (st.eptr) return false;  // a previous part already failed.
        try {
          JitValue r = _culebra_invoke0(producer.get());
          if (r.tag == TAG_NIL) return false;  // end of stream.
          if (r.tag != TAG_STRING && r.tag != TAG_STRINGVIEW) {
            _culebra_value_release_impl(r.tag, r.data);
            throw culebra::CulebraError("TypeError",
                culebra::format(
                    "{}: file stream producer must return a String or nil", ctx),
                0, 0);
          }
          out = _culebra_str_view(r.tag, r.data);
          _culebra_value_release_impl(r.tag, r.data);
          return true;
        } catch (...) {
          // thrown value: kept, and thrown again as it is after the send.
          st.eptr = std::current_exception();  // abort; rethrown after send.
          return false;
        }
      };
    }
    req.multipart.push_back(std::move(part));
  };
  auto* files = reinterpret_cast<JitObject*>(filesv.data);
  if (files->shape) {
    for (size_t k = 0; k < files->prop_size(); k++) {
      std::string name(files->prop_name(k));
      JitValue v = files->slots[k].value;
      if (v.tag == TAG_ARRAY) {
        auto* arr = reinterpret_cast<JitArray*>(v.data);
        for (size_t j = 0; j < arr->size; j++) add_part(name, arr->items[j]);
      } else {
        add_part(name, v);
      }
    }
  }
}

// Configure the request body from the `body` slab value: TAG_STRING → whole;
// TAG_FUNC → producer (called per chunk, returns next chunk String or nil),
// streamed chunked. `json` → application/json; `form` → urlencoded; `files` →
// multipart/form-data. Else → TypeError.
inline void _http_setup_body(JitValue bodyv, JitValue jsonv, JitValue formv,
                             JitValue filesv, JitValue ct,
                             culebra::http::HttpRequest& req, JitHttpSink& st,
                             const char* ctx) {
  // At most one of body / json / form / files. `json` → application/json;
  // `form` → application/x-www-form-urlencoded; `files` → multipart/form-data.
  bool has_json = jsonv.tag != TAG_NIL;
  bool has_form = formv.tag != TAG_NIL;
  bool has_files = filesv.tag != TAG_NIL;
  bool has_body =
      bodyv.tag == TAG_FUNC ||
      ((bodyv.tag == TAG_STRING || bodyv.tag == TAG_STRINGVIEW) &&
       !std::string_view(_culebra_str_view(bodyv.tag, bodyv.data)).empty());
  if (has_json + has_form + has_files + has_body > 1) {
    throw culebra::CulebraError(
        "TypeError",
        culebra::format("{}: pass at most one of body, json, form, files", ctx), 0,
        0);
  }
  if (has_json) {
    req.body = culebra_runtime_json_stringify(jsonv.tag, jsonv.data, 0, 0, 0);
    req.content_type = "application/json";
    return;
  }
  if (has_form) {
    if (formv.tag != TAG_OBJECT) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: form must be an Object of String", ctx), 0, 0);
    }
    culebra::http::HeaderList pairs;
    if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(formv.data), pairs)) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: form values must be String", ctx), 0, 0);
    }
    req.body = culebra::http::encode_query(pairs);
    req.content_type = "application/x-www-form-urlencoded";
    return;
  }
  if (has_files) {
    // Content-Type (multipart/form-data; boundary=...) is set by the http core.
    _http_setup_multipart(filesv, req, st, ctx);
    return;
  }
  // ct / body may be nil when this method is reached positional-only (the slow
  // path doesn't materialize defaults) — treat nil as the default: ct =
  // "text/plain", body = empty (no body), matching interp's resolved defaults.
  // interp resolves content_type via the strict Value::to_string(), so a
  // present non-String raises `expected String, got <T>` rather than coercing.
  if (ct.tag == TAG_STRING || ct.tag == TAG_STRINGVIEW) {
    req.content_type = std::string(_culebra_str_view(ct.tag, ct.data));
  } else if (ct.tag == TAG_NIL) {
    req.content_type = "text/plain";
  } else {
    culebra::throw_type_mismatch("String", _culebra_tag_name(ct.tag), 0, 0);
  }
  if (bodyv.tag == TAG_NIL) return;  // missing → no request body
  if (bodyv.tag == TAG_FUNC) {
    auto producer = _jit_keep_closure(bodyv);
    req.body_source = [producer, &st, ctx](std::string& out) -> bool {
      try {
        JitValue r = _culebra_invoke0(producer.get());
        if (r.tag == TAG_NIL) return false;  // end of stream
        if (r.tag != TAG_STRING && r.tag != TAG_STRINGVIEW) {
          _culebra_value_release_impl(r.tag, r.data);
          throw culebra::CulebraError(
              "TypeError",
              culebra::format("{}: body producer must return a String or nil", ctx),
              0, 0);
        }
        out = _culebra_str_view(r.tag, r.data);
        _culebra_value_release_impl(r.tag, r.data);
        return true;
      } catch (...) {
        // thrown value: kept, and thrown again as it is after the send.
        st.eptr = std::current_exception();  // abort; rethrown after send
        return false;
      }
    };
  } else if (bodyv.tag == TAG_STRING || bodyv.tag == TAG_STRINGVIEW) {
    req.body = _culebra_str_view(bodyv.tag, bodyv.data);
  } else {
    throw culebra::CulebraError(
        "TypeError",
        culebra::format("{}: body must be a String or a Function (producer)", ctx),
        0, 0);
  }
}
#endif  // CULEBRA_HTTP_ENABLED

// --- Proc.spawn live handle (JIT) ---
// The handle is a JitObject with data slots (_pid/_out/_err/_done/_result) and
// method-closure slots; each method reads `self` (the handle) via the JitFn
// `self` argument. Result is cached on first wait/poll (idempotent); `drop`
// (GC) best-effort reaps a child that was never waited on.

inline JitObject* _culebra_proc_result_to_object(
    culebra::proc::ProcResult&& pr, int64_t line, int64_t col) {
  culebra::proc::RunOutcome oc;
  oc.spawned = true;
  oc.result = std::move(pr);
  return _culebra_proc_outcome_to_object(oc, line, col);
}

// A child process Proc.spawn started: its pid and pipes, and once it has been
// waited on, what came of it. All of it here, where no program can rewrite a
// pid it would then signal or a descriptor it would then read.
struct JitProc final : JitHandle {
  int64_t pid;
  int out_fd, err_fd;
  bool own_pgroup;
  bool done = false;
  JitValue result{TAG_NIL, 0};  // the outcome wait() or poll() reported, owned
  JitProc(int64_t p, int o, int e, bool g)
      : JitHandle(Kind::Proc), pid(p), out_fd(o), err_fd(e), own_pgroup(g) {}
  std::string show() const override { return "[Proc]"; }
  bool same(const JitHandle&) const override { return false; }
  void each_value(Visit visit, void* ctx) override {
    if (result.tag != TAG_NIL) visit(ctx, result);
  }
};

inline void _jit_proc_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kProcHandle{"Proc", _jit_proc_fill};

inline JitProc* _jit_proc(JitValue self) {
  return _jit_self_handle<JitProc>(self, JitHandle::Kind::Proc, "Proc");
}
// The cached outcome, with a +1 for the caller.
inline JitValue _jit_proc_cached(JitProc* p) {
  culebra_runtime_value_retain(p->result.tag, p->result.data);
  return p->result;
}
// Cache `res_obj` (object_new's +1, which the handle adopts) and mark the
// process done; returns the outcome with a +1 for the caller.
inline JitValue _jit_proc_finish(JitProc* p, JitObject* res_obj) {
  p->result = {TAG_OBJECT, reinterpret_cast<int64_t>(res_obj)};
  p->done = true;
  culebra_runtime_value_retain(p->result.tag, p->result.data);
  return p->result;
}

inline void _jit_handle_wait(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t, JitValue*) {
  auto* p = _jit_proc({self_tag, self_data});
  JitValue ret;
  if (p->done) {
    ret = _jit_proc_cached(p);
  } else {
    try {
      auto pr = culebra::proc::wait_handle(p->pid, p->out_fd, p->err_fd,
                                           p->own_pgroup);
      ret = _jit_proc_finish(p, _culebra_proc_result_to_object(std::move(pr), 0, 0));
    } catch (const culebra::Interrupted&) {
      // wait_handle always SIGKILLs + fully reaps the child before throwing:
      // the pid/fds are already gone, so mark done (no cached result) --
      // otherwise a later wait()/poll()/drop() would retry against a pid the
      // OS may since have reused for an unrelated process.
      p->done = true;
      throw;
    }
  }
  { *__ret = ret; return; }
}
inline void _jit_handle_poll(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t, JitValue*) {
  auto* p = _jit_proc({self_tag, self_data});
  JitValue ret;
  if (p->done) {
    ret = _jit_proc_cached(p);
  } else {
    int status = 0;
    if (!culebra::proc::try_reap(p->pid, status)) {
      ret = {TAG_NIL, 0};  // still running
    } else {
      auto pr = culebra::proc::drain_reaped(status, p->out_fd, p->err_fd);
      ret = _jit_proc_finish(p, _culebra_proc_result_to_object(std::move(pr), 0, 0));
    }
  }
  { *__ret = ret; return; }
}
inline void _jit_handle_kill(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t n, JitValue* args) {
  auto* p = _jit_proc({self_tag, self_data});
  int sig = (n >= 1 && args[0].tag == TAG_LONG)
                ? static_cast<int>(args[0].data) : 15;
  if (!p->done) culebra::proc::kill_pid(p->pid, sig, p->own_pgroup);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_handle_drop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t, JitValue*) {
  auto* p = _jit_proc({self_tag, self_data});
  if (p->done) { *__ret = {TAG_NIL, 0}; return; }
  culebra::proc::kill_pid(p->pid, SIGKILL, p->own_pgroup);
  culebra::proc::wait_handle(p->pid, p->out_fd, p->err_fd, p->own_pgroup);
  p->done = true;
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_proc_fill(JitObject* meta) {
  _jit_handle_bind_method(meta, "wait", _jit_native<_jit_handle_wait>, 0);
  _jit_handle_bind_method(meta, "poll", _jit_native<_jit_handle_poll>, 0);
  _jit_handle_bind_method(meta, "kill", _jit_native<_jit_handle_kill>, 0);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_handle_drop>, 0);
}

inline JitValue _culebra_proc_build_handle(int64_t pid, int out_fd, int err_fd,
                                           bool own_pgroup) {
  return _jit_make_spec_handle(new JitProc(pid, out_fd, err_fd, own_pgroup),
                               kProcHandle);
}

// --- File handle (JIT) ---
// Methods read the handle's id and operate on the shared side table
// (culebra::_file_* helpers, stdlib_kernels.h).

// Binder-order argument checks, the same convention as wrap.h's
// jit_check_args (interp parity): a missing required argument is an
// ArityError at the call site, a wrong-typed one a TypeError at the
// argument's threaded position. A TAG_UNFILLED slot (defaulted kwarg the
// resolver left empty) counts as absent, never wrong-typed.
inline bool _jit_file_arg_present(int64_t n, JitValue* args,
                                             size_t i) {
  return static_cast<int64_t>(i) < n && args[i].tag != TAG_UNFILLED;
}
[[noreturn]] inline void _jit_file_missing_arg(const char* pname) {
  throw culebra::CulebraError(
      "ArityError", culebra::missing_required_arg_message(pname),
      _jit_thread.call_line, _jit_thread.call_col);
}
[[noreturn]] inline void _jit_file_param_type_error(const char* pname,
                                                    const char* expected,
                                                    size_t i) {
  auto pos = _jit_arg_pos(static_cast<int>(i));
  throw culebra::CulebraError(
      "TypeError",
      culebra::param_type_error_message(pname, expected),
      pos.line, pos.col);
}
// A required String positional (either representation), read as a view into
// the caller's own bytes. Arity first, then type, so a handle method reports
// the two the same way every other one does. Only valid for the duration of
// the call: `args` is the caller's frame.
inline std::string_view _jit_handle_req_string(int64_t n, JitValue* args,
                                               size_t i, const char* pname) {
  if (!_jit_file_arg_present(n, args, i)) _jit_file_missing_arg(pname);
  if (args[i].tag != TAG_STRING && args[i].tag != TAG_STRINGVIEW)
    _jit_file_param_type_error(pname, "String", i);
  return _culebra_str_view(args[i].tag, args[i].data);
}
// The same for a required Long.
inline int64_t _jit_handle_req_long(int64_t n, JitValue* args, size_t i,
                                    const char* pname) {
  if (!_jit_file_arg_present(n, args, i)) _jit_file_missing_arg(pname);
  if (args[i].tag != TAG_LONG) _jit_file_param_type_error(pname, "Long", i);
  return args[i].data;
}
// Untyped-param body check ("expected X, got Y" at the call site), the
// shape the interp's to_long()/to_string() conversions produce.
[[noreturn]] inline void _jit_file_body_type_error(const char* expected,
                                                   int8_t got_tag) {
  culebra_runtime_type_error_typed(_jit_thread.call_line, _jit_thread.call_col,
                                   expected, got_tag);
}

// A File handle: the id of its descriptor in the File table (_file_*).
inline void _jit_file_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kFileHandle{"File", _jit_file_fill};

inline void _jit_file_read(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                          int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_id_of(self, kFileHandle);
  // `n` is untyped with default nil (nil → rest of file), so a non-Long
  // is the interp's to_long() body error, not a param error.
  const bool has_n = _jit_file_arg_present(n, args, 0) &&
                     args[0].tag != TAG_NIL;
  if (has_n && args[0].tag != TAG_LONG)
    _jit_file_body_type_error("Long", args[0].tag);
  std::string out = has_n ? culebra::_file_read_n(id, args[0].data,
                                                  _jit_thread.call_line,
                                                  _jit_thread.call_col)
                          : culebra::_file_read_all(id, _jit_thread.call_line,
                                                    _jit_thread.call_col);
  { *__ret = {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(out))}; return; }
}
inline void _jit_file_write(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                           int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_id_of(self, kFileHandle);
  auto sv = _jit_handle_req_string(n, args, 0, "data");
  culebra::_file_write(id, sv, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_file_flush(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                           int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::_file_flush(_jit_id_of(self, kFileHandle),
                       _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_file_sync(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                          int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::_file_sync(_jit_id_of(self, kFileHandle), _jit_thread.call_line,
                      _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_file_truncate(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                              int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_id_of(self, kFileHandle);
  const int64_t size = _jit_handle_req_long(n, args, 0, "size");
  culebra::_file_truncate(id, size, _jit_thread.call_line,
                          _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_file_seek(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                          int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_id_of(self, kFileHandle);
  int64_t off = _jit_handle_req_long(n, args, 0, "offset");
  // `whence` is untyped with default "set" — a non-String is the interp's
  // to_string() body error.
  std::string_view whence = "set";
  if (_jit_file_arg_present(n, args, 1)) {
    if (args[1].tag != TAG_STRING && args[1].tag != TAG_STRINGVIEW)
      _jit_file_body_type_error("String", args[1].tag);
    whence = _culebra_str_view(args[1].tag, args[1].data);
  }
  culebra::_file_seek(id, off, whence, _jit_thread.call_line,
                      _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_file_tell(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                          int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t pos = culebra::_file_tell(
      _jit_id_of(self, kFileHandle), _jit_thread.call_line,
      _jit_thread.call_col);
  { *__ret = {TAG_LONG, pos}; return; }
}
inline void _jit_file_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                           int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::_file_close(_jit_id_of(self, kFileHandle));
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_file_drop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                          int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::_file_close(_jit_id_of(self, kFileHandle));
  { *__ret = {TAG_NIL, 0}; return; }
}

// lines()/chunks() steps, over [handle, id, (n)]. The handle keeps an
// anonymous `File.open(p).lines()` alive until the loop has run; an error
// reports at the call that made the iterator, not at the loop pulling it.
inline void _file_lines_fast_fn(JitIter* it, bool* done,
                                int8_t* out_tag, int64_t* out_data) {
  std::string out;
  *done = !culebra::_file_getline(it->v[1].data, out, it->pos.line,
                                  it->pos.col);
  if (*done) return;
  *out_tag = TAG_STRING;
  *out_data = reinterpret_cast<int64_t>(_culebra_heap_str(out));
}
inline void _file_chunks_fast_fn(JitIter* it, bool* done,
                                 int8_t* out_tag, int64_t* out_data) {
  std::string chunk = culebra::_file_read_n(it->v[1].data, it->v[2].data,
                                            it->pos.line, it->pos.col);
  *done = chunk.empty();
  if (*done) return;
  *out_tag = TAG_STRING;
  *out_data = reinterpret_cast<int64_t>(_culebra_heap_str(chunk));
}

// Closing a lines()/chunks() iterator closes the handle, so a broken for-in
// still releases the fd.
inline void _file_iter_close(JitIter* it) {
  culebra::_file_close(it->v[1].data);
}

inline JitObject* _file_iter_build(JitValue self, bool chunks, int64_t n) {
  JitValue id{TAG_LONG, _jit_id_of(self, kFileHandle)};
  culebra_runtime_value_retain(self.tag, self.data);  // iter keeps handle alive
  if (chunks)
    return _iter_wrap_source<&_file_chunks_fast_fn, &_file_iter_close>(
        {self, id, {TAG_LONG, n}}, _jit_call_site());
  return _iter_wrap_source<&_file_lines_fast_fn, &_file_iter_close>(
      {self, id}, _jit_call_site());
}
inline void _jit_file_lines(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                           int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  // dispose's close needs the handle: the iterator keeps a reference to it.
  auto* it = _file_iter_build(self, /*chunks=*/false, 0);
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}
inline void _jit_file_chunks(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const int64_t size = _jit_handle_req_long(n, args, 0, "n");
  auto* it = _file_iter_build(self, /*chunks=*/true, size);
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}

// The methods of a File. The thunks tolerate an omitted defaulted param (a
// TAG_UNFILLED arg falls to the thunk's own default), so a partial kwargs
// call works.
inline constexpr JitHandleMethod kJitFileMethods[] = {
    {"read", _jit_native<_jit_file_read>, 0,
     [] { return _jit_make_handle_meta({"n"}, {true}); }},
    {"write", _jit_native<_jit_file_write>, 1,
     [] { return _jit_make_handle_meta({"data"}, {false}); }},
    {"flush", _jit_native<_jit_file_flush>, 0},
    {"sync", _jit_native<_jit_file_sync>, 0},
    {"truncate", _jit_native<_jit_file_truncate>, 1,
     [] { return _jit_make_handle_meta({"size"}, {false}); }},
    {"seek", _jit_native<_jit_file_seek>, 1,
     [] { return _jit_make_handle_meta({"offset", "whence"}, {false, true}); }},
    {"tell", _jit_native<_jit_file_tell>, 0},
    {"lines", _jit_native<_jit_file_lines>, 0},
    {"chunks", _jit_native<_jit_file_chunks>, 1,
     [] { return _jit_make_handle_meta({"n"}, {false}); }},
    {"close", _jit_native<_jit_file_close>, 0},
};
inline void _jit_file_fill(JitObject* meta) {
  _jit_bind_methods<kJitFileMethods>(meta);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_file_drop>, 0);
}

inline JitValue _culebra_file_build_handle(int64_t id) {
  return _jit_make_id_handle(kFileHandle, id);
}

// --- FS.watch handle: iterable (the events) + close/drop. Mirrors interp
// make_watch_handle; both pull through the same fswatch core. --------------

// for-in pull: block for the next change. A close (or a stale id) ends the
// iteration; an interrupt propagates out as the cooperative Interrupted.
inline void _watch_events_fast_fn(JitIter* it, bool* done,
                                  int8_t* out_tag, int64_t* out_data) {
  int64_t id = it->v[0].data;
  culebra::fswatch::FsEvent ev;
  if (culebra::fswatch::fs_watch_next(id, ev) !=
      culebra::fswatch::Next::Event) {
    *done = true;
    return;
  }
  auto* o = culebra_runtime_object_new();
  o->set_or_append("path",
                   JitValue{TAG_STRING,
                            reinterpret_cast<int64_t>(_culebra_heap_str(ev.path))},
                   false);
  o->set_or_append(
      "kind",
      JitValue{TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(
                               culebra::fswatch::kind_name(ev.kind)))},
      false);
  *done = false;
  *out_tag = TAG_OBJECT;
  *out_data = reinterpret_cast<int64_t>(o);
}

// A watch handle: the id of its watcher in the fswatch table.
inline void _jit_watch_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kWatchHandle{"WatchHandle", _jit_watch_fill};

inline void _jit_watch_iter(JitValue* __ret, JitClosure*, int8_t self_tag,
                                           int64_t self_data, int64_t, JitValue*) {
  int64_t id = _jit_id_of({self_tag, self_data}, kWatchHandle);
  // No dispose: the handle owns the close, so `break` leaves a named handle
  // usable and an anonymous one is stopped by its own drop (interp twin).
  auto* it = _iter_wrap_source<&_watch_events_fast_fn>({{TAG_LONG, id}});
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}
inline void _jit_watch_close(JitValue* __ret, JitClosure*, int8_t self_tag,
                                            int64_t self_data, int64_t, JitValue*) {
  culebra::fswatch::fs_watch_close(_jit_id_of({self_tag, self_data}, kWatchHandle));
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_watch_drop(JitValue* __ret, JitClosure*, int8_t self_tag,
                                           int64_t self_data, int64_t, JitValue*) {
  culebra::fswatch::fs_watch_close(_jit_id_of({self_tag, self_data}, kWatchHandle));
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_watch_fill(JitObject* meta) {
  _jit_handle_bind_method(meta, "iter", _jit_native<_jit_watch_iter>, 0);
  _jit_handle_bind_method(meta, "close", _jit_native<_jit_watch_close>, 0);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_watch_drop>, 0);
}

inline JitValue _culebra_watch_build_handle(int64_t id) {
  return _jit_make_id_handle(kWatchHandle, id);
}

// --- IO.stdin() handle: a read-only reader over standard input, sharing the
// File reader shape (.lines() / .read(n=nil)). No fd/close — stdin isn't
// seekable or closeable, so it carries no resource and needs no drop. ------

// Per-step fast-fn for the .lines() iterator: yield each line (newline
// stripped) until EOF.
inline void _stdin_lines_fast_fn(JitIter*, bool* done,
                                 int8_t* out_tag, int64_t* out_data) {
  std::string out;
  if (!culebra::read_stdin_line_interruptible(out)) { *done = true; return; }
  *done = false;
  *out_tag = TAG_STRING;
  *out_data = reinterpret_cast<int64_t>(_culebra_heap_str(out));
}
inline void _jit_stdin_lines(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                            JitValue*) {
  // The iterator reads the thread-local stdin buffer, not the handle, so no
  // keep-alive capture is needed.
  auto* it = _iter_wrap_source<&_stdin_lines_fast_fn>({});
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}
// read(n=nil): nil → rest of stdin, Long → up to n bytes. A non-Long n is the
// interp's to_long() body error (mirrors _jit_file_read).
inline void _jit_stdin_read(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                           int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const bool has_n = _jit_file_arg_present(n, args, 0) &&
                     args[0].tag != TAG_NIL;
  if (has_n && args[0].tag != TAG_LONG)
    _jit_file_body_type_error("Long", args[0].tag);
  std::string out = has_n ? culebra::read_stdin_n_interruptible(
                                static_cast<size_t>(args[0].data))
                          : culebra::read_stdin_all_interruptible();
  { *__ret = {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(out))}; return; }
}
// Standard input holds nothing of its own: its id is unused.
inline void _jit_stdin_fill(JitObject* meta) {
  static const JitParamMeta* read_meta = _jit_make_handle_meta({"n"}, {true});
  _jit_handle_bind_method(meta, "read", _jit_native<_jit_stdin_read>, 0, read_meta);
  _jit_handle_bind_method(meta, "lines", _jit_native<_jit_stdin_lines>, 0);
}
inline constexpr JitIdHandleSpec kStdinHandle{"Stdin", _jit_stdin_fill};

inline JitValue _culebra_stdin_build_handle() {
  return _jit_make_id_handle(kStdinHandle, 0);
}

#if defined(CULEBRA_SQLITE_ENABLED)
// ===========================================================================
// SQLite — Database/Statement handles over the value-neutral cursor core
// (sqlite.h); this layer only does the JitValue/JitObject/JitArray
// marshalling.
// ===========================================================================

[[noreturn]] inline void _jit_sqlite_throw(const std::string& msg,
                                                      int64_t line, int64_t col) {
  throw culebra::CulebraError("SQLiteError", msg, line, col);
}

// culebra JitValue -> neutral BindVal (mirrors interp _sqlite_to_bind).
inline culebra::sqlite::BindVal _jit_sqlite_to_bind(JitValue v, int64_t line,
                                                    int64_t col) {
  using CT = culebra::sqlite::ColType;
  culebra::sqlite::BindVal b;
  switch (v.tag) {
    case TAG_NIL:
      b.type = CT::Null;
      break;
    case TAG_BOOL:
      b.type = CT::Integer;
      b.i = v.data ? 1 : 0;
      break;
    case TAG_LONG:
      b.type = CT::Integer;
      b.i = v.data;
      break;
    case TAG_FLOAT:
      b.type = CT::Float;
      b.d = _culebra_float_to_double(v.data);
      break;
    case TAG_STRING:
    case TAG_STRINGVIEW:
      b.type = CT::Text;
      b.text = _culebra_str_view(v.tag, v.data);
      break;
    default:
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("SQLite: cannot bind a {} value",
                          _culebra_tag_name(v.tag)),
          line, col);
  }
  return b;
}

// neutral Cell -> JitValue (runtime column-type mapping; mirrors interp).
inline JitValue _jit_sqlite_cell_to_value(const culebra::sqlite::Cell& c) {
  using CT = culebra::sqlite::ColType;
  switch (c.type) {
    case CT::Integer:
      return {TAG_LONG, c.i};
    case CT::Float:
      return culebra::jit_float(c.d);
    case CT::Text:
    case CT::Blob:
      return {TAG_STRING,
              reinterpret_cast<int64_t>(_culebra_heap_str(std::string(c.text)))};
    case CT::Null:
    default:
      return {TAG_NIL, 0};
  }
}

// Bind `params`: Array -> positional, Object -> named, nil -> none.
inline void _jit_sqlite_bind_params(int64_t stmt_id, JitValue params,
                                    int64_t line, int64_t col) {
  std::string err;
  if (params.tag == TAG_NIL) return;
  if (params.tag == TAG_ARRAY) {
    auto* arr = reinterpret_cast<JitArray*>(params.data);
    for (size_t i = 0; i < arr->size; i++) {
      auto b = _jit_sqlite_to_bind(arr->items[i], line, col);
      if (!culebra::sqlite::bind(stmt_id, static_cast<int>(i) + 1, b, &err))
        _jit_sqlite_throw(err, line, col);
    }
    return;
  }
  if (params.tag == TAG_OBJECT) {
    auto* obj = reinterpret_cast<JitObject*>(params.data);
    // A non-String key lives in the sidecar, not shape->names — reject it to
    // mirror the interp (which iterates every key and throws on a non-String).
    if (obj->non_string_props && !obj->non_string_props->empty()) {
      throw culebra::CulebraError(
          "TypeError", "SQLite: named parameter keys must be Strings", line, col);
    }
    if (obj->shape) {
      for (size_t k = 0; k < obj->prop_size(); k++) {
        std::string name(obj->prop_name(k));
        int pi = culebra::sqlite::bind_index(stmt_id, ":" + name);
        if (pi == 0) pi = culebra::sqlite::bind_index(stmt_id, "@" + name);
        if (pi == 0) pi = culebra::sqlite::bind_index(stmt_id, "$" + name);
        if (pi == 0)
          _jit_sqlite_throw(culebra::format("no such named parameter ':{}'", name),
                            line, col);
        auto b = _jit_sqlite_to_bind(obj->slots[k].value, line, col);
        if (!culebra::sqlite::bind(stmt_id, pi, b, &err))
          _jit_sqlite_throw(err, line, col);
      }
    }
    return;
  }
  throw culebra::CulebraError(
      "TypeError",
      culebra::format("SQLite: params must be an Array or Object, got {}",
                      _culebra_tag_name(params.tag)),
      line, col);
}

// Drive a statement to completion, collecting rows as Objects keyed by column.
inline JitValue _jit_sqlite_collect_rows(int64_t stmt_id, int64_t line,
                                         int64_t col) {
  auto* arr = culebra_runtime_array_new();
  int ncol = culebra::sqlite::column_count(stmt_id);
  std::vector<std::string> names(ncol);
  for (int i = 0; i < ncol; i++)
    names[i] = culebra::sqlite::column_name(stmt_id, i);
  std::string err;
  for (;;) {
    int rc = culebra::sqlite::step(stmt_id, &err);
    if (rc < 0) _jit_sqlite_throw(err, line, col);
    if (rc == 0) break;
    auto* row = culebra_runtime_object_new();
    for (int i = 0; i < ncol; i++) {
      JitValue v = _jit_sqlite_cell_to_value(culebra::sqlite::column(stmt_id, i));
      _jit_object_set_keyed(row, names[i], false, v.tag, v.data, line, col);
    }
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(row));
  }
  return {TAG_ARRAY, reinterpret_cast<int64_t>(arr)};
}

inline void _jit_sqlite_drain(int64_t stmt_id, int64_t line, int64_t col) {
  std::string err;
  for (;;) {
    int rc = culebra::sqlite::step(stmt_id, &err);
    if (rc < 0) _jit_sqlite_throw(err, line, col);
    if (rc == 0) break;
  }
}

// execute(db, sql, params) -> rows affected (transient statement).
inline JitValue _jit_sqlite_execute(int64_t db_id, const std::string& sql,
                                    JitValue params, int64_t line, int64_t col) {
  std::string err;
  int64_t st = culebra::sqlite::prepare(db_id, sql, &err);
  if (st < 0) _jit_sqlite_throw(err, line, col);
  try {
    _jit_sqlite_bind_params(st, params, line, col);
    _jit_sqlite_drain(st, line, col);
  } catch (...) {
    culebra::sqlite::finalize(st);
    throw;
  }
  culebra::sqlite::finalize(st);
  return {TAG_LONG, culebra::sqlite::changes(db_id)};
}

// query(db, sql, params) -> [Object] (transient statement).
inline JitValue _jit_sqlite_query(int64_t db_id, const std::string& sql,
                                  JitValue params, int64_t line, int64_t col) {
  std::string err;
  int64_t st = culebra::sqlite::prepare(db_id, sql, &err);
  if (st < 0) _jit_sqlite_throw(err, line, col);
  JitValue rows;
  try {
    _jit_sqlite_bind_params(st, params, line, col);
    rows = _jit_sqlite_collect_rows(st, line, col);
  } catch (...) {
    culebra::sqlite::finalize(st);
    throw;
  }
  culebra::sqlite::finalize(st);
  return rows;
}

// A Database handle and a Statement handle: the id of each in the sqlite
// tables. A Statement keeps its Database alive (its `kept`).
inline void _jit_sqlite_db_fill(JitObject* meta);
inline void _jit_sqlite_stmt_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kSqliteDbHandle{"Database", _jit_sqlite_db_fill};
inline constexpr JitIdHandleSpec kSqliteStmtHandle{"Statement", _jit_sqlite_stmt_fill};

// --- Statement handle methods ----------------------------------------------

inline int64_t _jit_sqlite_stmt_id(JitValue self) {
  return _jit_id_of(self, kSqliteStmtHandle);
}
// The owning Database's id.
inline int64_t _jit_sqlite_stmt_db_id(JitValue self) {
  return _jit_id_of(_jit_id_handle(self, kSqliteStmtHandle).kept[0], kSqliteDbHandle);
}

inline void _jit_sqlite_stmt_run(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t st = _jit_sqlite_stmt_id(self);
  int64_t db = _jit_sqlite_stmt_db_id(self);
  JitValue params = _jit_file_arg_present(n, args, 0) ? args[0] : JitValue{TAG_NIL, 0};
  culebra::sqlite::reset(st);
  _jit_sqlite_bind_params(st, params, _jit_thread.call_line, _jit_thread.call_col);
  _jit_sqlite_drain(st, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = JitValue{TAG_LONG, culebra::sqlite::changes(db)}; return; }
}
inline void _jit_sqlite_stmt_query(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t st = _jit_sqlite_stmt_id(self);
  JitValue params = _jit_file_arg_present(n, args, 0) ? args[0] : JitValue{TAG_NIL, 0};
  culebra::sqlite::reset(st);
  _jit_sqlite_bind_params(st, params, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = _jit_sqlite_collect_rows(st, _jit_thread.call_line, _jit_thread.call_col); return; }
}
inline void _jit_sqlite_stmt_finalize(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                     int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::sqlite::finalize(_jit_sqlite_stmt_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_sqlite_stmt_drop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                 int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::sqlite::finalize(_jit_sqlite_stmt_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_sqlite_stmt_fill(JitObject* meta) {
  static const JitParamMeta* params_meta =
      _jit_make_handle_meta({"params"}, {true});
  _jit_handle_bind_method(meta, "run", _jit_native<_jit_sqlite_stmt_run>, 0, params_meta);
  _jit_handle_bind_method(meta, "query", _jit_native<_jit_sqlite_stmt_query>, 0, params_meta);
  _jit_handle_bind_method(meta, "finalize", _jit_native<_jit_sqlite_stmt_finalize>, 0);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_sqlite_stmt_drop>, 0);
}

// `db_handle` is borrowed: the Statement keeps a count of its own on it.
inline JitValue _culebra_sqlite_build_stmt_handle(int64_t stmt_id,
                                                  JitValue db_handle) {
  culebra_runtime_value_retain(db_handle.tag, db_handle.data);
  return _jit_make_id_handle(kSqliteStmtHandle, stmt_id, {db_handle});
}

// --- Database handle methods ------------------------------------------------

inline int64_t _jit_sqlite_db_id(JitValue self) {
  return _jit_id_of(self, kSqliteDbHandle);
}

// Reads the required `sql` String arg (arity-checks + type-checks, like the
// File thunks), returning it by value.
inline std::string _jit_sqlite_take_sql(int64_t n, JitValue* args) {
  return std::string(_jit_handle_req_string(n, args, 0, "sql"));
}

inline void _jit_sqlite_db_execute(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t db = _jit_sqlite_db_id(self);
  std::string sql = _jit_sqlite_take_sql(n, args);
  JitValue params = _jit_file_arg_present(n, args, 1) ? args[1] : JitValue{TAG_NIL, 0};
  { *__ret = _jit_sqlite_execute(db, sql, params, _jit_thread.call_line,
                             _jit_thread.call_col); return; }
}
inline void _jit_sqlite_db_query(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t db = _jit_sqlite_db_id(self);
  std::string sql = _jit_sqlite_take_sql(n, args);
  JitValue params = _jit_file_arg_present(n, args, 1) ? args[1] : JitValue{TAG_NIL, 0};
  { *__ret = _jit_sqlite_query(db, sql, params, _jit_thread.call_line,
                           _jit_thread.call_col); return; }
}
inline void _jit_sqlite_db_prepare(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t db = _jit_sqlite_db_id(self);
  std::string sql = _jit_sqlite_take_sql(n, args);
  std::string err;
  int64_t st = culebra::sqlite::prepare(db, sql, &err);
  if (st < 0) _jit_sqlite_throw(err, _jit_thread.call_line, _jit_thread.call_col);
  // The Statement keeps a count of its own on this Database.
  { *__ret = _culebra_sqlite_build_stmt_handle(st, self); return; }
}
inline void _jit_sqlite_db_transaction(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                      int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t db = _jit_sqlite_db_id(self);
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("fn");
  if (args[0].tag != TAG_FUNC)
    _jit_file_param_type_error("fn", "Function", 0);
  auto* fn = reinterpret_cast<JitClosure*>(args[0].data);
  _jit_sqlite_execute(db, "BEGIN", JitValue{TAG_NIL, 0}, _jit_thread.call_line,
                      _jit_thread.call_col);
  try {
    // Owned across the COMMIT, which throws on a busy db or a deferred
    // constraint — the rollback arm below rethrows and would drop the +1.
    JitOwnedVal result(_culebra_invoke0(fn));
    _jit_sqlite_execute(db, "COMMIT", JitValue{TAG_NIL, 0}, _jit_thread.call_line,
                        _jit_thread.call_col);
    { *__ret = result.consume(); return; }
  } catch (...) {
    _jit_sqlite_execute(db, "ROLLBACK", JitValue{TAG_NIL, 0},
                        _jit_thread.call_line, _jit_thread.call_col);
    throw;
  }
}
inline void _jit_sqlite_db_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::sqlite::close_db(_jit_sqlite_db_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_sqlite_db_drop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::sqlite::close_db(_jit_sqlite_db_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_sqlite_db_fill(JitObject* meta) {
  static const JitParamMeta* exec_meta =
      _jit_make_handle_meta({"sql", "params"}, {false, true});
  static const JitParamMeta* sql_meta =
      _jit_make_handle_meta({"sql"}, {false});
  static const JitParamMeta* fn_meta = _jit_make_handle_meta({"fn"}, {false});
  _jit_handle_bind_method(meta, "execute", _jit_native<_jit_sqlite_db_execute>, 1, exec_meta);
  _jit_handle_bind_method(meta, "query", _jit_native<_jit_sqlite_db_query>, 1, exec_meta);
  _jit_handle_bind_method(meta, "prepare", _jit_native<_jit_sqlite_db_prepare>, 1, sql_meta);
  _jit_handle_bind_method(meta, "transaction", _jit_native<_jit_sqlite_db_transaction>, 1,
                          fn_meta);
  _jit_handle_bind_method(meta, "close", _jit_native<_jit_sqlite_db_close>, 0);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_sqlite_db_drop>, 0);
}

inline JitValue _culebra_sqlite_build_db_handle(int64_t db_id) {
  return _jit_make_id_handle(kSqliteDbHandle, db_id);
}
#endif  // CULEBRA_SQLITE_ENABLED

// ===========================================================================
// Net — Socket/Listener/UdpSocket handles over the value-neutral socket
// core (net.h), framing and all; this layer only does the JitValue/JitObject
// marshalling.
// ===========================================================================

[[noreturn]] inline void _jit_net_throw(const char* ctx,
                                                   const std::string& msg,
                                                   int64_t line, int64_t col) {
  throw culebra::CulebraError("NetError", culebra::format("{}: {}", ctx, msg), line,
                              col);
}

// Mirrors the interp `_net_check`: Eof is the caller's business, only
// Timeout/Error become NetError (with the core's shared wording).
inline void _jit_net_check(culebra::net::IoStatus st, const char* ctx,
                                      const std::string& err, int64_t line,
                                      int64_t col) {
  if (st == culebra::net::IoStatus::Timeout ||
      st == culebra::net::IoStatus::Error) {
    _jit_net_throw(ctx, culebra::net::status_message(st, err), line, col);
  }
}

// The three Net handles: each the id of its socket in the net table.
inline void _jit_net_socket_fill(JitObject* meta);
inline void _jit_net_listener_fill(JitObject* meta);
inline void _jit_net_udp_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kNetSocketHandle{"Socket", _jit_net_socket_fill};
inline constexpr JitIdHandleSpec kNetListenerHandle{"Listener", _jit_net_listener_fill};
inline constexpr JitIdHandleSpec kNetUdpHandle{"UdpSocket", _jit_net_udp_fill};

// The id of the Net handle a method was called on: the methods all three
// share accept any of them, and nothing else.
inline int64_t _jit_net_id(JitValue self) {
  return _jit_id_handle(
             self, {&kNetSocketHandle, &kNetListenerHandle, &kNetUdpHandle},
             "Net socket")
      .id;
}

inline JitValue _jit_net_str(const std::string& s) {
  return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(s))};
}

inline JitValue _jit_net_addr_object(const std::string& host,
                                                int port) {
  auto* o = culebra_runtime_object_new();
  o->set_or_append("host", _jit_net_str(host), false);
  o->set_or_append("port", JitValue{TAG_LONG, port}, false);
  return {TAG_OBJECT, reinterpret_cast<int64_t>(o)};
}

// --- Shared handle methods (all three shapes) -------------------------------

inline void _jit_net_set_timeout(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const int64_t ms = _jit_handle_req_long(n, args, 0, "ms");
  std::string err;
  if (!culebra::net::set_timeout(_jit_net_id(self), ms, &err))
    _jit_net_throw("Net.set_timeout", err, _jit_thread.call_line,
                   _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_net_is_open(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  bool open = culebra::net::is_open(_jit_net_id(self));
  { *__ret = {TAG_BOOL, open ? 1 : 0}; return; }
}
inline void _jit_net_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                          int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::net::close_handle(_jit_net_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_net_drop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                         int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::net::close_handle(_jit_net_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

// The set_timeout/is_open/close/drop every Net handle's meta carries.
inline void _jit_net_fill_common(JitObject* meta) {
  static const JitParamMeta* ms_meta = _jit_make_handle_meta({"ms"}, {false});
  _jit_handle_bind_method(meta, "set_timeout", _jit_native<_jit_net_set_timeout>, 1, ms_meta);
  _jit_handle_bind_method(meta, "is_open", _jit_native<_jit_net_is_open>, 0);
  _jit_handle_bind_method(meta, "close", _jit_native<_jit_net_close>, 0);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_net_drop>, 0);
}

// A Listener's or UdpSocket's address, which a program reads as fields: the
// runtime writes them once, and a handle refuses every write after.
inline JitValue _jit_net_with_addr(JitValue v, const std::string& host, int port) {
  auto* h = reinterpret_cast<JitObject*>(v.data);
  h->set_or_append("host", _jit_net_str(host), false);
  h->set_or_append("port", JitValue{TAG_LONG, port}, false);
  return v;
}

// --- Socket (connected TCP stream) ------------------------------------------

inline JitValue _culebra_net_build_socket_handle(int64_t id);

inline void _jit_net_sock_read(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                              int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const bool has_n = _jit_file_arg_present(n, args, 0) && args[0].tag != TAG_NIL;
  if (has_n && args[0].tag != TAG_LONG)
    _jit_file_body_type_error("Long", args[0].tag);
  std::string out, err;
  culebra::net::IoStatus st;
  if (has_n) {
    int64_t want = args[0].data;
    st = culebra::net::read(_jit_net_id(self),
                            static_cast<size_t>(want < 0 ? 0 : want), out, &err);
  } else {
    st = culebra::net::read_all(_jit_net_id(self), out, &err);
  }
  _jit_net_check(st, "Net.read", err, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = _jit_net_str(out); return; }  // Eof -> ""
}
inline void _jit_net_sock_read_line(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  std::string out, err;
  auto st = culebra::net::read_line(_jit_net_id(self), out, &err);
  if (st == culebra::net::IoStatus::Eof) { *__ret = {TAG_NIL, 0}; return; }
  _jit_net_check(st, "Net.read_line", err, _jit_thread.call_line,
                 _jit_thread.call_col);
  { *__ret = _jit_net_str(out); return; }
}
inline void _jit_net_sock_read_exact(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                    int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t want = _jit_handle_req_long(n, args, 0, "n");
  if (want < 0) want = 0;
  std::string out, err;
  auto st = culebra::net::read_exact(_jit_net_id(self),
                                     static_cast<size_t>(want), out, &err);
  if (st == culebra::net::IoStatus::Eof) {
    _jit_net_throw("Net.read_exact",
                   culebra::format("unexpected EOF ({} of {} bytes)", out.size(),
                                   want),
                   _jit_thread.call_line, _jit_thread.call_col);
  }
  _jit_net_check(st, "Net.read_exact", err, _jit_thread.call_line,
                 _jit_thread.call_col);
  { *__ret = _jit_net_str(out); return; }
}

// lines()'s step, over [handle, id]: the handle keeps an anonymous
// `Net.connect(...).lines()` alive, and a NetError in mid-iteration reports at
// the call that made the iterator.
inline void _net_lines_fast_fn(JitIter* it, bool* done,
                               int8_t* out_tag, int64_t* out_data) {
  int64_t id = it->v[1].data;
  std::string out, err;
  auto st = culebra::net::read_line(id, out, &err);
  if (st == culebra::net::IoStatus::Eof) { *done = true; return; }
  _jit_net_check(st, "Net.lines", err, it->pos.line, it->pos.col);
  *done = false;
  *out_tag = TAG_STRING;
  *out_data = reinterpret_cast<int64_t>(_culebra_heap_str(out));
}
inline void _jit_net_sock_lines(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_net_id(self);
  // The iterator keeps the socket alive, with no dispose to close it — unlike
  // File.lines a socket is usually written to after the loop, mirroring the
  // interp handle.
  culebra_runtime_value_retain(self.tag, self.data);
  auto* it = _iter_wrap_source<&_net_lines_fast_fn>(
      {self, {TAG_LONG, id}}, _jit_call_site());
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}

inline void _jit_net_sock_write(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("data");
  if (args[0].tag != TAG_STRING && args[0].tag != TAG_STRINGVIEW)
    _jit_file_param_type_error("data", "String", 0);
  std::string_view data = _culebra_str_view(args[0].tag, args[0].data);
  std::string err;
  auto st = culebra::net::write_all(_jit_net_id(self), data.data(), data.size(),
                                    &err);
  _jit_net_check(st, "Net.write", err, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_net_sock_shutdown_write(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                        int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  std::string err;
  if (!culebra::net::shutdown_write(_jit_net_id(self), &err))
    _jit_net_throw("Net.shutdown_write", err, _jit_thread.call_line,
                   _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_net_sock_set_nodelay(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                     int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const bool has_on = _jit_file_arg_present(n, args, 0);
  if (has_on && args[0].tag != TAG_BOOL)
    _jit_file_param_type_error("on", "Bool", 0);
  std::string err;
  if (!culebra::net::set_nodelay(_jit_net_id(self),
                                 has_on ? args[0].data != 0 : true, &err))
    _jit_net_throw("Net.set_nodelay", err, _jit_thread.call_line,
                   _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_net_sock_local_addr(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                    int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  std::string host, err;
  int port = 0;
  if (!culebra::net::local_addr(_jit_net_id(self), host, port, &err))
    _jit_net_throw("Net.local_addr", err, _jit_thread.call_line,
                   _jit_thread.call_col);
  { *__ret = _jit_net_addr_object(host, port); return; }
}
inline void _jit_net_sock_peer_addr(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  std::string host, err;
  int port = 0;
  if (!culebra::net::peer_addr(_jit_net_id(self), host, port, &err))
    _jit_net_throw("Net.peer_addr", err, _jit_thread.call_line,
                   _jit_thread.call_col);
  { *__ret = _jit_net_addr_object(host, port); return; }
}

inline void _jit_net_socket_fill(JitObject* h) {
  _jit_net_fill_common(h);
  static const JitParamMeta* read_meta = _jit_make_handle_meta({"n"}, {true});
  static const JitParamMeta* exact_meta = _jit_make_handle_meta({"n"}, {false});
  static const JitParamMeta* write_meta =
      _jit_make_handle_meta({"data"}, {false});
  static const JitParamMeta* on_meta = _jit_make_handle_meta({"on"}, {true});
  _jit_handle_bind_method(h, "read", _jit_native<_jit_net_sock_read>, 0, read_meta);
  _jit_handle_bind_method(h, "read_line", _jit_native<_jit_net_sock_read_line>, 0);
  _jit_handle_bind_method(h, "read_exact", _jit_native<_jit_net_sock_read_exact>, 1,
                          exact_meta);
  _jit_handle_bind_method(h, "lines", _jit_native<_jit_net_sock_lines>, 0);
  _jit_handle_bind_method(h, "write", _jit_native<_jit_net_sock_write>, 1, write_meta);
  _jit_handle_bind_method(h, "shutdown_write", _jit_native<_jit_net_sock_shutdown_write>, 0);
  _jit_handle_bind_method(h, "set_nodelay", _jit_native<_jit_net_sock_set_nodelay>, 0,
                          on_meta);
  _jit_handle_bind_method(h, "local_addr", _jit_native<_jit_net_sock_local_addr>, 0);
  _jit_handle_bind_method(h, "peer_addr", _jit_native<_jit_net_sock_peer_addr>, 0);
}

inline JitValue _culebra_net_build_socket_handle(int64_t id) {
  return _jit_make_id_handle(kNetSocketHandle, id);
}

// --- Listener ---------------------------------------------------------------

inline void _jit_net_listener_accept(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                    int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t cid = -1;
  std::string err;
  auto st = culebra::net::accept(_jit_net_id(self), &cid, &err);
  _jit_net_check(st, "Net.accept", err, _jit_thread.call_line,
                 _jit_thread.call_col);
  { *__ret = _culebra_net_build_socket_handle(cid); return; }
}

// iter()'s step — an endless accept loop, over what lines() keeps.
inline void _net_accept_fast_fn(JitIter* it, bool* done,
                                int8_t* out_tag, int64_t* out_data) {
  int64_t id = it->v[1].data;
  int64_t cid = -1;
  std::string err;
  auto st = culebra::net::accept(id, &cid, &err);
  _jit_net_check(st, "Net.accept", err, it->pos.line, it->pos.col);
  JitValue conn = _culebra_net_build_socket_handle(cid);
  *done = false;
  *out_tag = static_cast<int8_t>(conn.tag);
  *out_data = conn.data;
}
inline void _jit_net_listener_iter(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_net_id(self);
  // The iterator keeps the listener alive, as in lines() above.
  culebra_runtime_value_retain(self.tag, self.data);
  auto* it = _iter_wrap_source<&_net_accept_fast_fn>(
      {self, {TAG_LONG, id}}, _jit_call_site());
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}

// Per-worker handler for `listener.serve`: each worker thread deserializes the
// Sendable handler onto its own heap here, and the on_conn trampoline calls it.
// thread_local — one per worker thread. JitOwnedVal so teardown's reset()
// releases it (no hand-placed RC op), mirroring the interp's g_net_w_handler.
inline thread_local std::optional<JitOwnedVal> g_jit_net_w_handler;

inline void _jit_net_listener_serve(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("handler");
  if (args[0].tag != TAG_FUNC)
    _jit_file_param_type_error("handler", "Function", 0);
  const bool has_workers = _jit_file_arg_present(n, args, 1);
  if (has_workers && args[1].tag != TAG_LONG)
    _jit_file_param_type_error("workers", "Long", 1);
  int64_t id = _jit_net_id(self);
  int64_t workers = has_workers ? args[1].data : 0;

  // Serialize once here, so a non-Sendable handler is an error at serve() —
  // not a surprise on the first connection (mirrors the interp).
  auto snode = std::make_shared<culebra::sendable::SendNode>();
  try {
    culebra::JitSerCtx sc;
    *snode = culebra::jit_serialize(args[0], sc);
  } catch (culebra::CulebraError& e) {
    throw culebra::CulebraError(
        "SendError",
        culebra::format("Net.serve: handler is not Sendable: {}", e.what()),
        _jit_thread.call_line, _jit_thread.call_col);
  }
  culebra::net::ServeHooks hooks;
  hooks.setup = [snode, defaults = culebra::jit_snapshot_trait_defaults(),
                 source = culebra::current_source_origin()]() {
    // A worker runs the handler's code, so it holds the source it came from.
    if (source) culebra::set_source_origin(culebra::current_runtime(), source);
    culebra::jit_install_trait_defaults(defaults);
    JitValue h = culebra::jit_deserialize(*snode).consume();
    // Held only in this C++ slot → pin so the GC backstop won't sweep it.
    _gc_heap().pin(reinterpret_cast<void*>(h.data));
    g_jit_net_w_handler.emplace(h);
  };
  hooks.teardown = []() {
    if (g_jit_net_w_handler) {
      _gc_heap().unpin(
          reinterpret_cast<void*>(g_jit_net_w_handler->borrow().data));
    }
    g_jit_net_w_handler.reset();  // RAII release of the deserialized handler
  };
  hooks.on_conn = [](int64_t sid) {
    auto* cb =
        reinterpret_cast<JitClosure*>(g_jit_net_w_handler->borrow().data);
    // The pool ends a handler's failure (net.h ServePool::worker).
    JitOwnedVal ret{culebra_runtime_call_from_host([&] {
      return _culebra_invoke1(  // invoke consumes the socket handle's +1
          cb, _culebra_net_build_socket_handle(sid));
    })};
  };
  std::string err;
  if (!culebra::net::serve(id, static_cast<int>(workers), hooks, &err))
    _jit_net_throw("Net.serve", err, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_net_listener_fill(JitObject* h) {
  _jit_net_fill_common(h);
  static const JitParamMeta* serve_meta =
      _jit_make_handle_meta({"handler", "workers"}, {false, true});
  _jit_handle_bind_method(h, "accept", _jit_native<_jit_net_listener_accept>, 0);
  _jit_handle_bind_method(h, "serve", _jit_native<_jit_net_listener_serve>, 1, serve_meta);
  _jit_handle_bind_method(h, "iter", _jit_native<_jit_net_listener_iter>, 0);
}

inline JitValue _culebra_net_build_listener_handle(
    int64_t id, const std::string& host, int port) {
  return _jit_net_with_addr(_jit_make_id_handle(kNetListenerHandle, id), host, port);
}

// --- UdpSocket --------------------------------------------------------------

inline void _jit_net_udp_send_to(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("data");
  if (args[0].tag != TAG_STRING && args[0].tag != TAG_STRINGVIEW)
    _jit_file_param_type_error("data", "String", 0);
  if (!_jit_file_arg_present(n, args, 1)) _jit_file_missing_arg("host");
  if (args[1].tag != TAG_STRING && args[1].tag != TAG_STRINGVIEW)
    _jit_file_param_type_error("host", "String", 1);
  auto port = culebra::Port::checked(
      _jit_handle_req_long(n, args, 2, "port"), "Net.send_to",
      _jit_thread.call_line, _jit_thread.call_col);
  std::string_view data = _culebra_str_view(args[0].tag, args[0].data);
  std::string err;
  if (!culebra::net::udp_send_to(
          _jit_net_id(self), data.data(), data.size(),
          std::string(_culebra_str_view(args[1].tag, args[1].data)), port,
          &err))
    _jit_net_throw("Net.send_to", err, _jit_thread.call_line, _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_net_udp_recv_from(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const bool has_max = _jit_file_arg_present(n, args, 0);
  if (has_max && args[0].tag != TAG_LONG)
    _jit_file_param_type_error("max", "Long", 0);
  int64_t max = has_max ? args[0].data : 65536;
  if (max < 0) max = 0;
  std::string data, host, err;
  int port = 0;
  auto st = culebra::net::udp_recv_from(_jit_net_id(self),
                                        static_cast<size_t>(max), data, host,
                                        port, &err);
  _jit_net_check(st, "Net.recv_from", err, _jit_thread.call_line,
                 _jit_thread.call_col);
  auto* o = culebra_runtime_object_new();
  o->set_or_append("data", _jit_net_str(data), false);
  o->set_or_append("host", _jit_net_str(host), false);
  o->set_or_append("port", JitValue{TAG_LONG, port}, false);
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(o)}; return; }
}
inline void _jit_net_udp_set_broadcast(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                      int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const bool has_on = _jit_file_arg_present(n, args, 0);
  if (has_on && args[0].tag != TAG_BOOL)
    _jit_file_param_type_error("on", "Bool", 0);
  std::string err;
  if (!culebra::net::set_broadcast(_jit_net_id(self),
                                   has_on ? args[0].data != 0 : true, &err))
    _jit_net_throw("Net.set_broadcast", err, _jit_thread.call_line,
                   _jit_thread.call_col);
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_net_udp_fill(JitObject* h) {
  _jit_net_fill_common(h);
  static const JitParamMeta* send_meta =
      _jit_make_handle_meta({"data", "host", "port"}, {false, false, false});
  static const JitParamMeta* recv_meta = _jit_make_handle_meta({"max"}, {true});
  static const JitParamMeta* on_meta = _jit_make_handle_meta({"on"}, {true});
  _jit_handle_bind_method(h, "send_to", _jit_native<_jit_net_udp_send_to>, 3, send_meta);
  _jit_handle_bind_method(h, "recv_from", _jit_native<_jit_net_udp_recv_from>, 0, recv_meta);
  _jit_handle_bind_method(h, "set_broadcast", _jit_native<_jit_net_udp_set_broadcast>, 0,
                          on_meta);
}

inline JitValue _culebra_net_build_udp_handle(int64_t id, const std::string& host,
                                              int port) {
  return _jit_net_with_addr(_jit_make_id_handle(kNetUdpHandle, id), host, port);
}

// Spawn core: parse argv, spawn detached, return a live handle (or throw).
inline JitValue _culebra_proc_spawn_build(
    int8_t cmd_tag, int64_t cmd_data, const std::string* cwd,
    const culebra::proc::EnvSpec* env_over,
    const std::string& input, int64_t line, int64_t col,
    const std::vector<int>* inherit_fds = nullptr,
    const culebra::proc::Stdio& io = {}) {
  auto argv = _culebra_proc_argv(cmd_tag, cmd_data, "Proc.spawn", line, col);
  auto sr = culebra::proc::spawn_detached(argv, cwd, env_over, input,
                                          inherit_fds, io);
  if (!sr.spawned) {
    throw culebra::CulebraError("ProcessError",
        culebra::format("Proc.spawn: {} failed: {}.", sr.err_what,
                        std::system_category().message(sr.err_no)),
        line, col);
  }
  return _culebra_proc_build_handle(sr.pid, sr.out_fd, sr.err_fd, sr.own_pgroup);
}

// Positional Proc.spawn(cmd) (no kwargs) — trampoline / AOT.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_spawn(
    int8_t cmd_tag, int64_t cmd_data, int64_t line, int64_t col) {
  return _culebra_proc_spawn_build(cmd_tag, cmd_data, nullptr, nullptr,
                                   std::string(), line, col);
}

// Kwarg adapter for Proc.spawn (cwd/env/input/.../stdin/stdout/stderr).
// `cmd` is not consumed.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_proc_spawn_kw(
    int8_t cmd_tag, int64_t cmd_data,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs, int64_t line, int64_t col) {
  _JitKwargResolver kw(n_kw, kw_keys, kw_vals, n_splat, splat_objs, line, col,
                       "Proc.spawn");
  // Param-declaration order: cwd, env, input, share, inherit_env, stdin,
  // stdout, stderr (see the Proc.run note).
  std::string cwd_str;
  const std::string* cwd_ptr = nullptr;
  if (auto v = kw.take_string_or_nil("cwd")) {
    cwd_str = std::move(*v);
    cwd_ptr = &cwd_str;
  }
  culebra::proc::EnvSpec env_spec;
  kw.take_env(env_spec.vars);
  std::string input;
  if (auto v = kw.take_string("input")) input = std::move(*v);
  std::vector<int> share_fds;
  kw.take_share(env_spec.vars, share_fds);
  if (auto v = kw.take_typed("inherit_env", TAG_BOOL, "Bool")) {
    env_spec.inherit = v->data != 0;
  }
  const culebra::proc::EnvSpec* env_ptr =
      env_spec.is_default() ? nullptr : &env_spec;
  const std::vector<int>* fds_ptr = share_fds.empty() ? nullptr : &share_fds;
  std::string stdio[3] = {"pipe", "pipe", "pipe"};
  kw.take_stdio(stdio);
  kw.validate_consumed();
  auto io = _culebra_proc_stdio(stdio, input, "Proc.spawn", line, col);
  return _culebra_proc_spawn_build(cmd_tag, cmd_data, cwd_ptr, env_ptr,
                                   input, line, col, fds_ptr, io);
}

}  // extern "C"

// --- Compile-side dispatch (extension hook implementation) ---

namespace culebra {

// JitExtension fills the ExtensionHooks for the standard library
// (Math/IO/Random/Sys + bare globals like inspect/to_long/type_of and the
// `Math.range(N).<HOF>(...)` fusion peephole). Declared as a friend of
// JIT in jit.h so declare_runtime can reach the JIT internals it needs
// (builder_/module_/valueType_/make_*/extract_*/...) without the JIT
// class having to expose them publicly.
struct NsMethod;  // defined below; referenced by compile_ns_method_kwargs
// The per-method spec is the canonical signature row (canon_sigs.h);
// referenced by compile_single_positional_kwargs.
using NsParamMeta = CanonSig;

struct JitExtension {
#ifdef CULEBRA_JIT_ENABLED
  // Defined at the end of this header — the one member that emits IR.
  static void declare_runtime(JIT& jit);
#endif
  static bool is_builtin_var(const std::string& name);

  static void install() {
    // Omitted with no JIT: there is no module to declare on, the executor
    // calls the same helpers directly, and an omitted designated initializer
    // is value-initialized — which is the nullptr the hook documents.
    install_extension({
#ifdef CULEBRA_JIT_ENABLED
        .declare_runtime = &declare_runtime,
#endif
        .is_builtin_var = &is_builtin_var,
    });
  }
};

// Convenience wrapper for embedders. Call once before running a program.
inline void install_jit_stdlib() { JitExtension::install(); }

// --- Stdlib namespace as first-class JIT object ---
//
// `let m = IO; m.inspect(x)` needs IO to be a value, not just a
// compile-time syntactic pattern. Each stdlib namespace gets a
// lazy JitObject whose method slots are closures that trampoline
// into a single dispatcher table. Fast path (`IO.inspect(x)` as
// IDENTIFIER.DOT.ARGUMENTS) still goes through compile_ns_call
// in JitExtension and bypasses this entirely.
//
// To add a method: append one row to its namespace's `kNsRows_*` table
// below (a new namespace is a table, a group and an index entry).
//
// Each adapter is a thin wrapper that unmarshals positional args
// and calls the matching `culebra_runtime_*` helper. line/col are
// passed as 0 — slow path is rare enough that losing call-site
// location in helper errors is acceptable (the fast path keeps
// line/col via `compile_ns_call`).

namespace _ns_adapt {

[[noreturn]] inline void arity_error(const char* /*ns*/, const char* /*method*/,
                                       int expected, int64_t got,
                                       int64_t line = 0, int64_t col = 0,
                                       std::string_view kw_only = {}) {
  // Nameless count message (see ns_fn_arity_error_message): the interpreter
  // does not carry the qualified name on these FunctionValues, so dropping it
  // keeps `Math.abs(1, 2)` and `let f = Math.abs; f(1, 2)` byte-identical
  // across backends.
  culebra::throw_runtime_error_at(
      "ArityError", culebra::ns_fn_arity_error_message(expected, got, kw_only),
      line, col);
}

// PathLike coercion for a path-typed adapter argument: a String/StringView
// passes through, a `Path` object collapses to its inner string via __str__
// (culebra_runtime_value_to_display honors it). The
// "expected String|Path" wording matches the executor, which keeps FS.read(42)
// symmetric across backends. Returns a stable C string (heap-interned for the
// Path case).
inline const char* take_path(JitValue v) {
  if (v.tag == TAG_STRING) return reinterpret_cast<const char*>(v.data);
  if (v.tag == TAG_STRINGVIEW ||
      _culebra_value_matches_type(v.tag, v.data, "Path"))
    return culebra_runtime_value_to_display(v.tag, v.data);
  culebra::throw_runtime_error_at(
      "TypeError",
      culebra::type_mismatch_message("String|Path",
                                     culebra_runtime_type_of(v.tag)),
      0, 0);
}
// String-or-StringView view that *enforces* the type, raising the binder's
// canonical `parameter '<name>' expects String` (the position is 0/0 and gets
// backfilled to the call site by the ns trampoline). Slow-path codecs whose
// interp twins declare a `String`-typed param use this so a non-String is a
// type error on both backends rather than silently coercing to "".
inline std::string_view require_sv(JitValue v, const char* param,
                                   const char* type_name = "String") {
  if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW) {
    culebra::throw_runtime_error_at(
        "TypeError",
        culebra::param_type_error_message(param, type_name),
        0, 0);
  }
  return _culebra_str_view(v.tag, v.data);
}
// require_sv's bytes, owned and NUL-terminated, for a C API: a view's bytes
// run on into its source string.
inline std::string require_str(JitValue v, const char* param) {
  return std::string(require_sv(v, param));
}
// Long/Bool twins of require_sv: enforce the declared type for a slow-path
// adapter argument, raising the binder's `parameter '<name>' expects <T>` at
// 0/0 (backfilled to the call site by the ns trampoline). Used by adapters
// reached via the as-value / resolver path, which runs no compile-side type
// check — see _ns_json_stringify / _ns_json_parse.
inline int64_t require_long(JitValue v, const char* param) {
  if (v.tag != TAG_LONG) {
    culebra::throw_runtime_error_at(
        "TypeError",
        culebra::param_type_error_message(param, "Long"), 0, 0);
  }
  return v.data;
}
inline bool require_bool(JitValue v, const char* param) {
  if (v.tag != TAG_BOOL) {
    culebra::throw_runtime_error_at(
        "TypeError",
        culebra::param_type_error_message(param, "Bool"), 0, 0);
  }
  return v.data != 0;
}
inline JitObject* require_object(JitValue v, const char* param) {
  if (v.tag != TAG_OBJECT) {
    culebra::throw_runtime_error_at(
        "TypeError",
        culebra::param_type_error_message(param, "Object"), 0,
        0);
  }
  return reinterpret_cast<JitObject*>(v.data);
}
inline JitArray* require_array(JitValue v, const char* param) {
  if (v.tag != TAG_ARRAY) {
    culebra::throw_runtime_error_at(
        "TypeError", culebra::param_type_error_message(param, "Array"), 0, 0);
  }
  return reinterpret_cast<JitArray*>(v.data);
}
inline JitClosure* require_func(JitValue v, const char* param) {
  if (v.tag != TAG_FUNC) {
    culebra::throw_runtime_error_at(
        "TypeError",
        culebra::param_type_error_message(param, "Function"), 0, 0);
  }
  return reinterpret_cast<JitClosure*>(v.data);
}
inline JitArray* take_array(JitValue v) {
  return v.tag == TAG_ARRAY ? reinterpret_cast<JitArray*>(v.data) : nullptr;
}
inline JitTensor* take_tensor(JitValue v) {
  return v.tag == TAG_TENSOR ? reinterpret_cast<JitTensor*>(v.data) : nullptr;
}
inline JitObject* take_object(JitValue v) {
  return v.tag == TAG_OBJECT ? reinterpret_cast<JitObject*>(v.data) : nullptr;
}
inline int64_t take_long(JitValue v) { return v.data; }
inline double take_double(JitValue v) {
  if (v.tag == TAG_FLOAT) return _culebra_float_to_double(v.data);
  return static_cast<double>(v.data);
}
inline int64_t take_bool(JitValue v) { return v.data != 0 ? 1 : 0; }

inline JitValue v_nil()                  { return {TAG_NIL, 0}; }
inline JitValue v_long(int64_t x)        { return {TAG_LONG, x}; }
inline JitValue v_bool(int64_t x)        { return {TAG_BOOL, x != 0 ? 1 : 0}; }
inline JitValue v_float(double x)        {
  return {TAG_FLOAT, _culebra_double_to_bits(x)};
}
inline JitValue v_string(const char* s)  {
  return {TAG_STRING, reinterpret_cast<int64_t>(s)};
}
inline JitValue str(std::string_view s)  { return v_string(_culebra_heap_str(s)); }
inline JitValue v_array(JitArray* a)     {
  return {TAG_ARRAY, reinterpret_cast<int64_t>(a)};
}
// An Array of Strings from any sized range of them (a vector, a map's keys).
template <class R>
inline JitValue string_array(const R& list) {
  auto* arr = culebra_runtime_array_new_reserved(std::ranges::size(list));
  for (const auto& s : list) {
    auto v = str(s);
    culebra_runtime_array_push(arr, v.tag, v.data);
  }
  return v_array(arr);
}
inline JitValue v_object(JitObject* o)   {
  return {TAG_OBJECT, reinterpret_cast<int64_t>(o)};
}
inline JitValue v_tensor(JitTensor* t)   {
  return {TAG_TENSOR, reinterpret_cast<int64_t>(t)};
}
// One field of a data object an adapter builds (a result record).
inline void set_field(JitObject* o, JitKeyName name, JitValue v) {
  _jit_object_set_named(o, name, false, v.tag, v.data, 0, 0);
}

}  // namespace _ns_adapt

// --- Per-method adapters ---

// IO
inline JitValue _ns_io_inspect(JitValue* a, int64_t) {
  culebra_runtime_inspect(a[0].tag, a[0].data);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_io_print(JitValue* a, int64_t) {
  culebra_runtime_print(a[0].tag, a[0].data);
  return _ns_adapt::v_nil();
}
// `arg` defaults to "" (Python-style bare `println()` prints a blank line) —
// mirrors the interp's kw_default_empty_str() default on the same param.
inline JitValue _ns_io_println(JitValue* a, int64_t n) {
  JitValue arg = n > 0 ? a[0]
                       : _ns_adapt::v_string(_culebra_heap_str(std::string()));
  culebra_runtime_println(arg.tag, arg.data);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_io_input(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_input());
}
inline JitValue _ns_io_stdin(JitValue*, int64_t) {
  return _culebra_stdin_build_handle();
}
inline JitValue _ns_io_einspect(JitValue* a, int64_t) {
  culebra_runtime_einspect(a[0].tag, a[0].data);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_io_eprint(JitValue* a, int64_t) {
  culebra_runtime_eprint(a[0].tag, a[0].data);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_io_eprintln(JitValue* a, int64_t) {
  culebra_runtime_eprintln(a[0].tag, a[0].data);
  return _ns_adapt::v_nil();
}
// Per-stream terminal detection (POSIX isatty). Slow-path only (no fast-path
// branch / runtime helper / declare_runtime — like GC.stat): reached through
// the ns-method trampoline on both JIT and AOT. Matches the interp's
// IO.*_is_terminal returning a plain Bool.
inline JitValue _ns_io_stdin_is_terminal(JitValue*, int64_t) {
  return _ns_adapt::v_bool(isatty(STDIN_FILENO));
}
inline JitValue _ns_io_stdout_is_terminal(JitValue*, int64_t) {
  return _ns_adapt::v_bool(isatty(STDOUT_FILENO));
}
inline JitValue _ns_io_stderr_is_terminal(JitValue*, int64_t) {
  return _ns_adapt::v_bool(isatty(STDERR_FILENO));
}

// capture(f): run `f` with stdout redirected into a buffer and answer what it
// wrote. The redirect is RAII, so a throw from inside `f` restores the stream
// on its way out, and it nests — the test runner's own capture of a case is
// the outer one this restores to.
inline JitValue _ns_io_capture(JitValue* a, int64_t) {
  auto* f = _ns_adapt::require_func(a[0], "f");
  culebra::ProgramOutCapture cap;
  JitValue r = _culebra_invoke0(f);  // the value `f` answers with is not ours
  _culebra_value_release_impl(r.tag, r.data);
  return _ns_adapt::v_string(_culebra_heap_str(cap.take()));
}

// Bare global builtins (`inspect`/`print`/`println` reuse the IO adapters above)
// exposed as first-class values: `let f = type_of`, `[1,2,3].map(type_of)`.
// Each delegates to the very runtime helper the direct-call fast path
// (compile_global) emits, so the produced value is byte-identical. line/col
// are 0 — the value/HOF call site can't thread a position through the closure
// ABI, matching the ns-method adapters above.
inline JitValue _ns_global_type_of(JitValue* a, int64_t) {
  // The name in the vocabulary type annotations speak: `Point` sits beside
  // `Long` there (`fn (v: Point)` binds), so this answers with the class
  // that built the value rather than the tag it is stored under. A class
  // object is a `Class`, the way `Point.class` is `Class` in the languages
  // that model it. Everything with no class of its own — a plain Object
  // included — falls through to its tag name.
  if (a[0].tag == TAG_OBJECT) {
    auto* o = reinterpret_cast<JitObject*>(a[0].data);
    if (const char* name = _jit_meta_class_name(o))
      return _ns_adapt::v_string(name);
    if (o->is_class) return _ns_adapt::v_string(_intern_str("Class"));
  }
  return _ns_adapt::v_string(culebra_runtime_type_of(a[0].tag));
}
// `same(a, b)` — whether `a` and `b` are one value (docs/language.md §5).
// A value that can change (an Array, an Object, a class instance, a Set, a
// Function, a handle) is the same only as itself: the pointer decides, never
// `==` or `__eq__`. A value that cannot change has no identity to observe
// (a copy and the original are indistinguishable), so it is the same as an
// equal value of its own type, as JavaScript's Object.is has it: no Long is
// the same as a Float, NaN is the same as NaN and 0.0 is not -0.0; a String
// and a StringView with the same bytes are one String (§18.1); a Tuple is the
// same as a Tuple whose elements are the same, pair by pair, and an instance
// of a `@value` class (§21, which gives up identity and may be rebuilt from
// its fields at any point) one of the same class whose fields are the same.
inline bool _ns_same_value(JitValue a, JitValue b) {
  bool a_str = a.tag == TAG_STRING || a.tag == TAG_STRINGVIEW;
  bool b_str = b.tag == TAG_STRING || b.tag == TAG_STRINGVIEW;
  if (a_str || b_str)
    return a_str && b_str && (a.data == b.data ||
                              _culebra_str_view(a.tag, a.data) ==
                                  _culebra_str_view(b.tag, b.data));
  if (a.tag != b.tag) return false;
  if (a.data == b.data) return true;
  switch (a.tag) {
    case TAG_FLOAT:
      return std::isnan(std::bit_cast<double>(a.data)) &&
             std::isnan(std::bit_cast<double>(b.data));
    case TAG_TUPLE: {
      auto* x = reinterpret_cast<const JitArray*>(a.data);
      auto* y = reinterpret_cast<const JitArray*>(b.data);
      if (x->size != y->size) return false;
      culebra::ValueWalkFrame frame;  // a deep nest, bounded as `==` is
      for (size_t i = 0; i < x->size; i++)
        if (!_ns_same_value(x->items[i], y->items[i])) return false;
      return true;
    }
    case TAG_OBJECT: {
      auto* x = reinterpret_cast<JitObject*>(a.data);
      auto* y = reinterpret_cast<JitObject*>(b.data);
      // fields_closed: a @value instance, whose fields are its class's
      if (!x->fields_closed || !y->fields_closed || x->proto() != y->proto())
        return false;
      culebra::ValueWalkFrame frame;
      bool same = true;
      x->for_each([&](std::string_view name, const JitObjectEntry& e) {
        if (!same) return;
        auto idx = y->find_slot(name);
        same = idx != static_cast<size_t>(-1) &&
               _ns_same_value(e.value, y->slots[idx].value);
      });
      return same;
    }
    default:
      return false;  // the pointers differ, or the scalars do
  }
}
inline JitValue _ns_global_same(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(_ns_same_value(a[0], a[1]));
}

// `desc(x)` — `x`, ordered the other way round (docs/language.md §4), for
// one descending part of a sort key: culebra_runtime_make_desc.
inline JitValue _ns_global_desc(JitValue* a, int64_t) {
  culebra_runtime_value_retain(a[0].tag, a[0].data);  // the value holds it
  return _ns_adapt::v_object(culebra_runtime_make_desc(
      static_cast<int8_t>(a[0].tag), a[0].data));
}

// `class_of(v)` — the class object that built `v`, or nil. The class is
// where a decorator's additions and the statics live, so this is how an
// instance reaches them; `type_of` answers the name, and this answers the
// thing. Every instance already holds its class (JitObject::cls, +1 for its
// whole life), which is the same read a member's prologue makes to resolve
// its own class name — see culebra_runtime_class_self.
//
// A declared enum variant answers with its enum, which its meta names weakly
// (JitEnumRef) — nil once that enum is freed. Nil for everything with no class
// object of its own: a plain Object, and the values the runtime builds with a
// meta but no class behind it — `1..3`, and a variant rebuilt from bytes, or
// from a message that did not carry its enum, among them. So
// `class_of(v).name` is not a second spelling of `type_of(v)`: only the
// class-sugar half has both.
inline JitValue _ns_global_class_of(JitValue* a, int64_t) {
  if (a[0].tag == TAG_OBJECT) {
    if (auto* e = _jit_variant_enum(reinterpret_cast<JitObject*>(a[0].data))) {
      e->refcount++;
      return {TAG_OBJECT, reinterpret_cast<int64_t>(e)};
    }
  }
  auto v = culebra_runtime_class_self(a[0].tag, a[0].data);
  if (v.tag == TAG_NO_SELF) return {TAG_NIL, 0};
  return v;
}

inline JitValue _ns_global_to_long(JitValue* a, int64_t n) {
  // interp's builtin reads __LINE__/__COLUMN__ (its call-site channel) and
  // throws the bad-conversion error WITH that position — not positionless,
  // so the dispatch's boundary backfill must not claim it. Mirror the read.
  return culebra_runtime_to_long_any(a[0].tag, a[0].data,
                                     _jit_thread.call_line, _jit_thread.call_col,
                                     n > 1 ? a[1].data : 10);
}
inline JitValue _ns_global_to_float(JitValue* a, int64_t) {
  return culebra_runtime_to_float_any(a[0].tag, a[0].data,
                                      _jit_thread.call_line,
                                      _jit_thread.call_col);
}
inline JitValue _ns_global_to_string(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_value_to_display(a[0].tag, a[0].data));
}
inline JitValue _ns_global_hash(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_hash_any(a[0].tag, a[0].data, 0, 0));
}
template <JitIterFastFn... Steps>
inline bool _iter_steps_by(const JitIter* it) {
  return ((it->step == Steps) || ...);
}
// Whether a copy of `it`'s values is an iterator at the same place: its step
// keeps all it has in them and never writes into one, as `windows` does into
// its buffer.
inline bool _iter_is_its_values(const JitIter* it) {
  return _iter_steps_by<
             &_iter_from_array_fast_fn, &_math_range_fast_fn, &_grid_fast_fn,
             &_iter_str_scalars_fast_fn, &_iter_code_points_fast_fn,
             &_iter_code_point_indices_fast_fn, &_iter_bytes_fast_fn,
             &_iter_from_object_pairs_fast_fn,
             &_iter_from_object_values_fast_fn, &_jit_sv_iter_fast_fn>(it) ||
         _iter_steps_by<
             &_iter_guarded_step<&_iter_from_object_pairs_fast_fn>,
             &_iter_guarded_step<&_iter_from_object_values_fast_fn>,
             &_iter_guarded_step<&_iter_map_fast_fn>,
             &_iter_guarded_step<&_iter_filter_fast_fn>,
             &_iter_guarded_step<&_iter_take_fast_fn>,
             &_iter_guarded_step<&_iter_skip_fast_fn>,
             &_iter_guarded_step<&_iter_take_while_fast_fn>,
             &_iter_guarded_step<&_iter_skip_while_fast_fn>,
             &_iter_guarded_step<&_iter_enumerate_fast_fn>,
             &_iter_guarded_step<&_iter_chain_fast_fn>,
             &_iter_guarded_step<&_iter_zip_fast_fn>,
             &_iter_guarded_step<&_iter_step_by_fast_fn>,
             &_iter_guarded_step<&_iter_chunks_fast_fn>,
             &_iter_guarded_step<&_iter_chunk_by_fast_fn>,
             &_iter_guarded_step<&_iter_scan_fast_fn>,
             &_iter_guarded_step<&_iter_tap_fast_fn>>(it);
}
// Whether the iterator `v` can be forked (_iter_fork) from its `holders`: no
// one else holds it, who would go on with the one iterator, and the same is
// true of each it pulls from.
inline bool _iter_forks(JitValue v, int64_t holders) {
  auto* it = _jit_iter_of(v);
  if (!it || reinterpret_cast<JitObject*>(v.data)->refcount != holders ||
      !_iter_is_its_values(it))
    return false;
  for (size_t i = 0; i < it->n_ups; i++)
    if (!_iter_forks(it->up(i).iter, 1)) return false;
  return true;
}
// A frame of a fork (effects.cul's `_fork`). A `for` whose body performs keeps
// its iterator in an `_eff_it_*` slot (effects_transform.h), and each fork goes
// on with the loop by itself where that iterator can be forked.
inline JitValue _ns_global_eff_copy(JitValue* a, int64_t) {
  if (a[0].tag != TAG_OBJECT) return a[0];   // symmetric with interp's passthrough
  auto* frame =
      culebra_runtime_eff_copy(reinterpret_cast<JitObject*>(a[0].data));
  for (size_t i = 0; i < frame->slots.size(); i++) {
    JitValue& held = frame->slots[i].value;
    if (!_iter_forks(held, /*holders: this frame and its source*/ 2) ||
        !frame->prop_name(i).starts_with("_eff_it_"))
      continue;
    JitValue fork = _iter_fork(held);
    _jit_replace_value(held, static_cast<int8_t>(fork.tag), fork.data);
  }
  return _ns_adapt::v_object(frame);
}
inline JitValue _ns_global_eff_recapture(JitValue* a, int64_t) {
  culebra_runtime_eff_recapture(reinterpret_cast<JitArray*>(a[0].data),
                                reinterpret_cast<JitArray*>(a[1].data));
  return {TAG_NIL, 0};
}
inline JitValue _ns_global_eff_abort(JitValue* a, int64_t) {
  culebra_runtime_eff_abort(static_cast<int8_t>(a[0].tag), a[0].data);
  return {TAG_NIL, 0};  // unreachable: eff_abort always throws
}
// What the library's culebra-source modules raise an error with: the engine
// error of that kind, as a native raises one, where `throw {kind, message}`
// is a program's throw of an Object — reported as `uncaught: {...}`, with no
// position of its own, and a user throw at every boundary. Positioned at the
// call, which the library frame's exit moves to the user's call into it
// (vm.md §6.2); `__raise_at` names the user position itself (packed, as
// culebra::pack_pos packs one), for an error that exit cannot place: no
// library frame was entered from the code at fault.
[[noreturn]] inline void _ns_raise(JitValue* a, _JitPos at) {
  throw culebra::CulebraError(
      culebra_runtime_value_to_display(a[0].tag, a[0].data),
      culebra_runtime_value_to_display(a[1].tag, a[1].data), at.line, at.col);
}
inline JitValue _ns_global_raise(JitValue* a, int64_t) {
  _ns_raise(a, {_jit_thread.call_line, _jit_thread.call_col});
}
inline JitValue _ns_global_raise_at(JitValue* a, int64_t) {
  _ns_raise(a, _jit_unpack_pos(_ns_adapt::take_long(a[2])));
}
// The iterator a `for` head opens on `a[0]`, with its coercion and its checks
// (a value that cannot be walked, an `iter()` whose result is no iterator):
// what the generator and effect lowerings call where their loop holds an
// iterator across suspensions.
inline JitValue _ns_global_for_iter(JitValue* a, int64_t) {
  auto it = _iter_coerce_iterable(static_cast<int8_t>(a[0].tag), a[0].data, 0, 0);
  JitUnwindRelease guard{it};  // a broken iterator is released, as for_open does
  JitClosure* has_next = nullptr;
  JitClosure* next = nullptr;
  culebra_runtime_iter_protocol_open(static_cast<int8_t>(it.tag), it.data, 0, 0,
                                     &has_next, &next);
  JitHeldMethod::adopt(has_next);  // only the checks were wanted
  JitHeldMethod::adopt(next);
  return it;
}
inline JitValue _ns_global_eff_catch_abort(JitValue* a, int64_t) {
  auto* fn = reinterpret_cast<JitClosure*>(a[0].data);
  return {TAG_ARRAY,
          reinterpret_cast<int64_t>(culebra_runtime_eff_catch_abort(fn))};
}

// range/iota as first-class values, via the args-rest NsParamMeta (kRangeMeta
// / kIotaMeta): the resolver/trampoline hand a canonical slab whose first slot
// is the positional-args Array and (for range) whose second slot is `step`.
// The adapter validates the 1-2 arg count — same ArityError the direct-call
// fast path emits — and remaps 1 arg to {0, n} / 2 args to {start, end}. Args
// are strict-Long (never Float): same TypeError wording as the fast path's
// value_to_long, though the position falls back to 0:0 since the NsMethod
// adapter ABI carries no call-site line/col.
inline int64_t _range_arg_long(JitValue v) {
  if (v.tag != TAG_LONG) culebra_runtime_type_error_typed(0, 0, "Long", v.tag);
  return v.data;
}
// Resolve {start, end} from the collected positionals Array (1 arg → {0, n}).
inline void _range_bounds(JitValue argsArray, const char* name,
                          int64_t& start, int64_t& end) {
  auto* arr = reinterpret_cast<JitArray*>(argsArray.data);
  int64_t cnt = arr->size;
  if (cnt < 1 || cnt > 2)
    throw_runtime_error_at("ArityError",
        builtin_arity_error_message(name, 1, 2, cnt), 0, 0);
  start = cnt == 2 ? _range_arg_long(arr->items[0]) : 0;
  end = _range_arg_long(arr->items[cnt - 1]);
}
inline JitValue _ns_global_range(JitValue* a, int64_t) {
  int64_t start, end;
  _range_bounds(a[0], "range", start, end);
  int64_t step = _range_arg_long(a[1]);
  return _ns_adapt::v_object(culebra_runtime_math_range(start, end, step, 0, 0));
}
inline JitValue _ns_global_iota(JitValue* a, int64_t) {
  int64_t start, end;
  _range_bounds(a[0], "iota", start, end);
  return _ns_adapt::v_array(culebra_runtime_iota(start, end));
}
// repeat(n, value): materialize a new Array of `n` copies of `value`. Fixed
// arity 2 (unlike iota's variadic collect), so a[0]/a[1] are the raw args —
// but still just BORROWED (the generic ns-call slab drops every arg slot
// after the call returns, see compile_ns_call's emit_value_slab_call), so
// every copy needs its own retain; array_push absorbs the +1 it's given.
inline JitValue _ns_global_repeat(JitValue* a, int64_t) {
  int64_t n = _ns_adapt::take_long(a[0]);
  if (n < 0) {
    throw culebra::CulebraError("ValueError",
        "repeat() n must not be negative", 0, 0);
  }
  JitValue value = a[1];
  auto* r = _jit_array_new_reserved(n, "repeat() result");
  for (int64_t i = 0; i < n; i++) {
    culebra_runtime_value_retain(value.tag, value.data);
    culebra_runtime_array_push(r, value.tag, value.data);
  }
  return _ns_adapt::v_array(r);
}
// grid as a first-class value: the collected positional Array must hold
// exactly 2 (Range) args — culebra_runtime_grid_new does the Range/bounds
// validation, same as the direct-call fast path. Line/col fall back to
// 0:0 like range/iota (the NsMethod adapter ABI carries no call-site
// position either).
// `Range(start, end, inclusive = false, step = 1)` — the constructor for the
// value `a..b` builds. Either endpoint may be nil, the open-ended forms `a..`
// and `..b` spell; `step` must not be zero, the rule the literal enforces.
// This exists because the literal cannot say at runtime what it says in
// syntax: which end is open, and whether the range is inclusive. Without it
// the only way to build a range from computed parts was to hand-write the
// object, which is exactly what stopped being a range when identity replaced
// shape (_jit_is_range_shaped).
inline JitValue _ns_global_range_ctor(JitValue* a, int64_t) {
  auto* arr = reinterpret_cast<JitArray*>(a[0].data);
  int64_t cnt = arr->size;
  if (cnt < 2 || cnt > 4) {
    throw_runtime_error_at("ArityError",
        culebra::builtin_arity_error_message("Range", 2, 4, cnt), 0, 0);
  }
  auto endpoint = [&](int64_t i) {
    const auto& v = arr->items[i];
    if (v.tag != TAG_LONG && v.tag != TAG_FLOAT && v.tag != TAG_NIL) {
      throw_runtime_error_at("TypeError",
          culebra::type_mismatch_message("Long or Float",
                                         culebra_runtime_type_of(v.tag)),
          0, 0);
    }
    return v;
  };
  auto start = endpoint(0);
  auto end = endpoint(1);
  int8_t inclusive = 0;
  if (cnt > 2) {
    if (arr->items[2].tag != TAG_BOOL) {
      throw_runtime_error_at("TypeError",
          culebra::type_mismatch_message(
              "Bool", culebra_runtime_type_of(arr->items[2].tag)),
          0, 0);
    }
    inclusive = static_cast<int8_t>(arr->items[2].data != 0);
  }
  int64_t step = 1;
  if (cnt > 3) {
    if (arr->items[3].tag != TAG_LONG) {
      throw_runtime_error_at("TypeError",
          culebra::type_mismatch_message(
              "Long", culebra_runtime_type_of(arr->items[3].tag)),
          0, 0);
    }
    step = arr->items[3].data;
  }
  if (step == 0) {
    throw_runtime_error_at("ValueError", "range step must not be zero", 0, 0);
  }
  return _ns_adapt::v_object(culebra_runtime_make_range(
      static_cast<int8_t>(start.tag), start.data,
      static_cast<int8_t>(end.tag), end.data, inclusive, step));
}

inline JitValue _ns_global_grid(JitValue* a, int64_t) {
  auto* arr = reinterpret_cast<JitArray*>(a[0].data);
  int64_t cnt = arr->size;
  if (cnt != 2) {
    throw_runtime_error_at("ArityError",
        builtin_arity_error_message("grid", 2, 2, cnt), 0, 0);
  }
  auto x = arr->items[0];
  auto y = arr->items[1];
  return _ns_adapt::v_object(
      culebra_runtime_grid_new(x.tag, x.data, y.tag, y.data, 0, 0));
}
// --- Matchers ---------------------------------------------------------------
//
// The comparison matchers are native so a failure carries the position of the
// `assert_*` call. They read it from the call-site channel every bare builtin
// has (`_jit_thread.call_line/col`). Narrowing which `assert_true` in a file
// failed used to mean instrumenting the file and running it (see
// tools/checks/windows_known_failures.txt's history).
//
// Each one dispatches through the same operator helper the plain expression
// lowers to, so a user `__eq__` / `__lt__` / `cmp` is honored exactly as
// `a == b` honors it, and names operands through `to_string` so a user
// `__str__` shows through. `assert_throws` stays in the preamble: it calls
// the function it is given and reads `f.params`, and its message already
// names the expected and actual kind.
namespace _assert_adapt {

// How a failure message names an operand: to_string's display, which is what
// the preamble's `{a}` interpolation produced.
inline std::string disp(JitValue v) {
  return culebra_runtime_value_to_display(v.tag, v.data);
}

// The preamble's `if x` truthiness, which is strict: Bool / Long / Float only,
// so an empty String or Array is a TypeError rather than false.
inline bool truthy(JitValue v) {
  if (v.tag == TAG_BOOL || v.tag == TAG_LONG) return v.data != 0;
  if (v.tag == TAG_FLOAT) return _culebra_float_to_double(v.data) != 0.0;
  culebra::throw_type_mismatch("Bool, Long, or Float",
                               _culebra_tag_name(v.tag), _jit_thread.call_line,
                               _jit_thread.call_col);
}

// The optional trailing label, rendered as the rest of the "... failed:"
// line. A helper that asserts on behalf of its callers reports every failure
// at its own single line, so the label is the only thing telling those
// callers apart. Absent (nil) leaves the message exactly as it reads without
// one. A missing optional slot arrives as nil from the trampoline.
inline std::string label_of(JitValue* a, int64_t n, int64_t idx) {
  if (n <= idx || a[idx].tag == TAG_NIL) return {};
  return " " + disp(a[idx]);
}

[[noreturn]] inline void fail(std::string msg) {
  throw culebra::CulebraError("AssertionError", std::move(msg),
                              _jit_thread.call_line, _jit_thread.call_col);
}

// The shape both operands of a comparison matcher are reported in.
[[noreturn]] inline void fail_pair(const char* which, JitValue a, JitValue b,
                                   const std::string& label) {
  fail(culebra::format("{} failed:{}\n  left:  {}\n  right: {}", which, label,
                       disp(a), disp(b)));
}

inline bool equal(JitValue a, JitValue b) {
  return culebra_runtime_value_equal_borrow(a.tag, a.data, b.tag, b.data);
}

}  // namespace _assert_adapt

inline JitValue _ns_assert_true(JitValue* a, int64_t n) {
  if (!_assert_adapt::truthy(a[0]))
    _assert_adapt::fail(culebra::format("assert_true failed:{}\n  value: {}",
                                        _assert_adapt::label_of(a, n, 1),
                                        _assert_adapt::disp(a[0])));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_assert_false(JitValue* a, int64_t n) {
  if (_assert_adapt::truthy(a[0]))
    _assert_adapt::fail(culebra::format("assert_false failed:{}\n  value: {}",
                                        _assert_adapt::label_of(a, n, 1),
                                        _assert_adapt::disp(a[0])));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_assert_eq(JitValue* a, int64_t n) {
  if (!_assert_adapt::equal(a[0], a[1]))
    _assert_adapt::fail_pair("assert_eq", a[0], a[1],
                             _assert_adapt::label_of(a, n, 2));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_assert_ne(JitValue* a, int64_t n) {
  if (_assert_adapt::equal(a[0], a[1]))
    _assert_adapt::fail_pair("assert_ne", a[0], a[1],
                             _assert_adapt::label_of(a, n, 2));
  return _ns_adapt::v_nil();
}

// `<` / `<=` / `>` / `>=` through the operator helpers, which carry the call
// site so an incomparable pair throws where the matcher was written.
#define CUL_DEF_ORD_MATCHER(suffix, helper)                                  \
  inline JitValue _ns_assert_##suffix(JitValue* a, int64_t n) {              \
    if (!culebra_runtime_value_##helper##_borrow(                            \
            a[0].tag, a[0].data, a[1].tag, a[1].data, _jit_thread.call_line,   \
            _jit_thread.call_col))                                             \
      _assert_adapt::fail_pair("assert_" #suffix, a[0], a[1],                \
                               _assert_adapt::label_of(a, n, 2));            \
    return _ns_adapt::v_nil();                                               \
  }
CUL_DEF_ORD_MATCHER(lt, less)
CUL_DEF_ORD_MATCHER(le, leq)
CUL_DEF_ORD_MATCHER(gt, greater)
CUL_DEF_ORD_MATCHER(ge, geq)
#undef CUL_DEF_ORD_MATCHER

// Where and why assert_close failed: `at` is the index path into the Arrays
// (empty for scalars), `lines` the report under it.
struct _AssertCloseMiss {
  std::string at, lines;
};

// One pair: nothing when |a - b| <= tol. A Long pair subtracts as Long (the
// generic helper would make it a Float, printing `3.0` and losing exactness
// past 2^53); anything else takes the plain expression's subtraction, so a
// non-numeric operand raises the arithmetic type error. The difference is
// owned, since a Tensor or a user `__sub__` hands back a counted value. A NaN
// on either side fails.
inline std::optional<_AssertCloseMiss> _assert_close_pair(JitValue a,
                                                          JitValue b,
                                                          JitValue tol) {
  const int64_t line = _jit_thread.call_line, col = _jit_thread.call_col;
  JitOwnedVal diff =
      a.tag == TAG_LONG && b.tag == TAG_LONG
          ? JitOwnedVal{TAG_LONG, a.data - b.data}
          : JitOwnedVal{culebra_runtime_num_sub_borrow(a.tag, a.data, b.tag,
                                                       b.data, line, col)};
  if (diff.v.tag == TAG_LONG || diff.v.tag == TAG_FLOAT)
    diff.v = culebra_runtime_math_abs(diff.v.tag, diff.v.data, line, col);
  auto is_nan = [](JitValue v) {
    return v.tag == TAG_FLOAT &&
           _culebra_float_to_double(v.data) != _culebra_float_to_double(v.data);
  };
  JitValue d = diff.borrow();
  if (!is_nan(d) && !is_nan(tol) &&
      !culebra_runtime_value_greater_borrow(d.tag, d.data, tol.tag, tol.data,
                                            line, col))
    return std::nullopt;
  return _AssertCloseMiss{
      {},
      culebra::format("  a:    {}\n  b:    {}\n  diff: {} (> tol {})",
                      _assert_adapt::disp(a), _assert_adapt::disp(b),
                      _assert_adapt::disp(d), _assert_adapt::disp(tol))};
}

// Two Arrays, element by element and nested Arrays level by level. Walks as
// _culebra_items_equal does; each pair is held for its step because `-`,
// `>` and `to_string` may run user code that resizes either Array.
inline std::optional<_AssertCloseMiss> _assert_close_walk(JitValue a,
                                                          JitValue b,
                                                          JitValue tol) {
  if (a.tag != TAG_ARRAY || b.tag != TAG_ARRAY)
    return _assert_close_pair(a, b, tol);
  culebra::ValueWalkFrame depth;
  auto* xs = reinterpret_cast<JitArray*>(a.data);
  auto* ys = reinterpret_cast<JitArray*>(b.data);
  for (size_t i = 0; xs->size == ys->size && i < xs->size; i++) {
    JitOwnedVal x = _held_element(xs, i);
    JitOwnedVal y = _held_element(ys, i);
    if (auto miss = _assert_close_walk(x.borrow(), y.borrow(), tol)) {
      miss->at.insert(0, culebra::format("[{}]", i));
      return miss;
    }
  }
  if (xs->size != ys->size)
    return _AssertCloseMiss{
        {}, culebra::format("  size: {} vs {}", xs->size, ys->size)};
  return std::nullopt;
}

inline JitValue _ns_assert_close(JitValue* a, int64_t n) {
  auto miss = _assert_close_walk(a[0], a[1], a[2]);
  if (!miss) return _ns_adapt::v_nil();
  _assert_adapt::fail(culebra::format(
      "assert_close failed:{}{}\n{}", _assert_adapt::label_of(a, n, 3),
      miss->at.empty() ? std::string() : "\n  at:   " + miss->at,
      miss->lines));
}

// Whole-file read/write convenience on FS (open+read/write+close). Reuses
// the runtime file helpers; streaming lives on the File handle.
inline JitValue _ns_fs_read(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_read_file(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_write(JitValue* a, int64_t) {
  culebra_runtime_write_file(_ns_adapt::take_path(a[0]), a[1].tag, a[1].data,
                             0, 0);
  return _ns_adapt::v_nil();
}

// File.open(path, mode="r") -> handle. File.with(path, mode, fn) -> block value.
inline JitValue _ns_file_open(JitValue* a, int64_t n) {
  std::string path = _ns_adapt::take_path(a[0]);
  std::string mode = (n >= 2 && (a[1].tag == TAG_STRING ||
                                 a[1].tag == TAG_STRINGVIEW))
      ? std::string(_culebra_str_view(a[1].tag, a[1].data)) : "r";
  int64_t id = culebra::_file_open(path, mode, 0, 0);
  return _culebra_file_build_handle(id);
}
inline JitValue _ns_file_with(JitValue* a, int64_t n) {
  std::string path = _ns_adapt::take_path(a[0]);
  // params: path, mode="r", fn. With 2 positional args, slot 1 is fn.
  std::string mode = "r";
  JitValue fnv;
  if (n >= 3) {
    if (a[1].tag == TAG_STRING || a[1].tag == TAG_STRINGVIEW)
      mode = std::string(_culebra_str_view(a[1].tag, a[1].data));
    fnv = a[2];
  } else {
    fnv = a[1];
  }
  int64_t id = culebra::_file_open(path, mode, 0, 0);
  JitValue handle = _culebra_file_build_handle(id);
  auto* fn = reinterpret_cast<JitClosure*>(fnv.data);
  culebra_runtime_value_retain(handle.tag, handle.data);  // for the call arg
  JitValue result;
  try {
    result = _culebra_invoke1(fn, handle);
  } catch (...) {
    culebra::_file_close(id);
    culebra_runtime_value_release(handle.tag, handle.data);
    throw;
  }
  culebra::_file_close(id);
  culebra_runtime_value_release(handle.tag, handle.data);
  return result;
}

#if defined(CULEBRA_SQLITE_ENABLED)
// SQLite.open(path) -> Database handle. SQLite.version() -> library version.
inline JitValue _ns_sqlite_open(JitValue* a, int64_t) {
  std::string path = _ns_adapt::require_str(a[0], "path");
  std::string err;
  int64_t id = culebra::sqlite::open_db(path, &err);
  if (id < 0) _jit_sqlite_throw(err, 0, 0);
  return _culebra_sqlite_build_db_handle(id);
}
inline JitValue _ns_sqlite_version(JitValue*, int64_t) {
  return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(
                          std::string(culebra::sqlite::libversion())))};
}
#endif  // CULEBRA_SQLITE_ENABLED

#if defined(CULEBRA_LLAMA_ENABLED)
// ===========================================================================
// Llama — a language model run in this process: the model handle over the
// value-neutral core (llama.h). This layer marshals values and nothing else;
// every refusal the core makes comes back as a LlamaError, but a call refused
// for want of a slot (Result::busy), which is a ValueError; a Ctrl+C is the
// interrupt, never an error of this namespace.
// ===========================================================================

[[noreturn]] inline void _jit_llama_throw(const std::string& msg, int64_t line,
                                          int64_t col) {
  throw culebra::CulebraError("LlamaError", msg, line, col);
}

[[noreturn]] inline void _jit_llama_bad_value(const std::string& msg, int64_t line,
                                              int64_t col) {
  throw culebra::CulebraError("ValueError", culebra::format("Llama: {}", msg),
                              line, col);
}

inline void _jit_llama_model_fill(JitObject* h);
inline constexpr JitIdHandleSpec kLlamaModelHandle{"LlamaModel", _jit_llama_model_fill};

inline int64_t _jit_llama_model_id(JitValue self) {
  return _jit_id_of(self, kLlamaModelHandle);
}

// The options of one generate/chat call and the state of its stream. A throw
// from the callback is kept in `eptr` and stops the generation; it is thrown
// again as it is once the call has returned (the way Http's sinks do).
struct JitLlamaCall {
  culebra::llama::GenerateOptions opts;
  JitClosure* on_text = nullptr;
  std::exception_ptr eptr;
};

// The seven optional arguments that follow the prompt or the messages, from
// slot `first`: max_tokens, stop, temperature, seed, grammar, cache, on_text.
// nil, or left out, is the default.
inline void _jit_llama_options(int64_t n, JitValue* args, size_t first,
                               JitLlamaCall& c) {
  auto present = [&](size_t k) {
    return _jit_file_arg_present(n, args, first + k) &&
           args[first + k].tag != TAG_NIL;
  };
  if (present(0)) {
    if (args[first].tag != TAG_LONG) _jit_file_param_type_error("max_tokens", "Long", first);
    if (args[first].data < 1)
      _jit_llama_bad_value("max_tokens must be at least 1", _jit_thread.call_line,
                           _jit_thread.call_col);
    c.opts.max_tokens = static_cast<int>(args[first].data);
  }
  if (present(1)) {
    if (args[first + 1].tag != TAG_ARRAY)
      _jit_file_param_type_error("stop", "Array", first + 1);
    auto* arr = reinterpret_cast<JitArray*>(args[first + 1].data);
    for (size_t i = 0; i < arr->size; i++) {
      JitValue v = arr->items[i];
      if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW)
        _jit_file_param_type_error("stop", "Array<String>", first + 1);
      c.opts.stop.emplace_back(_culebra_str_view(v.tag, v.data));
    }
  }
  if (present(2)) {
    JitValue v = args[first + 2];
    if (v.tag != TAG_LONG && v.tag != TAG_FLOAT)
      _jit_file_param_type_error("temperature", "Float", first + 2);
    double t = _ns_adapt::take_double(v);
    if (t < 0)
      _jit_llama_bad_value("temperature must not be negative", _jit_thread.call_line,
                           _jit_thread.call_col);
    c.opts.temperature = static_cast<float>(t);
  }
  if (present(3)) {
    if (args[first + 3].tag != TAG_LONG) _jit_file_param_type_error("seed", "Long", first + 3);
    if (args[first + 3].data < 0 || args[first + 3].data > 0xFFFFFFFFLL)
      _jit_llama_bad_value("seed must fit in 32 bits", _jit_thread.call_line,
                           _jit_thread.call_col);
    c.opts.seed = static_cast<uint32_t>(args[first + 3].data);
  }
  if (present(4)) {
    if (args[first + 4].tag != TAG_STRING && args[first + 4].tag != TAG_STRINGVIEW)
      _jit_file_param_type_error("grammar", "String", first + 4);
    c.opts.grammar = std::string(_culebra_str_view(args[first + 4].tag, args[first + 4].data));
  }
  if (present(5)) {
    if (args[first + 5].tag != TAG_BOOL) _jit_file_param_type_error("cache", "Bool", first + 5);
    c.opts.cache = args[first + 5].data != 0;
  }
  if (present(6)) {
    if (args[first + 6].tag != TAG_FUNC)
      _jit_file_param_type_error("on_text", "Function", first + 6);
    c.on_text = reinterpret_cast<JitClosure*>(args[first + 6].data);
  }
}

inline const char* _jit_llama_finish_name(culebra::llama::Finish f) {
  switch (f) {
    case culebra::llama::Finish::End: return "end";
    case culebra::llama::Finish::Length: return "length";
    case culebra::llama::Finish::Stop: return "stop";
    case culebra::llama::Finish::Aborted: return "aborted";
  }
  return "end";
}

inline JitValue _jit_llama_result_value(const culebra::llama::Result& r) {
  auto* o = culebra_runtime_object_new();
  _ns_adapt::set_field(o, "text", _ns_adapt::str(r.text));
  _ns_adapt::set_field(o, "finish", _ns_adapt::str(_jit_llama_finish_name(r.finish)));
  _ns_adapt::set_field(o, "prompt_tokens", _ns_adapt::v_long(r.prompt_tokens));
  _ns_adapt::set_field(o, "completion_tokens", _ns_adapt::v_long(r.completion_tokens));
  return _ns_adapt::v_object(o);
}

// messages: [{role: "user", content: "..."}, ...]
inline std::vector<culebra::llama::Message> _jit_llama_messages(JitValue v,
                                                                size_t slot) {
  if (v.tag != TAG_ARRAY) _jit_file_param_type_error("messages", "Array", slot);
  auto* arr = reinterpret_cast<JitArray*>(v.data);
  std::vector<culebra::llama::Message> out;
  out.reserve(arr->size);
  auto field = [&](JitObject* o, JitKeyName key, size_t i) -> std::string {
    JitValue f = _jit_slot_or_nil(o, key);
    if (f.tag != TAG_STRING && f.tag != TAG_STRINGVIEW) {
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("messages[{}].{} expects String", i,
                          key.view()),
          _jit_arg_pos(static_cast<int>(slot)).line, _jit_arg_pos(static_cast<int>(slot)).col);
    }
    return std::string(_culebra_str_view(f.tag, f.data));
  };
  for (size_t i = 0; i < arr->size; i++) {
    JitValue m = arr->items[i];
    if (m.tag != TAG_OBJECT) {
      throw culebra::CulebraError(
          "TypeError", culebra::format("messages[{}] expects Object", i),
          _jit_arg_pos(static_cast<int>(slot)).line, _jit_arg_pos(static_cast<int>(slot)).col);
    }
    auto* o = reinterpret_cast<JitObject*>(m.data);
    culebra::llama::Message msg{field(o, "role", i), field(o, "content", i)};
    if (msg.role != "system" && msg.role != "user" && msg.role != "assistant") {
      _jit_llama_bad_value(
          culebra::format("messages[{}].role must be system, user or assistant", i),
          _jit_arg_pos(static_cast<int>(slot)).line, _jit_arg_pos(static_cast<int>(slot)).col);
    }
    out.push_back(std::move(msg));
  }
  return out;
}

// What a call to the core does once its options are read: stream into the
// callback, stop on Ctrl+C, then raise whatever ended it, in that order: a
// callback's own throw, the interrupt, the core's refusal.
template <class Run>
inline JitValue _jit_llama_run(JitLlamaCall& c, Run run) {
  culebra::llama::Result result;
  std::string err;
  auto on_piece = [&c](std::string_view piece) -> bool {
    if (culebra::interrupt_pending()) return false;
    if (!c.on_text) return true;
    try {
      JitOwnedVal result(_culebra_invoke1(c.on_text, _ns_adapt::str(piece)));
      return true;
    } catch (...) {
      // thrown value: kept, and thrown again as it is once the call returns.
      c.eptr = std::current_exception();
      return false;
    }
  };
  bool ok = run(on_piece, &result, &err);
  if (c.eptr) std::rethrow_exception(c.eptr);
  culebra::throw_if_interrupted();
  if (!ok && result.busy) _jit_llama_bad_value(err, _jit_thread.call_line, _jit_thread.call_col);
  if (!ok) _jit_llama_throw(err, _jit_thread.call_line, _jit_thread.call_col);
  return _jit_llama_result_value(result);
}

inline void _jit_llama_model_generate(JitValue* __ret, JitClosure*, int8_t self_tag,
                                      int64_t self_data, int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  std::string prompt(_jit_handle_req_string(n, args, 0, "prompt"));
  JitLlamaCall c;
  _jit_llama_options(n, args, 1, c);
  int64_t id = _jit_llama_model_id(self);
  *__ret = _jit_llama_run(c, [&](const culebra::llama::OnPiece& on_piece,
                                 culebra::llama::Result* r, std::string* err) {
    return culebra::llama::generate(id, prompt, c.opts, on_piece, r, err);
  });
}

inline void _jit_llama_model_chat(JitValue* __ret, JitClosure*, int8_t self_tag,
                                  int64_t self_data, int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("messages");
  auto messages = _jit_llama_messages(args[0], 0);
  JitLlamaCall c;
  _jit_llama_options(n, args, 1, c);
  int64_t id = _jit_llama_model_id(self);
  *__ret = _jit_llama_run(c, [&](const culebra::llama::OnPiece& on_piece,
                                 culebra::llama::Result* r, std::string* err) {
    return culebra::llama::chat(id, messages, c.opts, on_piece, r, err);
  });
}

inline void _jit_llama_model_format_chat(JitValue* __ret, JitClosure*, int8_t self_tag,
                                         int64_t self_data, int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("messages");
  auto messages = _jit_llama_messages(args[0], 0);
  std::string out, err;
  if (!culebra::llama::format_chat(_jit_llama_model_id(self), messages, &out, &err))
    _jit_llama_throw(err, _jit_thread.call_line, _jit_thread.call_col);
  *__ret = _ns_adapt::str(out);
}

inline void _jit_llama_model_count_tokens(JitValue* __ret, JitClosure*, int8_t self_tag,
                                          int64_t self_data, int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  std::string text(_jit_handle_req_string(n, args, 0, "text"));
  int64_t count = 0;
  std::string err;
  if (!culebra::llama::count_tokens(_jit_llama_model_id(self), text, &count, &err))
    _jit_llama_throw(err, _jit_thread.call_line, _jit_thread.call_col);
  *__ret = _ns_adapt::v_long(count);
}

inline void _jit_llama_model_n_ctx(JitValue* __ret, JitClosure*, int8_t self_tag,
                                   int64_t self_data, int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  *__ret = _ns_adapt::v_long(culebra::llama::n_ctx(_jit_llama_model_id(self)));
}

// {backend, name, reason}: reason is nil exactly when the model is on a GPU.
inline void _jit_llama_model_device(JitValue* __ret, JitClosure*, int8_t self_tag,
                                    int64_t self_data, int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::llama::Device d;
  std::string err;
  if (!culebra::llama::device(_jit_llama_model_id(self), &d, &err))
    _jit_llama_throw(err, _jit_thread.call_line, _jit_thread.call_col);
  auto* o = culebra_runtime_object_new();
  _ns_adapt::set_field(o, "backend", _ns_adapt::str(d.backend));
  _ns_adapt::set_field(o, "name", _ns_adapt::str(d.name));
  _ns_adapt::set_field(o, "reason",
                       d.reason.empty() ? _ns_adapt::v_nil() : _ns_adapt::str(d.reason));
  *__ret = _ns_adapt::v_object(o);
}

inline void _jit_llama_model_close(JitValue* __ret, JitClosure*, int8_t self_tag,
                                   int64_t self_data, int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  if (!culebra::llama::close(_jit_llama_model_id(self))) {
    _jit_llama_bad_value("cannot close a model while one of its calls is running",
                         _jit_thread.call_line, _jit_thread.call_col);
  }
  *__ret = {TAG_NIL, 0};
}

inline void _jit_llama_model_fill(JitObject* h) {
  static const JitParamMeta* generate_meta = _jit_make_handle_meta(
      {"prompt", "max_tokens", "stop", "temperature", "seed", "grammar", "cache",
       "on_text"},
      {false, true, true, true, true, true, true, true});
  static const JitParamMeta* chat_meta = _jit_make_handle_meta(
      {"messages", "max_tokens", "stop", "temperature", "seed", "grammar", "cache",
       "on_text"},
      {false, true, true, true, true, true, true, true});
  static const JitParamMeta* messages_meta = _jit_make_handle_meta({"messages"}, {false});
  static const JitParamMeta* text_meta = _jit_make_handle_meta({"text"}, {false});
  _jit_handle_bind_method(h, "generate", _jit_native<_jit_llama_model_generate>, 1,
                          generate_meta);
  _jit_handle_bind_method(h, "chat", _jit_native<_jit_llama_model_chat>, 1, chat_meta);
  _jit_handle_bind_method(h, "format_chat", _jit_native<_jit_llama_model_format_chat>, 1,
                          messages_meta);
  _jit_handle_bind_method(h, "count_tokens", _jit_native<_jit_llama_model_count_tokens>, 1,
                          text_meta);
  _jit_handle_bind_method(h, "n_ctx", _jit_native<_jit_llama_model_n_ctx>, 0);
  _jit_handle_bind_method(h, "device", _jit_native<_jit_llama_model_device>, 0);
  _jit_handle_bind_method(h, "close", _jit_native<_jit_llama_model_close>, 0);
  _jit_handle_bind_method(h, culebra::kDropHook, _jit_native<_jit_llama_model_close>, 0);
}

inline JitValue _culebra_llama_build_model_handle(int64_t id) {
  return _jit_make_id_handle(kLlamaModelHandle, id);
}

// Llama.load(path, n_ctx=2048, gpu=true, n_batch=0, n_slots=1) -> model handle.
// A slot left out, or nil, is the default.
inline JitValue _ns_llama_load(JitValue* a, int64_t n) {
  std::string path = _ns_adapt::require_str(a[0], "path");
  auto slot = [&](int64_t i) { return i < n ? a[i] : JitValue{TAG_NIL, 0}; };
  auto bounded = [&](int64_t i, const char* name, int64_t dflt, int64_t lo, int64_t hi) {
    JitValue v = slot(i);
    int64_t x = v.tag == TAG_NIL ? dflt : _ns_adapt::require_long(v, name);
    if (x < lo || x > hi) {
      _jit_llama_bad_value(culebra::format("{} must be between {} and {}", name, lo, hi),
                           0, 0);
    }
    return static_cast<int>(x);
  };
  culebra::llama::LoadOptions o;
  o.n_ctx = bounded(1, "n_ctx", 2048, 1, 1 << 24);
  JitValue gpu = slot(2);
  o.gpu = gpu.tag == TAG_NIL ? true : _ns_adapt::require_bool(gpu, "gpu");
  o.n_batch = bounded(3, "n_batch", 0, 0, 1 << 20);
  o.n_slots = bounded(4, "n_slots", 1, 1, 64);
  std::string err;
  culebra::io_record(culebra::IoKind::Read, path);
  int64_t id = culebra::llama::load(path, o, &err);
  if (id < 0) _jit_llama_throw(err, 0, 0);
  return _culebra_llama_build_model_handle(id);
}
#endif  // CULEBRA_LLAMA_ENABLED

// Math: each closure adapter is the direct-call dispatch (Op::NsCall's
// culebra_runtime_ns_call) without a position of its own.
#define CUL_NS_MATH(name, id)                                           \
  inline JitValue _ns_math_##name(JitValue* a, int64_t n) {             \
    return culebra_runtime_ns_call(static_cast<int32_t>(NsFn::id), a, n, \
                                   0, 0);                               \
  }
CUL_NS_MATH(abs, MathAbs)
CUL_NS_MATH(min, MathMin)
CUL_NS_MATH(max, MathMax)
CUL_NS_MATH(pow, MathPow)
CUL_NS_MATH(sign, MathSign)
CUL_NS_MATH(clamp, MathClamp)
CUL_NS_MATH(wrap, MathWrap)
CUL_NS_MATH(log, MathLog)
CUL_NS_MATH(log2, MathLog2)
CUL_NS_MATH(exp, MathExp)
CUL_NS_MATH(sqrt, MathSqrt)
CUL_NS_MATH(f32, MathF32)
CUL_NS_MATH(sin, MathSin)
CUL_NS_MATH(cos, MathCos)
CUL_NS_MATH(tan, MathTan)
CUL_NS_MATH(asin, MathAsin)
CUL_NS_MATH(acos, MathAcos)
CUL_NS_MATH(atan, MathAtan)
CUL_NS_MATH(atan2, MathAtan2)
CUL_NS_MATH(floor, MathFloor)
CUL_NS_MATH(ceil, MathCeil)
CUL_NS_MATH(round, MathRound)
#undef CUL_NS_MATH

// _Time / _Term / _Canvas — the three ABI primitive namespaces the user-facing
// `Time` / `Term` / `Canvas` modules are written against. compile_ns_call
// peepholes each method into a direct runtime call, which serves the syntactic
// `_Canvas.rect(...)` form; these adapters serve every other way the method can
// be reached — read as a value, called from the bytecode VM, handed to a
// higher-order function — so the namespace object resolves like any other.
// The declared types come from the canonical interp params (NsParamMeta), so
// each adapter only unwraps what its runtime twin takes.

// A geometry argument as a pixel index: `Long|Float`, where a Float rounds
// through canvas.h's shared rule (the peephole's value_to_canvas_coord).
inline int64_t _ns_coord(JitValue v) {
  return v.tag == TAG_LONG
             ? v.data
             : culebra_runtime_canvas_coord(_ns_adapt::take_double(v));
}

inline JitValue _ns_time_now_nanos(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_time_now_nanos());
}
inline JitValue _ns_time_monotonic(JitValue*, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_time_monotonic());
}
inline JitValue _ns_time_sleep(JitValue* a, int64_t) {
  culebra_runtime_time_sleep(_ns_adapt::take_double(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_time_from_iso_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_time_from_iso_nanos(
          _ns_adapt::require_str(a[0], "s").c_str(), 0, 0));
}
inline JitValue _ns_time_parse_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_time_parse_nanos(
      _ns_adapt::require_str(a[0], "s").c_str(),
      _ns_adapt::require_str(a[1], "fmt").c_str(), 0, 0));
}
inline JitValue _ns_time_iso_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_time_iso_nanos(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_bool(a[1])));
}
inline JitValue _ns_time_format_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_time_format_nanos(
      _ns_adapt::take_long(a[0]), _ns_adapt::require_str(a[1], "fmt").c_str(),
      _ns_adapt::take_bool(a[2])));
}
inline JitValue _ns_time_parts_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_object(culebra_runtime_time_parts_nanos(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_bool(a[1])));
}
inline JitValue _ns_time_from_parts_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_time_from_parts_nanos(
      _ns_adapt::take_object(a[0]), _ns_adapt::take_bool(a[1])));
}
inline JitValue _ns_time_weekday_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_time_weekday_nanos(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_bool(a[1])));
}
inline JitValue _ns_time_add_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_time_add_nanos(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]),
      _ns_adapt::take_long(a[2]), _ns_adapt::take_long(a[3]),
      _ns_adapt::take_long(a[4]), _ns_adapt::take_long(a[5]),
      _ns_adapt::take_long(a[6]), _ns_adapt::take_bool(a[7])));
}
inline JitValue _ns_time_start_of_nanos(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_time_start_of_nanos(
      _ns_adapt::take_long(a[0]), _ns_adapt::require_str(a[1], "unit").c_str(),
      _ns_adapt::take_bool(a[2]), 0, 0));
}

inline JitValue _ns_term_cols(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_term_cols());
}
inline JitValue _ns_term_rows(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_term_rows());
}
inline JitValue _ns_term_raw_on(JitValue*, int64_t) {
  culebra_runtime_term_raw_on();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_term_raw_off(JitValue*, int64_t) {
  culebra_runtime_term_raw_off();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_term_flush(JitValue*, int64_t) {
  culebra_runtime_term_flush();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_term_color_level(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_term_color_level());
}
inline JitValue _ns_term_width(JitValue* a, int64_t) {
  // StringLike: a StringView reaches the C ABI through the shared view.
  return _ns_adapt::v_long(culebra_runtime_term_width(
      std::string(_culebra_str_view(a[0].tag, a[0].data)).c_str()));
}
inline JitValue _ns_term_resized(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_term_resized());
}
inline JitValue _ns_term_read_key(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_term_read_key(_ns_adapt::take_double(a[0])));
}
inline JitValue _ns_term_attach_tty(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_term_attach_tty());
}

inline JitValue _ns_canvas_init(JitValue* a, int64_t) {
  culebra_runtime_canvas_init(_ns_adapt::take_long(a[0]),
                              _ns_adapt::take_long(a[1]), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_clear(JitValue* a, int64_t) {
  culebra_runtime_canvas_clear(_ns_adapt::take_long(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_set_pixel(JitValue* a, int64_t) {
  culebra_runtime_canvas_set_pixel(_ns_coord(a[0]), _ns_coord(a[1]),
                                   _ns_adapt::take_long(a[2]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_get_pixel(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_get_pixel(_ns_coord(a[0]), _ns_coord(a[1])));
}
inline JitValue _ns_canvas_rect(JitValue* a, int64_t) {
  culebra_runtime_canvas_rect(_ns_coord(a[0]), _ns_coord(a[1]),
                              _ns_coord(a[2]), _ns_coord(a[3]),
                              _ns_adapt::take_long(a[4]),
                              _ns_adapt::take_long(a[5]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_line(JitValue* a, int64_t) {
  culebra_runtime_canvas_line(_ns_coord(a[0]), _ns_coord(a[1]),
                              _ns_coord(a[2]), _ns_coord(a[3]),
                              _ns_adapt::take_long(a[4]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_ellipse(JitValue* a, int64_t) {
  culebra_runtime_canvas_ellipse(_ns_coord(a[0]), _ns_coord(a[1]),
                                 _ns_coord(a[2]), _ns_coord(a[3]),
                                 _ns_adapt::take_long(a[4]),
                                 _ns_adapt::take_long(a[5]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_triangle(JitValue* a, int64_t) {
  culebra_runtime_canvas_triangle(
      _ns_coord(a[0]), _ns_coord(a[1]), _ns_coord(a[2]), _ns_coord(a[3]),
      _ns_coord(a[4]), _ns_coord(a[5]), _ns_adapt::take_long(a[6]),
      _ns_adapt::take_long(a[7]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_polygon(JitValue* a, int64_t) {
  culebra_runtime_canvas_polygon(_ns_adapt::take_array(a[0]),
                                 _ns_adapt::take_long(a[1]),
                                 _ns_adapt::take_long(a[2]), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_font_load(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_font_load(_ns_adapt::take_array(a[0])));
}
inline JitValue _ns_canvas_glyph(JitValue* a, int64_t) {
  culebra_runtime_canvas_glyph(_ns_adapt::take_long(a[0]),
                               _ns_adapt::take_long(a[1]), _ns_coord(a[2]),
                               _ns_coord(a[3]), _ns_adapt::take_long(a[4]),
                               _ns_adapt::take_long(a[5]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_ttf_load(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_ttf_load(
      static_cast<uint8_t>(a[0].tag), a[0].data, 0, 0));
}
inline JitValue _ns_canvas_ttf_free(JitValue* a, int64_t) {
  culebra_runtime_canvas_ttf_free(_ns_adapt::take_long(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_ttf_glyph(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_ttf_glyph(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]), _ns_coord(a[2]),
      _ns_coord(a[3]), _ns_adapt::take_long(a[4]),
      _ns_adapt::take_long(a[5])));
}
inline JitValue _ns_canvas_ttf_glyph_screen(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_ttf_glyph_screen(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]), _ns_coord(a[2]),
      _ns_coord(a[3]), _ns_adapt::take_long(a[4]),
      _ns_adapt::take_long(a[5])));
}
inline JitValue _ns_canvas_ttf_advance(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_ttf_advance(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]),
      _ns_adapt::take_long(a[2])));
}
inline JitValue _ns_canvas_ttf_ascent(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_ttf_ascent(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_screen_width(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_screen_width());
}
inline JitValue _ns_canvas_screen_height(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_screen_height());
}
inline JitValue _ns_canvas_get_screen_pixel(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_get_screen_pixel(_ns_coord(a[0]), _ns_coord(a[1])));
}
inline JitValue _ns_canvas_screen_scale(JitValue*, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_canvas_screen_scale());
}
inline JitValue _ns_canvas_sprite_load(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_sprite_load(
      _ns_adapt::take_array(a[0]), _ns_adapt::take_long(a[1]),
      _ns_adapt::take_long(a[2])));
}
inline JitValue _ns_canvas_sprite_from_png(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_sprite_from_png(
      static_cast<uint8_t>(a[0].tag), a[0].data, 0, 0));
}
inline JitValue _ns_canvas_sprite_to_png(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_canvas_sprite_to_png(_ns_adapt::take_long(a[0]), 0, 0));
}
inline JitValue _ns_canvas_sprite_width(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_sprite_width(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_sprite_height(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_sprite_height(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_sprite_blank(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_sprite_blank(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]),
      _ns_adapt::take_long(a[2])));
}
inline JitValue _ns_canvas_sprite_free(JitValue* a, int64_t) {
  culebra_runtime_canvas_sprite_free(_ns_adapt::take_long(a[0]), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_target(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_target(_ns_adapt::take_long(a[0]), 0, 0));
}
inline JitValue _ns_canvas_blit(JitValue* a, int64_t) {
  culebra_runtime_canvas_blit(_ns_adapt::take_long(a[0]), _ns_coord(a[1]),
                              _ns_coord(a[2]), _ns_coord(a[3]),
                              _ns_coord(a[4]), _ns_coord(a[5]),
                              _ns_coord(a[6]), _ns_adapt::take_long(a[7]), 0,
                              0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_blit_scaled(JitValue* a, int64_t) {
  culebra_runtime_canvas_blit_scaled(
      _ns_adapt::take_long(a[0]), _ns_coord(a[1]), _ns_coord(a[2]),
      _ns_coord(a[3]), _ns_coord(a[4]), _ns_coord(a[5]), _ns_coord(a[6]),
      _ns_coord(a[7]), _ns_coord(a[8]), _ns_adapt::take_long(a[9]),
      _ns_adapt::take_long(a[10]), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_present(JitValue*, int64_t) {
  culebra_runtime_canvas_present(0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_buttons(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_buttons());
}
inline JitValue _ns_canvas_mouse_x(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_mouse_x());
}
inline JitValue _ns_canvas_mouse_y(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_mouse_y());
}
inline JitValue _ns_canvas_mouse_buttons(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_mouse_buttons());
}
inline JitValue _ns_canvas_key(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(
      culebra_runtime_canvas_key(static_cast<uint8_t>(a[0].tag), a[0].data));
}
inline JitValue _ns_canvas_key_pop(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_canvas_key_pop());
}
inline JitValue _ns_canvas_char_pop(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_canvas_char_pop());
}
inline JitValue _ns_canvas_closing(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_closing());
}
inline JitValue _ns_canvas_windowed(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_windowed());
}
inline JitValue _ns_canvas_toggle_fullscreen(JitValue*, int64_t) {
  culebra_runtime_canvas_toggle_fullscreen();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_is_fullscreen(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_is_fullscreen());
}
inline JitValue _ns_canvas_show_cursor(JitValue*, int64_t) {
  culebra_runtime_canvas_show_cursor();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_hide_cursor(JitValue*, int64_t) {
  culebra_runtime_canvas_hide_cursor();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_cursor_hidden(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_cursor_hidden());
}
inline JitValue _ns_canvas_clipboard_get(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_canvas_clipboard_get());
}
inline JitValue _ns_canvas_clipboard_set(JitValue* a, int64_t) {
  culebra_runtime_canvas_clipboard_set(static_cast<uint8_t>(a[0].tag), a[0].data);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_set_resizable(JitValue* a, int64_t) {
  culebra_runtime_canvas_set_resizable(_ns_adapt::take_bool(a[0]) != 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_window_resized(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_window_resized());
}
inline JitValue _ns_canvas_dt(JitValue*, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_canvas_dt());
}
inline JitValue _ns_canvas_set_target_fps(JitValue* a, int64_t) {
  culebra_runtime_canvas_set_target_fps(_ns_adapt::take_long(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_fps(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_fps());
}
inline JitValue _ns_canvas_mouse_wheel(JitValue*, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_canvas_mouse_wheel());
}
inline JitValue _ns_canvas_pad_available(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(
      culebra_runtime_canvas_pad_available(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_pad_axis(JitValue* a, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_canvas_pad_axis(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_pad_button(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_pad_button(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_pad_pressed(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_pad_pressed(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_pad_name(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_canvas_pad_name(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_pad_rumble(JitValue* a, int64_t) {
  culebra_runtime_canvas_pad_rumble(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_double(a[1]),
      _ns_adapt::take_double(a[2]), _ns_adapt::take_double(a[3]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_pad_mappings(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_pad_mappings(
      static_cast<uint8_t>(a[0].tag), a[0].data));
}
inline JitValue _ns_canvas_joy_count(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_joy_count());
}
inline JitValue _ns_canvas_joy_name(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_canvas_joy_name(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_joy_guid(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_canvas_joy_guid(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_joy_axes(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_joy_axes(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_joy_buttons(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_joy_buttons(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_joy_hats(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      culebra_runtime_canvas_joy_hats(_ns_adapt::take_long(a[0])));
}
inline JitValue _ns_canvas_joy_axis(JitValue* a, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_canvas_joy_axis(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_joy_button(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_joy_button(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_joy_hat(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_joy_hat(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1])));
}
inline JitValue _ns_canvas_quit(JitValue*, int64_t) {
  culebra_runtime_canvas_quit();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_canvas_can_quit(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_canvas_can_quit());
}
inline JitValue _ns_canvas_title(JitValue* a, int64_t) {
  culebra_runtime_canvas_title(static_cast<uint8_t>(a[0].tag), a[0].data);
  return _ns_adapt::v_nil();
}
// --- Audio: the natives behind src/preambles/audio.cul ----------------------
// Most handle methods are one of four shapes, so those are one template each,
// and so is a question about the machine (_ns_audio_query).
// The bytes-taking constructors sniff the format here, before any backend, so
// a bad file is the same ValueError on every one (stdlib/audio.h).
template <void (*F)(int64_t)>
inline JitValue _ns_audio_on(JitValue* a, int64_t) {
  F(_ns_adapt::take_long(a[0]));
  return _ns_adapt::v_nil();
}
template <bool (*F)(int64_t)>
inline JitValue _ns_audio_ask(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(F(_ns_adapt::take_long(a[0])));
}
template <void (*F)(int64_t, double)>
inline JitValue _ns_audio_set(JitValue* a, int64_t) {
  F(_ns_adapt::take_long(a[0]), _ns_adapt::take_double(a[1]));
  return _ns_adapt::v_nil();
}
template <int64_t (*F)(int64_t)>
inline JitValue _ns_audio_count(JitValue* a, int64_t) {
  return _ns_adapt::v_long(F(_ns_adapt::take_long(a[0])));
}
template <bool (*F)()>
inline JitValue _ns_audio_query(JitValue*, int64_t) {
  return _ns_adapt::v_bool(F());
}
// The output's period: asked for before the device opens (false once it
// has), and the one it runs at in seconds, nil when it is not open.
inline JitValue _ns_audio_latency_ask(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra::_audio_detail::latency_ask(_ns_adapt::take_double(a[0])));
}
inline JitValue _ns_audio_latency(JitValue*, int64_t) {
  double s = culebra::_audio_detail::latency();
  return std::isnan(s) ? _ns_adapt::v_nil() : _ns_adapt::v_float(s);
}
inline JitValue _ns_audio_tone(JitValue* a, int64_t) {
  culebra::_audio_detail::tone(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]),
      _ns_adapt::take_long(a[2]), _ns_adapt::take_long(a[3]),
      _ns_adapt::take_long(a[4]), _ns_adapt::take_long(a[5]),
      _ns_adapt::take_long(a[6]), _ns_adapt::take_long(a[7]),
      _ns_adapt::take_long(a[8]), _ns_adapt::take_long(a[9]));
  return _ns_adapt::v_nil();
}
struct _AudioBytes {
  const uint8_t* p;
  int64_t n;
  const char* fmt;
};
inline _AudioBytes _ns_audio_bytes(JitValue v,
                                   const char* (*sniff)(const uint8_t*, size_t),
                                   const char* error) {
  auto sv = _ns_adapt::require_sv(v, "data");
  auto p = reinterpret_cast<const uint8_t*>(sv.data());
  const char* fmt = sniff(p, sv.size());
  if (fmt == nullptr) culebra::throw_runtime_error_at("ValueError", error, 0, 0);
  return {p, static_cast<int64_t>(sv.size()), fmt};
}
// How loud a Sound is, kept by its handle where it can be known.
inline void _ns_audio_keep_loudness(int64_t id, const double* xs, size_t n, double rate) {
  double l = culebra::_audio_detail::loudness(xs, n, rate);
  if (!std::isnan(l)) culebra::_audio_detail::sound_loudness_table()[id] = l;
}
inline JitValue _ns_audio_sound_load(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  auto b = _ns_audio_bytes(a[0], ad::sound_format, ad::kSoundFormatError);
  int64_t id = ad::alloc_id();
  ad::sound_load(id, b.p, b.n, b.fmt);
  // A WAV's samples are read here, for every backend; compressed audio is
  // decoded only as it plays (the browser's decoder answers later), so its
  // loudness is not known.
  std::vector<double> xs;
  double rate = 0;
  if (std::string_view(b.fmt) == ".wav" && ad::wav_samples(b.p, static_cast<size_t>(b.n), xs, rate))
    _ns_audio_keep_loudness(id, xs.data(), xs.size(), rate);
  return _ns_adapt::v_long(id);
}
inline JitValue _ns_audio_sound_free(JitValue* a, int64_t) {
  int64_t id = _ns_adapt::take_long(a[0]);
  culebra::_audio_detail::sound_loudness_table().erase(id);
  culebra::_audio_detail::sound_free(id);
  return _ns_adapt::v_nil();
}
// A Sound's loudness in LUFS, nil where it is silence or not known.
inline JitValue _ns_audio_sound_loudness(JitValue* a, int64_t) {
  auto& table = culebra::_audio_detail::sound_loudness_table();
  auto it = table.find(_ns_adapt::take_long(a[0]));
  return it == table.end() ? _ns_adapt::v_nil() : _ns_adapt::v_float(it->second);
}
inline JitValue _ns_audio_music_load(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  auto b = _ns_audio_bytes(a[0], ad::music_format, ad::kMusicFormatError);
  int64_t id = ad::alloc_id();
  ad::music_load(id, b.p, b.n, b.fmt, _ns_adapt::take_bool(a[1]) != 0);
  return _ns_adapt::v_long(id);
}
inline JitValue _ns_audio_pcm_new(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t id = ad::alloc_id();
  ad::pcm_new(id, _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]),
                 _ns_adapt::take_long(a[2]));
  return _ns_adapt::v_long(id);
}
// An Array of numbers, with polygon's Long|Float contract, checked whole
// before any is taken: a skipped element would shift every one after it.
inline void _ns_audio_numbers(JitValue v, std::vector<double>& out,
                              const char* error) {
  out.clear();
  auto* xs = _ns_adapt::take_array(v);
  if (xs) out.reserve(xs->size);
  for (size_t i = 0; xs && i < xs->size; i++) {
    const auto& e = xs->items[i];
    if (e.tag != TAG_LONG && e.tag != TAG_FLOAT)
      culebra::throw_runtime_error_at("TypeError", error, 0, 0);
    out.push_back(_culebra_coerce_num(e.tag, e.data));
  }
}
// An Audio argument outside what it may be.
[[noreturn]] inline void _ns_audio_fail(const char* message) {
  culebra::throw_runtime_error_at("ValueError", message, 0, 0);
}
// The checks a part's arguments share wherever the part is made (an array
// function or a graph), `who` starting the message.
// The kind `name` names among `names`, or a ValueError, from `who`, that
// lists them: "<who>: <what> is "a", "b" or "c", not <name>".
template <class K, size_t N>
K _ns_audio_named(std::string_view name, const std::pair<std::string_view, K> (&names)[N], const char* who,
                  const char* what) {
  for (auto [n, k] : names)
    if (name == n) return k;
  std::string list;
  for (size_t i = 0; i < N; i++)
    list += culebra::format("{}\"{}\"", i == 0 ? "" : i + 1 == N ? " or " : ", ", names[i].first);
  auto message = culebra::format("{}: {} is {}, not {}", who, what, list, name);
  _ns_audio_fail(message.c_str());
}
inline culebra::_audio_detail::FilterKind _ns_audio_filter_kind(std::string_view name, const char* who) {
  namespace ad = culebra::_audio_detail;
  static constexpr std::pair<std::string_view, ad::FilterKind> kFilters[] = {
      {"low", ad::FilterKind::Low}, {"high", ad::FilterKind::High}, {"band", ad::FilterKind::Band}};
  return _ns_audio_named(name, kFilters, who, "a filter");
}
// `count` modes, three numbers each: a freq above 0 and below half the
// rate, and a width above 0.
inline void _ns_audio_check_modes(const double* modes, size_t count, double rate, const char* who) {
  for (size_t k = 0; k < count; k++) {
    if (!(modes[3 * k] > 0 && modes[3 * k] < rate / 2)) {
      auto message = culebra::format("{}: a mode's freq is above 0 and below half the rate", who);
      _ns_audio_fail(message.c_str());
    }
    if (!(modes[3 * k + 1] > 0)) {
      auto message = culebra::format("{}: a mode's width is above 0", who);
      _ns_audio_fail(message.c_str());
    }
  }
}
// A noise's seed, a whole number from 0 below 2^31; `what` names it.
inline int64_t _ns_audio_seed(double x, const char* what) {
  if (!(x >= 0 && x < 2147483648.0 && x == std::floor(x))) {
    auto message = culebra::format("{} is a whole number from 0 below 2^31", what);
    _ns_audio_fail(message.c_str());
  }
  return static_cast<int64_t>(x);
}
// A Sound from samples goes to every backend as the WAV bytes of a file; no
// samples is a silent handle, with nothing for a decoder to refuse. The
// samples are numbers (one channel) or an Array of each channel's numbers
// (one or two, of one length, as Audio.decode gives them). Answers [handle,
// the WAV's bytes]: the Sound keeps the bytes as its data(). How loud it is
// is measured on its channels' mean, as a WAV file's is.
inline JitValue _ns_audio_sound_samples(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<std::vector<double>> channels(1);
  auto* given = _ns_adapt::take_array(a[0]);
  if (given && given->size > 0 && given->items[0].tag == TAG_ARRAY) {
    if (given->size > 2) _ns_audio_fail("Audio.Sound: a sound is one channel or two");
    channels.resize(given->size);
    for (size_t c = 0; c < given->size; c++) {
      const auto& e = given->items[c];
      if (e.tag != TAG_ARRAY) culebra::throw_runtime_error_at("TypeError", ad::kSamplesError, 0, 0);
      _ns_audio_numbers(e, channels[c], ad::kSamplesError);
    }
    if (channels.size() == 2 && channels[0].size() != channels[1].size())
      _ns_audio_fail("Audio.Sound: the channels are one length");
  } else {
    _ns_audio_numbers(a[0], channels[0], ad::kSamplesError);
  }
  int64_t rate = _ns_adapt::take_long(a[1]);
  // The WAV holds its bytes a second in 32 bits.
  if (channels.size() == 1 && !(rate >= 1 && rate <= INT32_MAX))
    _ns_audio_fail("Audio.Sound: the rate is from 1 below 2^31");
  if (channels.size() == 2 && !(rate >= 1 && rate < (int64_t{1} << 30)))
    _ns_audio_fail("Audio.Sound: the rate is from 1 below 2^30 for two channels");
  const size_t frames = channels[0].size();
  culebra::narrow_or_too_large(44 + 2 * static_cast<int64_t>(channels.size() * frames), "Audio.Sound: the sound",
                               0, 0);
  std::vector<const double*> from;
  for (auto& c : channels) from.push_back(c.data());
  int64_t id = ad::alloc_id();
  auto wav = ad::wav16(from, frames, static_cast<uint32_t>(rate));
  if (frames > 0) {
    ad::sound_load(id, wav.data(), static_cast<int64_t>(wav.size()), ".wav");
    const double* heard = channels[0].data();
    std::vector<double> mean;
    if (channels.size() == 2) {
      mean.resize(frames);
      for (size_t i = 0; i < frames; i++) mean[i] = (channels[0][i] + channels[1][i]) / 2;
      heard = mean.data();
    }
    _ns_audio_keep_loudness(id, heard, frames, static_cast<double>(rate));
  }
  auto* r = culebra_runtime_array_new_reserved(2);
  culebra_runtime_array_push(r, TAG_LONG, id);
  auto bytes = _ns_adapt::str(std::string_view(reinterpret_cast<const char*>(wav.data()), wav.size()));
  culebra_runtime_array_push(r, bytes.tag, bytes.data);
  return _ns_adapt::v_array(r);
}
// How loud a tone of `freq` Hz is at vol 100 on a pulse at a half's duty, in
// LUFS: what a Kauai song makes an external sound at vol 100 as loud as.
inline JitValue _ns_audio_tone_loudness(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  double freq = _ns_adapt::take_double(a[0]);
  if (!(freq > 0 && freq < ad::kMixerRate / 2)) _ns_audio_fail("Audio: a tone's freq is above 0 and below half the rate");
  double l = ad::tone_loudness(freq);
  return std::isnan(l) ? _ns_adapt::v_nil() : _ns_adapt::v_float(l);
}
// How loud samples a program made are by `measure`, in LUFS (nil for
// silence).
inline JitValue _ns_audio_lufs(JitValue* a, double (*measure)(const double*, size_t, double)) {
  std::vector<double> xs;
  _ns_audio_numbers(a[0], xs, culebra::_audio_detail::kSamplesError);
  double rate = _ns_adapt::take_double(a[1]);
  if (!(rate >= 1 && rate <= INT32_MAX)) _ns_audio_fail("Audio: the rate is from 1 below 2^31");
  double l = measure(xs.data(), xs.size(), rate);
  return std::isnan(l) ? _ns_adapt::v_nil() : _ns_adapt::v_float(l);
}
// At their loudest: what a Sound made from them keeps.
inline JitValue _ns_audio_loudness(JitValue* a, int64_t) {
  return _ns_audio_lufs(a, culebra::_audio_detail::loudness);
}
inline JitValue _ns_audio_integrated_loudness(JitValue* a, int64_t) {
  return _ns_audio_lufs(a, culebra::_audio_detail::integrated_loudness);
}
inline JitValue _ns_audio_pcm_push(JitValue* a, int64_t) {
  thread_local std::vector<double> scratch;  // a block a frame: no allocation
  _ns_audio_numbers(a[1], scratch, culebra::_audio_detail::kSamplesError);
  return _ns_adapt::v_long(culebra::_audio_detail::pcm_push(
      _ns_adapt::take_long(a[0]), scratch.data(),
      static_cast<int64_t>(scratch.size())));
}
inline JitValue _ns_audio_pcm_latency(JitValue* a, int64_t) {
  return _ns_adapt::v_float(
      culebra::_audio_detail::pcm_latency(_ns_adapt::take_long(a[0])));
}
// Checked here, before any backend, by the rules a PCM's arguments follow.
inline JitValue _ns_audio_capture_new(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int rate = culebra::rt::pcm_count(_ns_adapt::take_long(a[0]),
                                    "Audio.Capture: rate");
  int channels = culebra::rt::pcm_channels(_ns_adapt::take_long(a[1]));
  int64_t id = ad::alloc_id();
  ad::capture_new(id, rate, channels);
  return _ns_adapt::v_long(id);
}
// `n` numbers from `p`, every `stride`-th, as an Array of Floats.
template <class T>
inline JitArray* _ns_audio_floats(const T* p, size_t n, const char* what, size_t stride = 1) {
  auto* r = _jit_array_new_reserved(static_cast<int64_t>(n), what);
  for (size_t i = 0; i < n; i++)
    culebra_runtime_array_push(r, TAG_FLOAT, _culebra_double_to_bits(static_cast<double>(p[i * stride])));
  return r;
}
// MIDI: the inputs (or outputs) as [id, name, id, name, ...]; an input or
// an output opened under a handle of its own, -1 when there is no such port;
// what came since the last read (culebra::_audio_detail::midi_read); and
// bytes sent, answering what is wrong with them ("" when they were sent).
inline JitValue _ns_audio_midi_ports(JitValue* a, int64_t) {
  return _ns_adapt::string_array(culebra::_audio_detail::midi_ports(_ns_adapt::take_bool(a[0])));
}
inline JitValue _ns_audio_midi_open(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t id = ad::alloc_id();
  return _ns_adapt::v_long(ad::midi_open(id, _ns_adapt::require_str(a[0], "port"), _ns_adapt::take_bool(a[1])) ? id : -1);
}
inline JitValue _ns_audio_midi_out_open(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t id = ad::alloc_id();
  return _ns_adapt::v_long(ad::midi_out_open(id, _ns_adapt::require_str(a[0], "port")) ? id : -1);
}
inline JitValue _ns_audio_midi_send(JitValue* a, int64_t) {
  auto* given = _ns_adapt::take_array(a[1]);
  std::vector<uint8_t> bytes;
  if (given) bytes.reserve(given->size);
  for (size_t i = 0; given && i < given->size; i++) {
    const auto& e = given->items[i];
    if (e.tag != TAG_LONG || e.data < 0 || e.data > 255)
      culebra::throw_runtime_error_at("TypeError", "MIDI.Output.send: bytes are Longs from 0 to 255", 0, 0);
    bytes.push_back(static_cast<uint8_t>(e.data));
  }
  return _ns_adapt::str(culebra::_audio_detail::midi_send(_ns_adapt::take_long(a[0]), bytes));
}
inline JitValue _ns_audio_midi_read(JitValue* a, int64_t) {
  thread_local std::vector<double> scratch;
  scratch.clear();
  culebra::_audio_detail::midi_read(_ns_adapt::take_long(a[0]), scratch);
  return _ns_adapt::v_array(_ns_audio_floats(scratch.data(), scratch.size(), "MIDI.Input.read() result"));
}
inline JitValue _ns_audio_midi_wait(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra::_audio_detail::midi_wait(_ns_adapt::take_long(a[0]), _ns_adapt::take_double(a[1])));
}
inline JitValue _ns_audio_midi_control(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra::_audio_detail::midi_control(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]), _ns_adapt::take_long(a[2])));
}
inline JitValue _ns_audio_capture_read(JitValue* a, int64_t) {
  thread_local std::vector<float> scratch;  // a block a frame: no allocation
  scratch.clear();
  culebra::_audio_detail::capture_read(_ns_adapt::take_long(a[0]),
                                       _ns_adapt::take_long(a[1]), scratch);
  return _ns_adapt::v_array(_ns_audio_floats(scratch.data(), scratch.size(), "Audio.Capture.read() result"));
}
// A samples Array as Floats.
inline JitValue _ns_audio_samples(const std::vector<double>& xs,
                                  const char* what) {
  return _ns_adapt::v_array(_ns_audio_floats(xs.data(), xs.size(), what));
}
// Samples as an Array of Floats, or with `right` [left, right].
template <class T>
inline JitValue _ns_audio_sides(const std::vector<T>& left, const std::vector<T>* right, const char* what) {
  if (!right) return _ns_adapt::v_array(_ns_audio_floats(left.data(), left.size(), what));
  auto* r = _jit_array_new_reserved(2, what);
  for (auto* x : {&left, right})
    culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(_ns_audio_floats(x->data(), x->size(), what)));
  return _ns_adapt::v_array(r);
}
// A recording's bytes as [rate, channel 0's samples, channel 1's, ...].
inline JitValue _ns_audio_decode(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  auto b = _ns_audio_bytes(a[0], ad::sound_format, ad::kSoundFormatError);
  ad::Recording rec;
  switch (ad::decode(b.p, b.n, b.fmt, rec)) {
    case ad::DecodeResult::Unavailable: _ns_audio_fail("Audio.decode: not available in this build");
    case ad::DecodeResult::Undecodable: _ns_audio_fail(ad::kSoundFormatError);
    case ad::DecodeResult::Decoded: break;
  }
  const auto channels = static_cast<size_t>(rec.channels);
  const size_t frames = channels == 0 ? 0 : rec.frames.size() / channels;
  auto* r = _jit_array_new_reserved(static_cast<int64_t>(channels + 1), "Audio.decode() result");
  culebra_runtime_array_push(r, TAG_LONG, rec.rate);
  for (size_t c = 0; c < channels; c++) {
    auto* xs = _ns_audio_floats(rec.frames.data() + c, frames, "Audio.decode() result", channels);
    culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(xs));
  }
  return _ns_adapt::v_array(r);
}
// The checks Audio.spectrum, Audio.stft and Audio.istft share: `size` a power
// of 2 from 2 to 2^24 and `hop` 1 or more.
inline void _ns_audio_frame_args(int64_t size, int64_t hop, const char* who) {
  if (!(size >= 2 && size <= (1 << 24) && std::has_single_bit(static_cast<uint64_t>(size)))) {
    auto message = culebra::format("{}: the size is a power of 2 from 2 to 2^24", who);
    _ns_audio_fail(message.c_str());
  }
  if (!(hop >= 1)) {
    auto message = culebra::format("{}: the hop is 1 or more", who);
    _ns_audio_fail(message.c_str());
  }
}
inline JitValue _ns_audio_spectrum(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> xs;
  _ns_audio_numbers(a[0], xs, ad::kSamplesError);
  int64_t size = _ns_adapt::take_long(a[1]);
  int64_t hop = _ns_adapt::take_long(a[2]);
  _ns_audio_frame_args(size, hop, "Audio.spectrum");
  ad::Spectrum spectrum(static_cast<size_t>(size));
  std::vector<double> row(spectrum.bins());
  const size_t frames = ad::Spectrum::frames(xs.size(), static_cast<size_t>(hop));
  auto* r = _jit_array_new_reserved(static_cast<int64_t>(frames), "Audio.spectrum() result");
  for (size_t f = 0; f < frames; f++) {
    spectrum.frame(xs.data(), xs.size(), f * static_cast<size_t>(hop), row.data());
    auto* mags = _ns_audio_floats(row.data(), row.size(), "Audio.spectrum() result");
    culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(mags));
  }
  return _ns_adapt::v_array(r);
}
// [re, im], each frame's bins (as Audio.spectrum frames them) a row.
inline JitValue _ns_audio_stft(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> xs;
  _ns_audio_numbers(a[0], xs, ad::kSamplesError);
  int64_t size = _ns_adapt::take_long(a[1]);
  int64_t hop = _ns_adapt::take_long(a[2]);
  _ns_audio_frame_args(size, hop, "Audio.stft");
  ad::Spectrum spectrum(static_cast<size_t>(size));
  std::vector<double> re(spectrum.bins()), im(spectrum.bins());
  const size_t frames = ad::Spectrum::frames(xs.size(), static_cast<size_t>(hop));
  auto* res = _jit_array_new_reserved(static_cast<int64_t>(frames), "Audio.stft() result");
  auto* ims = _jit_array_new_reserved(static_cast<int64_t>(frames), "Audio.stft() result");
  for (size_t f = 0; f < frames; f++) {
    spectrum.complex_frame(xs.data(), xs.size(), f * static_cast<size_t>(hop), re.data(), im.data());
    culebra_runtime_array_push(res, TAG_ARRAY,
                               reinterpret_cast<int64_t>(_ns_audio_floats(re.data(), re.size(), "Audio.stft() result")));
    culebra_runtime_array_push(ims, TAG_ARRAY,
                               reinterpret_cast<int64_t>(_ns_audio_floats(im.data(), im.size(), "Audio.stft() result")));
  }
  auto* r = _jit_array_new_reserved(2, "Audio.stft() result");
  culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(res));
  culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(ims));
  return _ns_adapt::v_array(r);
}
// The samples frames of bins `re` and `im` (as Audio.stft answers them)
// stand for.
inline JitValue _ns_audio_istft(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t size = _ns_adapt::take_long(a[2]);
  int64_t hop = _ns_adapt::take_long(a[3]);
  _ns_audio_frame_args(size, hop, "Audio.istft");
  const size_t bins = static_cast<size_t>(size) / 2 + 1;
  // Each frame a row of `bins` numbers, the rows read whole into `flat`.
  auto rows = [&](JitValue v, const char* param, std::vector<double>& flat) {
    auto* xs = _ns_adapt::take_array(v);
    auto error = culebra::format("parameter '{}' expects an Array of Arrays of Long|Float", param);
    std::vector<double> row;
    flat.clear();
    for (size_t t = 0; xs && t < xs->size; t++) {
      if (xs->items[t].tag != TAG_ARRAY) culebra::throw_runtime_error_at("TypeError", error.c_str(), 0, 0);
      _ns_audio_numbers(xs->items[t], row, error.c_str());
      if (row.size() != bins) {
        auto message = culebra::format("Audio.istft: a frame holds size / 2 + 1 ({}) bins, not {}", bins, row.size());
        _ns_audio_fail(message.c_str());
      }
      flat.insert(flat.end(), row.begin(), row.end());
    }
    return xs ? xs->size : 0;
  };
  std::vector<double> re, im;
  const size_t frames = rows(a[0], "re", re);
  if (rows(a[1], "im", im) != frames) _ns_audio_fail("Audio.istft: re and im hold as many frames");
  std::vector<double> out;
  culebra::alloc_or_too_large("Audio.istft: the samples", 0, 0, [&] {
    out = ad::inverse_spectrum(re, im, frames, static_cast<size_t>(size), static_cast<size_t>(hop));
  });
  return _ns_adapt::v_array(_ns_audio_floats(out.data(), out.size(), "Audio.istft() result"));
}
inline JitValue _ns_audio_resample(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> xs, out;
  _ns_audio_numbers(a[0], xs, ad::kSamplesError);
  double from = _ns_adapt::take_double(a[1]);
  double to = _ns_adapt::take_double(a[2]);
  if (!(from >= 1 && from <= INT32_MAX && to >= 1 && to <= INT32_MAX))
    _ns_audio_fail("Audio.resample: a rate is from 1 below 2^31");
  culebra::alloc_or_too_large("Audio.resample: the samples", 0, 0,
                              [&] { ad::resample(xs.data(), xs.size(), from, to, out); });
  return _ns_audio_samples(out, "Audio.resample() result");
}
// [the pitch every 10 ms (nil where none), the clarity of each].
inline JitValue _ns_audio_pitch(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> xs;
  _ns_audio_numbers(a[0], xs, ad::kSamplesError);
  double low = _ns_adapt::take_double(a[1]);
  double high = _ns_adapt::take_double(a[2]);
  double rate = _ns_adapt::take_double(a[3]);
  if (!(rate >= 1 && rate <= INT32_MAX)) _ns_audio_fail("Audio.pitch: the rate is from 1 below 2^31");
  if (!(low >= 20 && low < high && high < rate / 2))
    _ns_audio_fail("Audio.pitch: low is 20 Hz or more, below high, and high below half the rate");
  ad::PitchTrack track;
  culebra::alloc_or_too_large("Audio.pitch: the samples", 0, 0,
                              [&] { track = ad::pitch_track(xs.data(), xs.size(), rate, low, high); });
  auto* hz = _jit_array_new_reserved(static_cast<int64_t>(track.hz.size()), "Audio.pitch() result");
  for (double v : track.hz) {
    if (std::isnan(v))
      culebra_runtime_array_push(hz, TAG_NIL, 0);
    else
      culebra_runtime_array_push(hz, TAG_FLOAT, _culebra_double_to_bits(v));
  }
  auto* clarity = _ns_audio_floats(track.clarity.data(), track.clarity.size(), "Audio.pitch() result");
  auto* r = _jit_array_new_reserved(2, "Audio.pitch() result");
  culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(hz));
  culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(clarity));
  return _ns_adapt::v_array(r);
}
// [each frame's harmonics (nil where it has no pitch), the rest].
inline JitValue _ns_audio_harmonics(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> xs;
  _ns_audio_numbers(a[0], xs, ad::kSamplesError);
  auto* given = _ns_adapt::take_array(a[1]);
  int64_t count = _ns_adapt::take_long(a[2]);
  double rate = _ns_adapt::take_double(a[3]);
  if (!(rate >= 1 && rate <= INT32_MAX)) _ns_audio_fail("Audio.harmonics: the rate is from 1 below 2^31");
  if (!(count >= 1 && count <= (1 << 16))) _ns_audio_fail("Audio.harmonics: the count is from 1 to 2^16");
  std::vector<double> f0;
  if (given) f0.reserve(given->size);
  for (size_t i = 0; given && i < given->size; i++) {
    const auto& e = given->items[i];
    if (e.tag == TAG_NIL) {
      f0.push_back(std::nan(""));
      continue;
    }
    if (e.tag != TAG_LONG && e.tag != TAG_FLOAT)
      culebra::throw_runtime_error_at("TypeError", ad::kF0Error, 0, 0);
    const double f = _culebra_coerce_num(e.tag, e.data);
    if (!(f >= 20 && f < rate / 2)) _ns_audio_fail("Audio.harmonics: a pitch is nil or from 20 Hz below half the rate");
    f0.push_back(f);
  }
  ad::HarmonicsTrack track;
  culebra::alloc_or_too_large("Audio.harmonics: the samples", 0, 0, [&] {
    track = ad::harmonics_track(xs.data(), xs.size(), f0, static_cast<size_t>(count), rate);
  });
  auto* rows = _jit_array_new_reserved(static_cast<int64_t>(f0.size()), "Audio.harmonics() result");
  for (size_t t = 0; t < f0.size(); t++) {
    if (std::isnan(f0[t])) {
      culebra_runtime_array_push(rows, TAG_NIL, 0);
      continue;
    }
    auto* row = _ns_audio_floats(track.amps.data() + t * static_cast<size_t>(count), static_cast<size_t>(count),
                                 "Audio.harmonics() result");
    culebra_runtime_array_push(rows, TAG_ARRAY, reinterpret_cast<int64_t>(row));
  }
  auto* rest = _ns_audio_floats(track.rest.data(), track.rest.size(), "Audio.harmonics() result");
  auto* r = _jit_array_new_reserved(2, "Audio.harmonics() result");
  culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(rows));
  culebra_runtime_array_push(r, TAG_ARRAY, reinterpret_cast<int64_t>(rest));
  return _ns_adapt::v_array(r);
}
// Checked here, before any samples are touched: a rate above zero, and each
// mode a freq inside (0, rate/2) and a width above zero.
inline JitValue _ns_audio_resonate(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> x, modes;
  _ns_audio_numbers(a[0], x, ad::kSamplesError);
  _ns_audio_numbers(a[1], modes, ad::kResonateModesError);
  double dry = _ns_adapt::take_double(a[2]);
  double rate = _ns_adapt::take_double(a[3]);
  if (!(rate > 0)) _ns_audio_fail("Audio.resonate: the rate is above 0");
  _ns_audio_check_modes(modes.data(), modes.size() / 3, rate, "Audio.resonate");
  std::vector<double> out(x.size());
  ad::resonate(x.data(), static_cast<int64_t>(x.size()), modes.data(),
               static_cast<int64_t>(modes.size() / 3), dry, rate, out.data());
  return _ns_audio_samples(out, "Audio.resonate() result");
}
// The strikes come as (at, count) pairs and their samples end to end; they
// are laid into one kick the string's loop takes in as it passes.
inline JitValue _ns_audio_pluck(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  double seconds = _ns_adapt::take_double(a[0]);
  std::vector<double> tunings, strikes, samples;
  _ns_audio_numbers(a[1], tunings, ad::kPluckTuningsError);
  _ns_audio_numbers(a[2], strikes, ad::kPluckStrikesError);
  _ns_audio_numbers(a[3], samples, ad::kPluckStrikesError);
  double rate = _ns_adapt::take_double(a[4]);
  if (!(rate > 0)) _ns_audio_fail("Audio.pluck: the rate is above 0");
  if (!(seconds >= 0 && seconds * rate < 1e10)) _ns_audio_fail("Audio.pluck: the seconds are 0 or more");
  if (tunings.empty()) _ns_audio_fail("Audio.pluck: a string has a tuning");
  for (size_t k = 0; k + 2 < tunings.size(); k += 3) {
    if (!(tunings[k] >= 0)) _ns_audio_fail("Audio.pluck: a tuning's at is 0 or more");
    if (k > 0 && tunings[k] < tunings[k - 3]) _ns_audio_fail("Audio.pluck: the tunings come in the order they play");
    if (!(tunings[k + 1] > 0 && tunings[k + 1] < rate / 2))
      _ns_audio_fail("Audio.pluck: a tuning's freq is above 0 and below half the rate");
    if (!(tunings[k + 2] > 0)) _ns_audio_fail("Audio.pluck: a tuning's ring is above 0");
  }
  auto n = ad::sample_at(seconds, rate);
  std::vector<double> kick(static_cast<size_t>(n), 0.0);
  size_t from = 0;
  for (size_t j = 0; j + 1 < strikes.size(); j += 2) {
    if (!(strikes[j] >= 0)) _ns_audio_fail("Audio.pluck: a strike's at is 0 or more");
    auto start = ad::sample_at(strikes[j], rate);
    auto count = static_cast<size_t>(strikes[j + 1]);
    for (size_t i = 0; i < count && from + i < samples.size(); i++)
      if (start + static_cast<int64_t>(i) < n) kick[static_cast<size_t>(start) + i] += samples[from + i];
    from += count;
  }
  std::vector<double> out(static_cast<size_t>(n));
  ad::pluck(n, tunings.data(), static_cast<int64_t>(tunings.size() / 3), kick.data(), rate, out.data());
  return _ns_audio_samples(out, "Audio.pluck() result");
}
// An envelope, a list of (at, value), as its pairs end to end: each a Tuple
// of two numbers (a TypeError of `kind_error` otherwise), the times 0 or more
// and in order (a ValueError of `order_error`).
inline void _ns_audio_points(JitValue v, std::vector<double>& out,
                             const char* kind_error, const char* order_error) {
  out.clear();
  auto* xs = _ns_adapt::take_array(v);
  if (!xs) culebra::throw_runtime_error_at("TypeError", kind_error, 0, 0);
  for (size_t i = 0; i < xs->size; i++) {
    const auto& p = xs->items[i];
    auto* pair = p.tag == TAG_TUPLE ? reinterpret_cast<JitArray*>(p.data) : nullptr;
    if (!pair || pair->size != 2)
      culebra::throw_runtime_error_at("TypeError", kind_error, 0, 0);
    for (size_t k = 0; k < 2; k++) {
      const auto& e = pair->items[k];
      if (e.tag != TAG_LONG && e.tag != TAG_FLOAT)
        culebra::throw_runtime_error_at("TypeError", kind_error, 0, 0);
      out.push_back(_culebra_coerce_num(e.tag, e.data));
    }
  }
  for (size_t k = 0; k + 1 < out.size(); k += 2)
    if (!(out[k] >= 0) || (k > 0 && out[k] < out[k - 2])) _ns_audio_fail(order_error);
}
// The spectra come as (at, count) pairs and their amps end to end, and the
// noise as [low, high, seed] or nothing.
inline JitValue _ns_audio_partials(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  double seconds = _ns_adapt::take_double(a[0]);
  double rate = _ns_adapt::take_double(a[8]);
  if (!(rate > 0)) _ns_audio_fail("Audio.partials: the rate is above 0");
  if (!(seconds >= 0 && seconds * rate < 1e10)) _ns_audio_fail("Audio.partials: the seconds are 0 or more");
  const char* order = "Audio.partials: an envelope's times are 0 or more, in the order they come";
  std::vector<double> freq, gain, heads, amps, band, steady, pulsed;
  _ns_audio_points(a[1], freq, ad::kPartialsEnvelopeError, order);
  _ns_audio_points(a[2], gain, ad::kPartialsEnvelopeError, order);
  _ns_audio_numbers(a[3], heads, ad::kPartialsSpectrumError);
  _ns_audio_numbers(a[4], amps, ad::kPartialsSpectrumError);
  _ns_audio_numbers(a[5], band, ad::kPartialsEnvelopeError);
  _ns_audio_points(a[6], steady, ad::kPartialsEnvelopeError, order);
  _ns_audio_points(a[7], pulsed, ad::kPartialsEnvelopeError, order);
  if (freq.empty()) _ns_audio_fail("Audio.partials: a tone has a freq");
  for (size_t k = 1; k < freq.size(); k += 2)
    if (!(freq[k] > 0)) _ns_audio_fail("Audio.partials: a freq is above 0");
  if (heads.empty()) _ns_audio_fail("Audio.partials: a tone has a spectrum");
  ad::PartialsSpectrum sp;
  sp.amps = amps.data();
  int64_t from = 0;
  for (size_t k = 0; k + 1 < heads.size(); k += 2) {
    if (!(heads[k] >= 0) || (k > 0 && heads[k] < heads[k - 2])) _ns_audio_fail(order);
    sp.at.push_back(heads[k]);
    sp.from.push_back(from);
    sp.count.push_back(static_cast<int64_t>(heads[k + 1]));
    from += static_cast<int64_t>(heads[k + 1]);
  }
  ad::PartialsNoise noise{false, 0, 0, 0, ad::Param::points(steady.data(), steady.size(), 0.0),
                          ad::Param::points(pulsed.data(), pulsed.size(), 0.0)};
  if (band.size() == 3) {
    double low = band[0], high = band[1];
    if (!(low > 0 && high > low && high < rate / 2))
      _ns_audio_fail("Audio.partials: the noise's low and high are above 0, in order, and below half the rate");
    noise.seed = _ns_audio_seed(band[2], "Audio.partials: the noise's seed");
    noise.on = true;
    noise.fast = 1.0 - std::exp(-2.0 * std::numbers::pi * high / rate);
    noise.slow = 1.0 - std::exp(-2.0 * std::numbers::pi * low / rate);
  }
  auto n = ad::sample_at(seconds, rate);
  std::vector<double> out(static_cast<size_t>(n));
  ad::partials(n, ad::Param::points(freq.data(), freq.size(), 0.0),
               ad::Param::points(gain.data(), gain.size(), 1.0), sp, std::move(noise), rate, out.data());
  return _ns_audio_samples(out, "Audio.partials() result");
}
// The cutoff comes as an envelope (a number is one point at 0). The answer is
// worked out in place of the samples.
inline JitValue _ns_audio_filter(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> x, cutoff;
  _ns_audio_numbers(a[0], x, ad::kSamplesError);
  auto name = _ns_adapt::require_sv(a[1], "kind");
  _ns_audio_points(a[2], cutoff, ad::kFilterEnvelopeError,
                   "Audio.filter: a cutoff's times are 0 or more, in the order they come");
  double q = _ns_adapt::take_double(a[3]);
  double rate = _ns_adapt::take_double(a[4]);
  ad::FilterKind kind = _ns_audio_filter_kind(name, "Audio.filter");
  if (!(rate > 0)) _ns_audio_fail("Audio.filter: the rate is above 0");
  if (!(q > 0)) _ns_audio_fail("Audio.filter: the q is above 0");
  if (cutoff.empty()) _ns_audio_fail("Audio.filter: a filter has a cutoff");
  for (size_t k = 1; k < cutoff.size(); k += 2)
    if (!(cutoff[k] > 0 && cutoff[k] < rate / 2))
      _ns_audio_fail("Audio.filter: a cutoff is above 0 and below half the rate");
  ad::filter(x.data(), static_cast<int64_t>(x.size()), kind,
             ad::Param::points(cutoff.data(), cutoff.size(), 0.0), q, rate, x.data());
  return _ns_audio_samples(x, "Audio.filter() result");
}
// The answer is worked out in place of the samples.
inline JitValue _ns_audio_envelope(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> x, gain;
  _ns_audio_numbers(a[0], x, ad::kSamplesError);
  _ns_audio_points(a[1], gain, ad::kEnvelopeError,
                   "Audio.envelope: an envelope's times are 0 or more, in the order they come");
  double rate = _ns_adapt::take_double(a[2]);
  if (!(rate > 0)) _ns_audio_fail("Audio.envelope: the rate is above 0");
  ad::envelope(x.data(), static_cast<int64_t>(x.size()), ad::Param::points(gain.data(), gain.size(), 1.0),
               rate, x.data());
  return _ns_audio_samples(x, "Audio.envelope() result");
}
// The parts come as their samples, an Array each, and as (at, gain) pairs end
// to end; each is added straight from its own Array, the answer growing to
// the end of the one that ends last.
inline JitValue _ns_audio_mix(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  auto* sounds = _ns_adapt::take_array(a[0]);
  std::vector<double> heads;
  _ns_audio_numbers(a[1], heads, ad::kMixPartsError);
  double rate = _ns_adapt::take_double(a[2]);
  if (!(rate > 0)) _ns_audio_fail("Audio.mix: the rate is above 0");
  size_t parts = sounds ? sounds->size : 0;
  if (heads.size() != 2 * parts) culebra::throw_runtime_error_at("TypeError", ad::kMixPartsError, 0, 0);
  std::vector<double> out;
  for (size_t k = 0; k < parts; k++) {
    auto* xs = _ns_adapt::take_array(sounds->items[k]);
    if (!xs) culebra::throw_runtime_error_at("TypeError", ad::kMixPartsError, 0, 0);
    double at = heads[2 * k], gain = heads[2 * k + 1];
    if (!(at >= 0 && at * rate < 1e10)) _ns_audio_fail("Audio.mix: a part's at is 0 or more");
    auto start = static_cast<size_t>(ad::sample_at(at, rate));
    if (out.size() < start + xs->size) out.resize(start + xs->size, 0.0);
    for (size_t i = 0; i < xs->size; i++) {
      const auto& e = xs->items[i];
      if (e.tag != TAG_LONG && e.tag != TAG_FLOAT)
        culebra::throw_runtime_error_at("TypeError", ad::kMixPartsError, 0, 0);
      out[start + i] += gain * _culebra_coerce_num(e.tag, e.data);
    }
  }
  return _ns_audio_samples(out, "Audio.mix() result");
}
// --- Audio.Graph ---
inline culebra::_audio_detail::Graph& _ns_audio_graph(JitValue v) {
  auto* g = culebra::_audio_detail::graph_def(_ns_adapt::take_long(v));
  if (!g) _ns_audio_fail("Audio.Graph: the graph was freed");
  return *g;
}
// What is wrong with `v` as value `value` of a part of `kind` in a graph of
// `rate`, or nullptr.
inline const char* _ns_audio_graph_bad_value(culebra::_audio_detail::PartKind kind, double rate,
                                             int value, double v) {
  namespace ad = culebra::_audio_detail;
  double half = rate / 2;
  switch (kind) {
    case ad::PartKind::Wave:
      if (value == 0)
        return v >= 0 && v < half ? nullptr : "Audio.Graph: a wave's freq is 0 or more and below half the rate";
      if (value == 2) return std::isfinite(v) ? nullptr : "Audio.Graph: a wave's phase is a finite number";
      return value == 1 && v >= 0 && std::isfinite(v) ? nullptr : "Audio.Graph: a wave's feedback is 0 or more";
    case ad::PartKind::Filter:
      return value == 0 && v > 0 && v < half ? nullptr
                                             : "Audio.Graph: a cutoff is above 0 and below half the rate";
    case ad::PartKind::Gain:
      return value == 0 && std::isfinite(v) ? nullptr : "Audio.Graph: a gain is a finite number";
    case ad::PartKind::Pluck:
      if (value == 0)
        return v >= ad::kGraphPluckLowest && v < half
                   ? nullptr
                   : "Audio.Graph: a string's freq is 20 or more and below half the rate";
      return value == 1 && v > 0 && std::isfinite(v) ? nullptr : "Audio.Graph: a string's ring is above 0";
    case ad::PartKind::Delay:
      return value == 0 && v >= 0 && v <= ad::kGraphDelayLongest ? nullptr
                                                                 : "Audio.Graph: a delay's time is from 0 to 1";
    case ad::PartKind::Drive:
      return value == 0 && v >= 0 && std::isfinite(v) ? nullptr : "Audio.Graph: a drive's gain is 0 or more";
    case ad::PartKind::Impulse:
      return value == 0 && v >= 0 && v < half ? nullptr
                                              : "Audio.Graph: an impulse's freq is 0 or more and below half the rate";
    case ad::PartKind::LfNoise:
      return value == 0 && v >= 0 && v < half ? nullptr
                                              : "Audio.Graph: an lfnoise's freq is 0 or more and below half the rate";
    case ad::PartKind::Dust:
      return value == 0 && v >= 0 && v <= rate ? nullptr : "Audio.Graph: a dust's density is from 0 to the rate";
    case ad::PartKind::Room:
      if (v >= 0 && v <= 1) return nullptr;
      return value == 0 ? "Audio.Graph: a room's size is from 0 to 1" : "Audio.Graph: a room's damp is from 0 to 1";
    case ad::PartKind::Latch:
      return value == 0 && std::isfinite(v) ? nullptr : "Audio.Graph: a latch's trigger is a finite number";
    case ad::PartKind::Pair:
      return value == 0 && std::isfinite(v) ? nullptr
                                            : "Audio.Graph: what a part divides by or compares with is a finite number";
    case ad::PartKind::Select:
      return std::isfinite(v) ? nullptr : "Audio.Graph: a select's a and b are finite numbers";
    case ad::PartKind::Input: break;
    case ad::PartKind::Noise:
    case ad::PartKind::Resonate:
    case ad::PartKind::Limit:
    case ad::PartKind::Lag:
    case ad::PartKind::Decay:
    case ad::PartKind::Math: break;
  }
  return "Audio.Graph: that part has no value to change";
}
// A part of the graph, by its number.
inline int _ns_audio_graph_index(const culebra::_audio_detail::Graph& g, double part) {
  if (!(part >= 0 && part < static_cast<double>(g.size()) && part == std::floor(part)))
    _ns_audio_fail("Audio.Graph: a part is one of its graph's");
  return static_cast<int>(part);
}
// A value of part `part`, by its number.
inline int _ns_audio_graph_value(const culebra::_audio_detail::Graph& g, int part, double value) {
  if (!(value >= 0 && value < culebra::_audio_detail::value_count(g.kind(part)) && value == std::floor(value)))
    _ns_audio_fail("Audio.Graph: a part's value is one of its own");
  return static_cast<int>(value);
}
inline JitValue _ns_audio_graph_new(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  double rate = _ns_adapt::take_double(a[0]);
  if (!(rate > 0 && rate < 1e7)) _ns_audio_fail("Audio.Graph: the rate is above 0");
  int64_t id = ad::alloc_id();
  ad::graph_defs().try_emplace(id, rate);
  return _ns_adapt::v_long(id);
}
// A part of `family` ("wave", "noise", "filter", "gain", "resonate", "pluck",
// "delay", "limit", "drive", "impulse", "dust", "lfnoise", "lag", "decay",
// "math", "round", "latch", "pair", "select", "room" or "input"), `kind` naming the wave, the filter, the
// lfnoise, the math or the pair,
// taking in `inputs`, parts made before it. It is set up by the numbers
// `options`: a wave's freq, feedback and phase, a noise's seed, a filter's
// cutoff and q, a gain's gain, a resonance's dry and modes, a string's freq
// and ring, a delay's time, a limit's ceiling and release, a drive's gain, an
// impulse's freq and phase, a dust's density and seed, an lfnoise's freq and
// seed, a lag's and a decay's time, a math's lo and hi, a round's step, a
// latch's trigger, a pair's value, a select's a and b, a room's size, damp
// and side, an input's bus and channel.
inline JitValue _ns_audio_graph_part(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  auto& g = _ns_audio_graph(a[0]);
  auto family = _ns_adapt::require_sv(a[1], "family");
  auto kind = _ns_adapt::require_sv(a[2], "kind");
  std::vector<double> ins, opt;
  std::vector<int> inputs;
  _ns_audio_numbers(a[3], ins, "an Audio.Graph part takes in parts of its graph");
  for (double p : ins) inputs.push_back(_ns_audio_graph_index(g, p));
  _ns_audio_numbers(a[4], opt, "an Audio.Graph part is set up by numbers");
  double rate = g.rate();
  auto fam = std::ranges::find(ad::kPartFamilyInfo, family, &ad::PartFamilyInfo::name);
  if (fam == std::end(ad::kPartFamilyInfo)) {
    auto message = culebra::format("Audio.Graph: no part {}", family);
    _ns_audio_fail(message.c_str());
  }
  ad::PartSpec spec{static_cast<ad::PartFamily>(fam - std::begin(ad::kPartFamilyInfo)), 0, opt};
  if (!ad::options_fit(spec.family, opt.size()))
    culebra::throw_runtime_error_at("TypeError", "an Audio.Graph part is set up by numbers", 0, 0);
  // What only some families check, before their values are.
  switch (spec.family) {
    case ad::PartFamily::Wave: {
      static constexpr std::pair<std::string_view, ad::WaveKind> kWaves[] = {
          {"sine", ad::WaveKind::Sine}, {"saw", ad::WaveKind::Saw},
          {"square", ad::WaveKind::Square}, {"triangle", ad::WaveKind::Triangle}};
      spec.kind = static_cast<int>(_ns_audio_named(kind, kWaves, "Audio.Graph", "a wave"));
      break;
    }
    case ad::PartFamily::Noise: _ns_audio_seed(opt[0], "Audio.Graph: a noise's seed"); break;
    case ad::PartFamily::Filter:
      spec.kind = static_cast<int>(_ns_audio_filter_kind(kind, "Audio.Graph"));
      if (!(opt[1] > 0)) _ns_audio_fail("Audio.Graph: the q is above 0");
      break;
    case ad::PartFamily::Resonate:
      _ns_audio_check_modes(opt.data() + 1, (opt.size() - 1) / 3, rate, "Audio.Graph");
      break;
    case ad::PartFamily::Limit:
      if (!(opt[0] > 0 && std::isfinite(opt[0]))) _ns_audio_fail("Audio.Graph: a limit's ceiling is above 0");
      if (!(opt[1] > 0 && std::isfinite(opt[1]))) _ns_audio_fail("Audio.Graph: a limit's release is above 0");
      break;
    case ad::PartFamily::Impulse:
      if (!(opt[1] >= 0 && opt[1] < 1)) _ns_audio_fail("Audio.Graph: an impulse's phase is from 0 to below 1");
      break;
    case ad::PartFamily::Dust: _ns_audio_seed(opt[1], "Audio.Graph: a dust's seed"); break;
    case ad::PartFamily::LfNoise: {
      static constexpr std::pair<std::string_view, ad::LfNoiseKind> kNoises[] = {
          {"step", ad::LfNoiseKind::Step}, {"linear", ad::LfNoiseKind::Linear}, {"cubic", ad::LfNoiseKind::Cubic}};
      _ns_audio_seed(opt[1], "Audio.Graph: an lfnoise's seed");
      spec.kind = static_cast<int>(_ns_audio_named(kind, kNoises, "Audio.Graph", "an lfnoise"));
      break;
    }
    case ad::PartFamily::Lag:
    case ad::PartFamily::Decay:
      if (!(opt[0] >= 0 && std::isfinite(opt[0]))) {
        _ns_audio_fail(spec.family == ad::PartFamily::Lag ? "Audio.Graph: a lag's time is 0 or more"
                                                          : "Audio.Graph: a decay's time is 0 or more");
      }
      break;
    case ad::PartFamily::Input: {
      auto bus = ad::bus_defs().find(static_cast<int64_t>(opt[0]));
      if (bus == ad::bus_defs().end()) _ns_audio_fail("Audio.Graph: the bus was freed");
      if (!(opt[1] >= 0 && opt[1] < bus->second->channels && opt[1] == std::floor(opt[1])))
        _ns_audio_fail(bus->second->channels == 1 ? "Audio.Graph: an input reads channel 0 of a bus of one"
                                                   : "Audio.Graph: an input reads channel 0 or 1 of a bus of two");
      break;
    }
    case ad::PartFamily::Room:
      if (opt[2] != 0 && opt[2] != 1) _ns_audio_fail("Audio.Graph: a room's side is 0 (the left) or 1 (the right)");
      break;
    case ad::PartFamily::Round:
      if (!(opt[0] > 0 && std::isfinite(opt[0]))) _ns_audio_fail("Audio.Graph: a round's step is a finite number above 0");
      break;
    case ad::PartFamily::Math: {
      static constexpr std::pair<std::string_view, ad::MathKind> kMaths[] = {
          {"abs", ad::MathKind::Abs}, {"clip", ad::MathKind::Clip}, {"exp", ad::MathKind::Exp},
          {"log", ad::MathKind::Log}};
      spec.kind = static_cast<int>(_ns_audio_named(kind, kMaths, "Audio.Graph", "a math"));
      if (!(std::isfinite(opt[0]) && std::isfinite(opt[1]) && opt[0] <= opt[1]))
        _ns_audio_fail("Audio.Graph: a clip's lo and hi are finite, lo at most hi");
      break;
    }
    case ad::PartFamily::Pair: {
      static constexpr std::pair<std::string_view, ad::PairKind> kPairs[] = {
          {"divide", ad::PairKind::Divide}, {"above", ad::PairKind::Above}, {"below", ad::PairKind::Below}};
      spec.kind = static_cast<int>(_ns_audio_named(kind, kPairs, "Audio.Graph", "a pair"));
      break;
    }
    case ad::PartFamily::Gain:
    case ad::PartFamily::Pluck:
    case ad::PartFamily::Delay:
    case ad::PartFamily::Drive:
    case ad::PartFamily::Latch:
    case ad::PartFamily::Select: break;
  }
  const ad::PartKind k = ad::part_kind(spec.family);
  const ad::PartRests rests = ad::part_rests(spec);
  for (int value = 0; value < ad::value_count(k); value++)
    if (auto* bad = _ns_audio_graph_bad_value(k, rate, value, rests.v[value])) _ns_audio_fail(bad);
  return _ns_adapt::v_long(g.add(std::move(spec), std::move(inputs)));
}
// Part `from`'s output added into part `to`: what it takes in when `value` is
// -1, its value `value` otherwise. A loop has to pass through a delay.
inline JitValue _ns_audio_graph_connect(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  auto& g = _ns_audio_graph(a[0]);
  int from = _ns_audio_graph_index(g, static_cast<double>(_ns_adapt::take_long(a[1])));
  int to = _ns_audio_graph_index(g, static_cast<double>(_ns_adapt::take_long(a[2])));
  int64_t v = _ns_adapt::take_long(a[3]);
  if (v < 0 && !ad::takes_in(g.kind(to))) _ns_audio_fail("Audio.Graph: a source (a wave, a noise, an impulse, a dust, an lfnoise or an input) takes nothing in");
  if (!g.connect(from, to, v < 0 ? -1 : _ns_audio_graph_value(g, to, static_cast<double>(v))))
    _ns_audio_fail("Audio.Graph: a loop passes through a delay");
  return _ns_adapt::v_nil();
}
// The output: a part, or a left and a right (`right` -1 for one).
inline JitValue _ns_audio_graph_output(JitValue* a, int64_t) {
  auto& g = _ns_audio_graph(a[0]);
  int left = _ns_audio_graph_index(g, static_cast<double>(_ns_adapt::take_long(a[1])));
  int64_t right = _ns_adapt::take_long(a[2]);
  g.output(left, right < 0 ? -1 : _ns_audio_graph_index(g, static_cast<double>(right)));
  return _ns_adapt::v_nil();
}
// Where a playing graph's clock is (the device's, or without one the time
// since play()); NaN when it is not playing.
inline double _ns_audio_graph_clock(int64_t id) {
  namespace ad = culebra::_audio_detail;
  auto it = ad::graphs_playing().find(id);
  if (it == ad::graphs_playing().end()) return std::nan("");
  double t = ad::graph_now(id);
  return std::isnan(t) ? std::chrono::duration<double>(std::chrono::steady_clock::now() - it->second.started).count()
                       : t;
}
// The changes come as [part, value, how, at, to] end to end, `how` 0 for a
// set, 1 for a ramp and 2 for a cancel (whose `to` is unread), all checked
// before any is made; a graph playing hears them too. A cancel holds the
// value the definition has at `at`, so the copy playing holds the same; on a
// playing graph it is at the clock at the earliest, as Web Audio's is, for
// the copy has played what came before and keeps it. The clock is read once,
// so every cancel of a call lands from the same instant, and the call answers
// that reading (0 when the graph is not playing, as graph_now): what a caller
// starts after its cancels starts where they landed.
inline JitValue _ns_audio_graph_schedule(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t id = _ns_adapt::take_long(a[0]);
  auto& g = _ns_audio_graph(a[0]);
  std::vector<double> xs;
  _ns_audio_numbers(a[1], xs, "an Audio.Graph change is numbers");
  for (size_t k = 0; k + 4 < xs.size(); k += 5) {
    if (!(xs[k + 3] >= 0 && xs[k + 3] * g.rate() < 1e12))
      _ns_audio_fail("Audio.Graph: a change's time is 0 or more");
    int part = _ns_audio_graph_index(g, xs[k]);
    int value = _ns_audio_graph_value(g, part, xs[k + 1]);
    if (xs[k + 2] == 2) continue;
    if (auto* bad = _ns_audio_graph_bad_value(g.kind(part), g.rate(), value, xs[k + 4]))
      _ns_audio_fail(bad);
  }
  const double now = _ns_audio_graph_clock(id);
  for (size_t k = 0; k + 4 < xs.size(); k += 5) {
    int part = static_cast<int>(xs[k]), value = static_cast<int>(xs[k + 1]);
    ad::ParamEvent e = xs[k + 2] == 2 ? g.held(part, value, std::isnan(now) ? xs[k + 3] : std::max(xs[k + 3], now))
                                      : ad::ParamEvent{xs[k + 3], xs[k + 2] != 0, xs[k + 4]};
    g.schedule(part, value, e);
    ad::graph_post(id, part, value, e);
  }
  return _ns_adapt::v_float(std::isnan(now) ? 0.0 : now);
}
// The graph's first `seconds`, worked out from a copy: the samples, or with
// `channels` 2 [left, right] (a graph with one output on both).
inline JitValue _ns_audio_graph_render(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  ad::Graph g = _ns_audio_graph(a[0]);
  double seconds = _ns_adapt::take_double(a[1]);
  int64_t channels = _ns_adapt::take_long(a[2]);
  if (channels != 1 && channels != 2) _ns_audio_fail("Audio.Graph: channels is 1 or 2");
  if (!(seconds >= 0 && seconds * g.rate() < 1e10)) _ns_audio_fail("Audio.Graph: the seconds are 0 or more");
  if (channels == 1 && g.stereo())
    _ns_audio_fail("Audio.Graph: a graph with a left and a right output renders with channels: 2");
  if (g.reads_bus()) _ns_audio_fail("Audio.Graph: a graph that reads a bus is heard only as it plays, not rendered");
  const auto n = static_cast<size_t>(ad::sample_at(seconds, g.rate()));
  std::vector<double> left(n), right(channels == 2 ? n : 0);
  g.render(left.data(), channels == 2 ? right.data() : nullptr, static_cast<int64_t>(n));
  return _ns_audio_sides(left, channels == 2 ? &right : nullptr, "Audio.Graph.render() result");
}
// Graph `id` played into bus `into` (0 for the device). Checked here, so a
// program answers the same with or without a device: the graphs playing
// with it must have an order (none plays into a bus another reads that
// reads, in the end, what it plays).
inline JitValue _ns_audio_graph_play(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t id = _ns_adapt::take_long(a[0]);
  auto& g = _ns_audio_graph(a[0]);
  int64_t into = _ns_adapt::take_long(a[1]);
  if (g.rate() != ad::kMixerRate) _ns_audio_fail("Audio.Graph: a graph plays at a rate of 44100");
  if (into != 0) {
    auto it = ad::bus_defs().find(into);
    if (it == ad::bus_defs().end()) _ns_audio_fail("Audio.Graph: the bus was freed");
    if (g.stereo() && it->second->channels == 1)
      _ns_audio_fail("Audio.Graph: a graph with a left and a right output plays into a bus of two channels");
  }
  auto& playing = ad::graphs_playing();
  if (!playing.contains(id) && playing.size() >= ad::kGraphsPlaying)
    _ns_audio_fail("Audio.Graph: 64 graphs play at once at most");
  auto order = ad::graph_played(id, into, g.buses_read());
  if (!order) _ns_audio_fail("Audio.Graph: graphs play into each other's buses in a loop");
  ad::graph_play(id, into, *order);
  return _ns_adapt::v_nil();
}
// A playing graph let go of by whatever replaced it: what it reads no longer
// orders it, so a graph that plays into one of those buses may be played
// (it may then hear silence there until it ends).
inline void _ns_audio_graph_let_go(int64_t id) {
  auto it = culebra::_audio_detail::graphs_playing().find(id);
  if (it != culebra::_audio_detail::graphs_playing().end()) it->second.reads.clear();
}
// A bus of `channels` (1 or 2), by its handle.
inline JitValue _ns_audio_bus_new(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t channels = _ns_adapt::take_long(a[0]);
  if (channels != 1 && channels != 2) _ns_audio_fail("Audio.Bus: channels is 1 or 2");
  int64_t id = ad::alloc_id();
  ad::bus_defs()[id] = std::make_shared<ad::Bus>(static_cast<int>(channels));
  return _ns_adapt::v_long(id);
}
// A bus let go: the graphs that read it or play into it keep it.
inline void _ns_audio_bus_free(int64_t id) { culebra::_audio_detail::bus_defs().erase(id); }
inline void _ns_audio_graph_stop_id(int64_t id) {
  culebra::_audio_detail::graphs_playing().erase(id);
  culebra::_audio_detail::graph_stop(id);
}
inline void _ns_audio_graph_free(int64_t id) {
  _ns_audio_graph_stop_id(id);
  culebra::_audio_detail::graph_defs().erase(id);
}
// The device's clock while it plays the graph; the monotonic clock since
// play() when nothing does.
inline JitValue _ns_audio_graph_now(JitValue* a, int64_t) {
  double t = _ns_audio_graph_clock(_ns_adapt::take_long(a[0]));
  return _ns_adapt::v_float(std::isnan(t) ? 0.0 : t);
}
// Kauai's song as both mixers take it (kScheduleStride, stdlib/audio.h),
// refused out of time order, or when it is not a whole number of rows.
inline void _ns_audio_schedule_events(JitValue v, std::vector<double>& out) {
  namespace ad = culebra::_audio_detail;
  _ns_audio_numbers(v, out, ad::kScheduleEventsError);
  constexpr size_t stride = ad::kScheduleStride;
  if (out.size() % stride != 0)
    _ns_audio_fail(("Kauai: a song's events are rows of " + std::to_string(stride) + " numbers").c_str());
  for (size_t i = stride; i < out.size(); i += stride)
    if (out[i] < out[i - stride]) _ns_audio_fail("Kauai: a song's events are out of time order");
}

// How many numbers a row of a schedule takes (kScheduleStride, stdlib/audio.h).
inline JitValue _ns_audio_schedule_stride(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra::_audio_detail::kScheduleStride);
}

// Kauai's timed notes.
inline JitValue _ns_audio_schedule_new(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> events;
  _ns_audio_schedule_events(a[0], events);
  int64_t id = ad::alloc_id();
  ad::schedule_new(id, events.data(), static_cast<int64_t>(events.size()),
                _ns_adapt::take_double(a[1]), _ns_adapt::take_double(a[2]));
  return _ns_adapt::v_long(id);
}

// Kauai's timed notes with their Sounds to come (schedule_open, stdlib/audio.h):
// nil where this build cannot hold a song for one, which Kauai then makes whole.
inline JitValue _ns_audio_schedule_open(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  std::vector<double> events;
  _ns_audio_schedule_events(a[0], events);
  int64_t id = ad::alloc_id();
  if (!ad::schedule_open(id, events.data(), static_cast<int64_t>(events.size()),
                         _ns_adapt::take_long(a[1]), _ns_adapt::take_double(a[2]),
                         _ns_adapt::take_double(a[3])))
    return _ns_adapt::v_nil();
  return _ns_adapt::v_long(id);
}
inline JitValue _ns_audio_schedule_fill(JitValue* a, int64_t) {
  culebra::_audio_detail::schedule_fill(_ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]),
                                        _ns_adapt::take_long(a[2]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_audio_schedule_held(JitValue* a, int64_t) {
  return _ns_adapt::v_float(culebra::_audio_detail::schedule_held(_ns_adapt::take_long(a[0])));
}

// A schedule rendered to samples as it would play (schedule_render): Kauai's
// list, the bytes of each Sound it plays as [handle, data, handle, data, ...],
// its length, its room's wet, its volume, the second the samples start at,
// and 2 for [left, right] (Kauai.render has checked it), else the left.
inline JitValue _ns_audio_schedule_render(JitValue* a, int64_t) {
  namespace ad = culebra::_audio_detail;
  int64_t channels = _ns_adapt::take_long(a[6]);
  std::vector<double> events;
  _ns_audio_schedule_events(a[0], events);
  ::JitArray* list = _ns_adapt::take_array(a[1]);
  std::vector<ad::SoundBytes> sounds;
  for (size_t i = 0; i + 1 < list->size; i += 2) {
    auto sv = _ns_adapt::require_sv(list->items[i + 1], "data");
    auto p = reinterpret_cast<const uint8_t*>(sv.data());
    if (const char* fmt = ad::sound_format(p, sv.size()))
      sounds.push_back({_ns_adapt::take_long(list->items[i]), p, static_cast<int64_t>(sv.size()), fmt});
  }
  std::vector<float> left, right;
  if (!ad::schedule_render(events.data(), static_cast<int64_t>(events.size()),
                        _ns_adapt::take_double(a[2]), _ns_adapt::take_double(a[3]),
                        _ns_adapt::take_double(a[4]), _ns_adapt::take_double(a[5]), sounds,
                        left, channels == 2 ? &right : nullptr))
    culebra::throw_runtime_error_at("ValueError", "Kauai: render() is not available in this build", 0, 0);
  return _ns_audio_sides(left, channels == 2 ? &right : nullptr, "Kauai render() result");
}

inline JitValue _ns_canvas_width(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_width());
}
inline JitValue _ns_canvas_height(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_canvas_height());
}

// FS
inline JitValue _ns_fs_join(JitValue* a, int64_t n) {
  return _ns_adapt::v_string(culebra_runtime_fs_join(a, n, 0, 0));
}
inline JitValue _ns_fs_sep(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_fs_sep());
}
inline JitValue _ns_fs_basename(JitValue* a, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_fs_basename(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_dirname(JitValue* a, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_fs_dirname(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_extension(JitValue* a, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_fs_extension(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_stem(JitValue* a, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_fs_stem(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_exists(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_io_exists(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_is_file(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_fs_is_file(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_is_dir(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_fs_is_dir(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_size(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_fs_size(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_list_dir(JitValue* a, int64_t) {
  return _ns_adapt::v_array(
      culebra_runtime_fs_list_dir(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_mkdir(JitValue* a, int64_t) {
  culebra_runtime_fs_mkdir(_ns_adapt::take_path(a[0]), 0, 0);
  return _ns_adapt::v_nil();
}
// remove(path, recursive=false): slab is full-arity via NsParamMeta.
inline JitValue _ns_fs_remove(JitValue* a, int64_t n) {
  JitValue rec = n > 1 ? a[1] : JitValue{TAG_BOOL, 0};
  if (rec.tag == TAG_BOOL && rec.data != 0) {
    culebra_runtime_fs_remove_all(_ns_adapt::take_path(a[0]), 0, 0);
  } else {
    culebra_runtime_fs_remove(_ns_adapt::take_path(a[0]), 0, 0);
  }
  return _ns_adapt::v_nil();
}
inline JitValue _ns_fs_stat(JitValue* a, int64_t) {
  return _ns_adapt::v_object(
      culebra_runtime_fs_stat(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_rename(JitValue* a, int64_t) {
  culebra_runtime_fs_rename(_ns_adapt::take_path(a[0]),
                            _ns_adapt::take_path(a[1]), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_fs_chmod(JitValue* a, int64_t) {
  culebra_runtime_fs_chmod(_ns_adapt::take_path(a[0]),
                           _ns_adapt::take_long(a[1]), 0, 0);
  return _ns_adapt::v_nil();
}
// FS.chown owner/group slot -> id (-1 = unchanged). nil/Long/String(name);
// any other type is a TypeError, an unknown name an IOError — wording matches
// the interp resolver. Positions are 0/0 (the trampoline backfills the call
// site).
inline int64_t _fs_chown_id(JitValue v, const char* param, bool is_user) {
  if (v.tag == TAG_NIL) return -1;
  if (v.tag == TAG_LONG) return v.data;
  if (v.tag == TAG_STRING || v.tag == TAG_STRINGVIEW) {
    std::string name(_culebra_str_view(v.tag, v.data));
    int64_t id = is_user ? culebra::_fs_uid_from_name(name)
                      : culebra::_fs_gid_from_name(name);
    if (id < 0) {
      culebra::throw_runtime_error_at(
          "IOError",
          culebra::format("FS.chown: unknown {} '{}'",
                          is_user ? "user" : "group", name),
          0, 0);
    }
    return id;
  }
  culebra::throw_runtime_error_at(
      "TypeError",
      culebra::format("parameter '{}' expects String, Long, or Nil",
                      param),
      0, 0);
  return -1;  // unreachable
}
// chown(path, owner=nil, group=nil): slab full-arity via NsParamMeta.
inline JitValue _ns_fs_chown(JitValue* a, int64_t n) {
  int64_t uid = _fs_chown_id(n > 1 ? a[1] : JitValue{TAG_NIL, 0}, "owner", true);
  int64_t gid = _fs_chown_id(n > 2 ? a[2] : JitValue{TAG_NIL, 0}, "group", false);
  culebra::_fs_do_chown(_ns_adapt::take_path(a[0]), uid, gid, 0, 0);
  return _ns_adapt::v_nil();
}
// watch(path, recursive=true, match=nil): slab full-arity via NsParamMeta.
inline JitValue _ns_fs_watch(JitValue* a, int64_t n) {
  JitValue rec = n > 1 ? a[1] : JitValue{TAG_BOOL, 1};
  JitValue match = n > 2 ? a[2] : JitValue{TAG_NIL, 0};
  std::vector<std::string> exts;
  if (match.tag != TAG_NIL) {
    ::JitArray* arr = _ns_adapt::take_array(match);
    if (!arr)
      culebra::throw_type_mismatch("Array", _culebra_tag_name(match.tag), 0, 0);
    for (size_t i = 0; i < arr->size; i++) {
      if (arr->items[i].tag != ::TAG_STRING &&
          arr->items[i].tag != ::TAG_STRINGVIEW)
        culebra::throw_type_mismatch(
            "String", _culebra_tag_name(arr->items[i].tag), 0, 0);
      exts.push_back(culebra::fswatch::normalize_ext(
          _culebra_str_view(arr->items[i].tag, arr->items[i].data)));
    }
  }
  std::string err;
  int64_t id = culebra::fswatch::fs_watch_open(
      _ns_adapt::take_path(a[0]),
      !(rec.tag == TAG_BOOL && rec.data == 0), exts, err);
  if (id < 0) culebra::_io_throw(err, 0, 0);
  return _culebra_watch_build_handle(id);
}

// copy(src, dst, recursive=false): slab full-arity via NsParamMeta.
inline JitValue _ns_fs_copy(JitValue* a, int64_t n) {
  JitValue rec = n > 2 ? a[2] : JitValue{TAG_BOOL, 0};
  culebra_runtime_fs_copy(_ns_adapt::take_path(a[0]), _ns_adapt::take_path(a[1]),
                          rec.tag == TAG_BOOL && rec.data != 0 ? 1 : 0, 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_fs_normpath(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_fs_normpath(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_is_abs(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra_runtime_fs_is_abs(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_abspath(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_fs_abspath(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_realpath(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_fs_realpath(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_temp_dir(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_fs_temp_dir(0, 0));
}
inline JitValue _ns_fs_mkdtemp(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_fs_mkdtemp(
          _ns_adapt::require_str(a[0], "prefix").c_str(), 0, 0));
}
inline JitValue _ns_fs_is_symlink(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(
      culebra_runtime_fs_is_symlink(_ns_adapt::take_path(a[0])));
}
inline JitValue _ns_fs_symlink(JitValue* a, int64_t) {
  culebra_runtime_fs_symlink(_ns_adapt::take_path(a[0]),
                             _ns_adapt::take_path(a[1]), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_fs_readlink(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_fs_readlink(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_walk(JitValue* a, int64_t) {
  return _ns_adapt::v_array(
      culebra_runtime_fs_walk(_ns_adapt::take_path(a[0]), 0, 0));
}
inline JitValue _ns_fs_glob(JitValue* a, int64_t) {
  return _ns_adapt::v_array(
      culebra_runtime_fs_glob(_ns_adapt::require_str(a[0], "pattern").c_str()));
}

// Random
inline JitValue _ns_random_seed(JitValue* a, int64_t) {
  culebra_runtime_random_seed(_ns_adapt::take_long(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_random_int(JitValue* a, int64_t) {
  return _ns_adapt::v_long(culebra_runtime_random_int(
      _ns_adapt::take_long(a[0]), _ns_adapt::take_long(a[1]), 0, 0));
}
inline JitValue _ns_random_uniform(JitValue* a, int64_t) {
  return culebra_runtime_random_uniform(a[0].tag, a[0].data,
                                         a[1].tag, a[1].data, 0, 0);
}
inline JitValue _ns_random_gauss(JitValue* a, int64_t) {
  return culebra_runtime_random_gauss(a[0].tag, a[0].data,
                                       a[1].tag, a[1].data, 0, 0);
}
inline JitValue _ns_random_shuffle(JitValue* a, int64_t) {
  culebra_runtime_random_shuffle(_ns_adapt::take_array(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_random_weighted_choice(JitValue* a, int64_t) {
  return culebra_runtime_random_weighted_choice(
      _ns_adapt::take_array(a[0]), _ns_adapt::take_array(a[1]), 0, 0);
}
inline JitValue _ns_random_choice(JitValue* a, int64_t) {
  return culebra_runtime_random_choice(_ns_adapt::take_array(a[0]), 0, 0);
}

// Sys
// The test runners' exit guard: while set, Sys.exit throws a catchable
// ExitError instead of terminating the process — a doc block or a unit test
// calling Sys.exit must fail its block, not end the run with the rest
// unreported (and, at exit(0), green). Process-global like the runners.
inline bool& test_exit_guard() {
  static bool on = false;
  return on;
}
inline JitValue _ns_sys_exit(JitValue* a, int64_t) {
  int64_t code = _ns_adapt::take_long(a[0]);
  if (test_exit_guard()) {
    throw culebra::CulebraError("ExitError",
                                culebra::format("Sys.exit({}) called", code));
  }
  culebra_runtime_sys_exit(code);
  return _ns_adapt::v_nil();
}
// Kwarg slab: a[0]=name, a[1]=fallback ("" default). getenv is consulted
// directly rather than through culebra_runtime_sys_env because that one folds
// "unset" into "", which is exactly the distinction `fallback` restores.
inline JitValue _ns_sys_env(JitValue* a, int64_t n) {
  const char* v = std::getenv(_ns_adapt::require_str(a[0], "name").c_str());
  if (v) return _ns_adapt::v_string(_culebra_heap_str(std::string(v)));
  if (n > 1) return JitOwnedVal::from_borrowed(a[1]).consume();
  return _ns_adapt::v_string(_culebra_heap_str(std::string()));
}
inline JitValue _ns_sys_time(JitValue*, int64_t) {
  return _ns_adapt::v_float(culebra_runtime_sys_time());
}
inline JitValue _ns_sys_memory_footprint(JitValue*, int64_t) {
  const int64_t bytes = culebra::memory_footprint_bytes();
  if (bytes < 0) return _ns_adapt::v_nil();
  return _ns_adapt::v_long(bytes);
}
// The current Runtime's bound on the culebra frames open at once
// (shared.h's kCulebraRecursionLimit says how a raised one stays safe).
inline JitValue _ns_sys_recursion_limit(JitValue*, int64_t) {
  return _ns_adapt::v_long(culebra::current_runtime().recursion_limit);
}
inline JitValue _ns_sys_set_recursion_limit(JitValue* a, int64_t) {
  const int64_t n = _ns_adapt::take_long(a[0]);
  if (n < 1)
    throw culebra::CulebraError(
        "ValueError",
        culebra::format("Sys.set_recursion_limit: the limit must be at least "
                        "1, got {}",
                        n));
  culebra::current_runtime().recursion_limit = n;
  _jit_thread.depth_gate = 0;  // the next frame's entry reads the new limit
  return _ns_adapt::v_nil();
}
inline JitValue _ns_sys_on_uncaught(JitValue* a, int64_t) {
  auto& on = culebra::runtime_substate<_OnUncaught>(culebra::kSlotOnUncaught);
  on.fn = _jit_keep_closure(a[0]);
  on.tell = &_call_on_uncaught;
  return _ns_adapt::v_nil();
}
inline JitValue _ns_sys_os(JitValue*, int64_t) {
  const auto os = culebra::os_info();
  auto* o = culebra_runtime_object_new();
  _ns_adapt::set_field(o, "name", _ns_adapt::str(os.name));
  _ns_adapt::set_field(o, "version", _ns_adapt::str(os.version));
  _ns_adapt::set_field(o, "arch", _ns_adapt::str(os.arch));
  return _ns_adapt::v_object(o);
}
inline JitValue _ns_sys_getcwd(JitValue*, int64_t) {
  return _ns_adapt::v_string(culebra_runtime_sys_getcwd(0, 0));
}
inline JitValue _ns_sys_chdir(JitValue* a, int64_t) {
  culebra_runtime_sys_chdir(_ns_adapt::require_str(a[0], "path").c_str(), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_sys_data_dir(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      culebra_runtime_sys_data_dir(_ns_adapt::require_str(a[0], "app").c_str(),
                                   0, 0));
}
inline JitValue _ns_sys_set_env(JitValue* a, int64_t) {
  culebra_runtime_sys_set_env(_ns_adapt::require_str(a[0], "name").c_str(),
                              _ns_adapt::require_str(a[1], "value").c_str(),
                              0, 0);
  return _ns_adapt::v_nil();
}

// GC.stat() — heap introspection. Returns an Object with `live_objects`
// (net live refcounted heap objects = births − frees, deterministic),
// `rc_objects` (the refcounted subset), `heap_bytes` (those objects' struct
// sizes summed — element buffers and allocator overhead excluded, so it's a
// structural approximation) and `shapes` (ShapeRegistry::size,
// process-wide). Snapshot the counters before allocating the result object so
// the container itself isn't included in its own report.
inline JitValue _ns_gc_stat(JitValue*, int64_t) {
  auto& gc = _gc_heap();
  // Refcount-seeded: what this collection reclaims (and so which orphaned
  // `drop`s it fires) depends on the refcounts alone, not on stale stack
  // words — the same on every lane, which is the promise docs make for it.
  gc.collect(culebra::gc::Heap::Roots::kRefcounts);
  int64_t live = static_cast<int64_t>(gc.live_count());
  int64_t rc_live = static_cast<int64_t>(gc.rc_live_count());
  int64_t bytes = static_cast<int64_t>(gc.live_bytes());
  int64_t shapes = static_cast<int64_t>(culebra::shape_registry().size());
  auto* obj = culebra_runtime_object_new();
  culebra_runtime_object_set(obj, "live_objects", /*mut=*/false, TAG_LONG,
                             live, 0, 0);
  // Refcounted-only live count (Strings/StringViews excluded). The RC-leak
  // fuzzer measures this so benign traced-only churn under CULEBRA_GC_NEVER
  // (collector off) doesn't read as growth. Under normal GC it equals a
  // subset of live_objects.
  culebra_runtime_object_set(obj, "rc_objects", /*mut=*/false, TAG_LONG,
                             rc_live, 0, 0);
  culebra_runtime_object_set(obj, "heap_bytes", /*mut=*/false, TAG_LONG,
                             bytes, 0, 0);
  culebra_runtime_object_set(obj, "shapes", /*mut=*/false, TAG_LONG, shapes,
                             0, 0);
  return {TAG_OBJECT, reinterpret_cast<int64_t>(obj)};
}

// `GC.refcount(v)` — the live reference count of a heap value, or nil for
// one that carries none (Long, Float, Bool, nil, and the traced-only
// Strings). Every refcounted type keeps the count at offset 0, the same
// invariant the release path relies on (mem.inc.h). Diagnostic: read it as a
// delta, since the call itself is holding a +1 while it answers.
inline JitValue _ns_gc_refcount(JitValue* a, int64_t n) {
  if (n != 1) {
    throw culebra::CulebraError("ArityError",
        "GC.refcount: expected 1 argument (value)");
  }
  if (!_is_refcounted_value(a[0].tag, a[0].data)) return {TAG_NIL, 0};
  return {TAG_LONG, *reinterpret_cast<const int64_t*>(a[0].data)};
}

// Proc. The first-class `Proc.*` value (bare-value calls) and AOT route
// through these trampoline adapters. They receive a positional slab whose
// slots match the NsParamMeta order (kwargs already resolved + defaults
// filled by culebra_runtime_call_with_kwargs); slots past `n` are treated
// as their defaults so a bare positional `p.run([cmd])` (no kwargs) still
// works.
namespace _proc_adapt {
// Read slab[i] when present; otherwise a nil sentinel.
inline JitValue at(JitValue* a, int64_t n, int64_t i) {
  return i < n ? a[i] : JitValue{TAG_NIL, 0};
}
// Optional cwd-style string slot: nil → absent.
inline bool str_slot(JitValue v, std::string& out) {
  if (v.tag == TAG_STRING || v.tag == TAG_STRINGVIEW) {
    out = _culebra_str_view(v.tag, v.data);
    return true;
  }
  return false;
}
// `env` Object slot → name/value pairs. nil → absent. Non-Object or
// non-String values raise TypeError.
inline bool env_slot(JitValue v,
                     std::vector<std::pair<std::string, std::string>>& out,
                     int64_t line, int64_t col) {
  if (v.tag != TAG_OBJECT) return false;
  if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(v.data), out)) {
    throw culebra::CulebraError("TypeError",
        "Proc: env values must be String", line, col);
  }
  return true;
}

// The `share` slot of a positional slab: the parameter of every Proc entry
// point that `inherit_env` follows. Borrows the
// Object; the dispatch releases the slab afterwards. Returns whether anything
// was shared, so the caller knows to hand the impl its env spec.
inline bool share_slot(JitValue sv, std::string_view ctx,
                       std::vector<std::pair<std::string, std::string>>& env,
                       std::vector<int>& fds) {
  if (sv.tag == TAG_NIL) return false;
  JitShareList bufs;
  std::string err = _ns_proc_share_bufs(sv, ctx, bufs);
  if (!err.empty()) culebra::throw_runtime_error_at("TypeError", err, 0, 0);
  _ns_proc_share_apply(bufs, env, fds);
  return true;
}

// The `inherit_env` slot of every Proc entry point. Absent (past the slab's
// end) reads as the `true` default, so an old-shaped call keeps inheriting.
inline bool inherit_env_slot(JitValue v) {
  return !(v.tag == TAG_BOOL && v.data == 0);
}

// The stdin, stdout and stderr slots of Proc.run and Proc.spawn, from slot
// `first` on, with `input` held to them. An absent or nil slot is "pipe".
inline culebra::proc::Stdio stdio_slots(JitValue* a, int64_t n, int64_t first,
                                        const std::string& input,
                                        const char* ctx) {
  std::string words[3] = {"pipe", "pipe", "pipe"};
  for (int64_t k = 0; k < 3; k++) str_slot(at(a, n, first + k), words[k]);
  return _culebra_proc_stdio(words, input, ctx, 0, 0);
}

}  // namespace _proc_adapt

// --- Net ---------------------------------------------------------------------
// Net.connect / listen / udp build handles; Net.resolve returns [String]. The
// defaults restated here (timeout 0, host "0.0.0.0", backlog 0) match the
// canonical interp params — a nil slab slot means the caller omitted it.

inline JitValue _ns_net_connect(JitValue* a, int64_t n) {
  std::string host = _ns_adapt::require_str(a[0], "host");
  auto port = culebra::Port::checked(
      _ns_adapt::require_long(_proc_adapt::at(a, n, 1), "port"), "Net.connect",
      0, 0);
  JitValue tv = _proc_adapt::at(a, n, 2);
  int64_t timeout =
      tv.tag == TAG_NIL ? 0 : _ns_adapt::require_long(tv, "timeout");
  std::string err;
  int64_t id = culebra::net::connect(host, port, timeout, &err);
  if (id < 0) _jit_net_throw("Net.connect", err, 0, 0);
  return _culebra_net_build_socket_handle(id);
}

// Read back the address a fresh listener / UDP socket actually bound, so the
// handle reports the ephemeral port a port-0 bind was given (mirrors the interp
// `_net_bound_addr`).
inline void _ns_net_bound_addr(int64_t id, const char* ctx, std::string& host,
                               int& port) {
  std::string err;
  if (!culebra::net::local_addr(id, host, port, &err)) {
    culebra::net::close_handle(id);
    _jit_net_throw(ctx, err, 0, 0);
  }
}

inline JitValue _ns_net_listen(JitValue* a, int64_t n) {
  auto port = culebra::Port::checked(_ns_adapt::require_long(a[0], "port"),
                                     "Net.listen", 0, 0);
  JitValue hv = _proc_adapt::at(a, n, 1);
  std::string host = hv.tag == TAG_NIL
                         ? std::string("0.0.0.0")
                         : _ns_adapt::require_str(hv, "host");
  JitValue bv = _proc_adapt::at(a, n, 2);
  int64_t backlog =
      bv.tag == TAG_NIL ? 0 : _ns_adapt::require_long(bv, "backlog");
  std::string err;
  int64_t id =
      culebra::net::listen(host, port, static_cast<int>(backlog), &err);
  if (id < 0) _jit_net_throw("Net.listen", err, 0, 0);
  std::string bound_host;
  int bound_port = 0;
  _ns_net_bound_addr(id, "Net.listen", bound_host, bound_port);
  return _culebra_net_build_listener_handle(id, bound_host, bound_port);
}

inline JitValue _ns_net_udp(JitValue* a, int64_t n) {
  JitValue pv = _proc_adapt::at(a, n, 0);
  auto port = pv.tag == TAG_NIL
                  ? culebra::Port::any()
                  : culebra::Port::checked(_ns_adapt::require_long(pv, "port"),
                                           "Net.udp", 0, 0);
  JitValue hv = _proc_adapt::at(a, n, 1);
  std::string host = hv.tag == TAG_NIL
                         ? std::string("0.0.0.0")
                         : _ns_adapt::require_str(hv, "host");
  std::string err;
  int64_t id = culebra::net::udp_open(host, port, &err);
  if (id < 0) _jit_net_throw("Net.udp", err, 0, 0);
  std::string bound_host;
  int bound_port = 0;
  _ns_net_bound_addr(id, "Net.udp", bound_host, bound_port);
  return _culebra_net_build_udp_handle(id, bound_host, bound_port);
}

inline JitValue _ns_net_resolve(JitValue* a, int64_t) {
  std::string host = _ns_adapt::require_str(a[0], "host");
  std::vector<std::string> addrs;
  std::string err;
  if (!culebra::net::resolve(host, addrs, &err))
    _jit_net_throw("Net.resolve", err, 0, 0);
  auto* arr = culebra_runtime_array_new();
  for (const auto& s : addrs) {
    culebra_runtime_array_push(
        arr, TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(s)));
  }
  return {TAG_ARRAY, reinterpret_cast<int64_t>(arr)};
}

inline JitValue _ns_proc_run(JitValue* a, int64_t n) {
  // slab: cmd, cwd, env, input, check, timeout, share, inherit_env, stdin,
  // stdout, stderr
  std::string cwd_str;
  const std::string* cwd = _proc_adapt::str_slot(_proc_adapt::at(a, n, 1),
                                                 cwd_str) ? &cwd_str : nullptr;
  culebra::proc::EnvSpec spec;
  _proc_adapt::env_slot(_proc_adapt::at(a, n, 2), spec.vars, 0, 0);
  std::string input;
  _proc_adapt::str_slot(_proc_adapt::at(a, n, 3), input);
  JitValue chk = _proc_adapt::at(a, n, 4);
  bool check = chk.tag == TAG_BOOL && chk.data != 0;
  JitValue to = _proc_adapt::at(a, n, 5);
  int64_t timeout = to.tag == TAG_LONG ? to.data : 0;
  std::vector<int> fds;
  _proc_adapt::share_slot(_proc_adapt::at(a, n, 6), "Proc.run", spec.vars, fds);
  spec.inherit = _proc_adapt::inherit_env_slot(_proc_adapt::at(a, n, 7));
  auto io = _proc_adapt::stdio_slots(a, n, 8, input, "Proc.run");
  const auto* env = spec.is_default() ? nullptr : &spec;
  return _culebra_proc_run_impl(a[0].tag, a[0].data, cwd, env, input,
                                check, timeout, 0, 0,
                                fds.empty() ? nullptr : &fds, io);
}
inline JitValue _ns_proc_all(JitValue* a, int64_t n) {
  // slab: commands, limit, timeout, fail_fast, retries, share, inherit_env
  JitValue lim = _proc_adapt::at(a, n, 1);
  JitValue to = _proc_adapt::at(a, n, 2);
  JitValue ff = _proc_adapt::at(a, n, 3);
  JitValue rt = _proc_adapt::at(a, n, 4);
  culebra::proc::EnvSpec spec;
  std::vector<int> fds;
  _proc_adapt::share_slot(_proc_adapt::at(a, n, 5), "Proc.all", spec.vars, fds);
  spec.inherit = _proc_adapt::inherit_env_slot(_proc_adapt::at(a, n, 6));
  return _culebra_proc_all_impl(
      a[0].tag, a[0].data, lim.tag == TAG_LONG ? lim.data : 0,
      to.tag == TAG_LONG ? to.data : 0, ff.tag == TAG_BOOL && ff.data != 0,
      rt.tag == TAG_LONG ? rt.data : 0, 0, 0,
      spec.is_default() ? nullptr : &spec,
      fds.empty() ? nullptr : &fds);
}
inline JitValue _ns_proc_race(JitValue* a, int64_t n) {
  // slab: commands, share, inherit_env
  culebra::proc::EnvSpec spec;
  std::vector<int> fds;
  _proc_adapt::share_slot(_proc_adapt::at(a, n, 1), "Proc.race", spec.vars, fds);
  spec.inherit = _proc_adapt::inherit_env_slot(_proc_adapt::at(a, n, 2));
  return _culebra_proc_race_impl(a[0].tag, a[0].data, 0, 0,
                                 spec.is_default() ? nullptr : &spec,
                                 fds.empty() ? nullptr : &fds);
}

// A Dir's method `name`, held (it can replace the field it was read from);
// empty when a field of the name, which shadows the trait's default, is no
// method.
inline JitHeldMethod _jit_dir_method(JitObject* o, const char* name) {
  JitPropIC ic{};
  JitValue m = culebra_runtime_object_get_ic(o, name, &ic, 0, 0);
  return m.tag == TAG_FUNC
             ? JitHeldMethod::hold(reinterpret_cast<JitClosure*>(m.data))
             : JitHeldMethod{};
}

// --- WebSocket handle (an Http server's connection, an Http.ws client, or
// Page.socket) ---------------------------------------------------------------
// send/receive/close/is_open + `iter` for for-in, and (on an owned
// connection) drop to free it. Outside the Http section: the connection is a
// ws::Link (ws_link.h), and a build without Http has the page's.

// Block for the next message, waiting again through a read timeout: both
// `receive()` and for-in mean "the next message", and a timeout is the absence
// of one, not the end. The wait is also where a pending Ctrl+C gets to land.
inline int _ws_receive_blocking(int64_t id, std::string& out) {
  int got;
  while ((got = culebra::ws::receive(id, out)) == -1) {
    culebra::throw_if_interrupted();
  }
  return got;
}

// for-in pull: read the next message; close (or a stale id) ends iteration.
inline void _ws_messages_fast_fn(JitIter* it, bool* done,
                                 int8_t* out_tag, int64_t* out_data) {
  int64_t id = it->v[0].data;
  std::string out;
  if (_ws_receive_blocking(id, out) == 0) { *done = true; return; }
  *done = false;
  *out_tag = TAG_STRING;
  *out_data = reinterpret_cast<int64_t>(_culebra_heap_str(out));
}

// The WsResult variant names, interned once: `Empty` is the common answer in a
// polling loop, so don't retake _intern_str's global lock per call. Same entry
// point compiled `Enum.Variant(...)` calls use, so the instance is
// indistinguishable from a declared one. `kind` is ws::receive's return.
inline JitValue _jit_ws_result(int kind, JitValue* payload) {
  static const char* kEnum = _intern_str("WsResult");
  static const char* kMessage = _intern_str("Message");
  static const char* kEmpty = _intern_str("Empty");
  static const char* kClosed = _intern_str("Closed");
  const char* name = kind == 1 ? kMessage : (kind == -1 ? kEmpty : kClosed);
  return _jit_build_native_variant(name, kEnum, payload);
}

// A WebSocket: the id of its ws::Link. A client's or the page's handle owns
// the connection (its `drop` frees it); a server handler's does not, the
// server closes it when the handler returns.
inline void _jit_ws_fill(JitObject* meta);
inline void _jit_ws_owned_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kWsOwnedHandle{"WebSocket", _jit_ws_owned_fill};
inline constexpr JitIdHandleSpec kWsBorrowedHandle{"WebSocket", _jit_ws_fill};

inline int64_t _jit_ws_id(JitValue self) {
  return _jit_id_handle(self, {&kWsOwnedHandle, &kWsBorrowedHandle}, "WebSocket").id;
}

inline void _jit_ws_send(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t n,
                                        JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_ws_id(self);
  auto sv = _jit_handle_req_string(n, args, 0, "data");
  bool ok = culebra::ws::send(id, sv.data(), sv.size());
  { *__ret = {TAG_BOOL, ok ? 1 : 0}; return; }
}
inline void _jit_ws_receive(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                           JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_ws_id(self);
  std::string out;
  int got = _ws_receive_blocking(id, out);
  if (got == 0) { *__ret = {TAG_NIL, 0}; return; }  // nil = closed
  { *__ret = {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(out))}; return; }
}
// Non-blocking counterpart, the shape Channel.try_recv settled on: nil cannot
// mean "a message", "nothing yet" and "closed" at once.
inline void _jit_ws_try_receive(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                               JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_ws_id(self);
  std::string out;
  int got = culebra::ws::receive(id, out);
  if (got != 1) { *__ret = _jit_ws_result(got, nullptr); return; }
  JitValue msg{TAG_STRING,
               reinterpret_cast<int64_t>(_culebra_heap_str(out))};
  { *__ret = _jit_ws_result(got, &msg); return; }
}
inline void _jit_ws_set_timeout(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  const int64_t ms = _jit_handle_req_long(n, args, 0, "ms");
  culebra::ws::set_timeout(_jit_ws_id(self), ms);
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_ws_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                         JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::ws::close(
      _jit_ws_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}
inline void _jit_ws_is_open(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                           JitValue*) {
  JitValue self{self_tag, self_data};
  bool open = culebra::ws::is_open(
      _jit_ws_id(self));
  { *__ret = {TAG_BOOL, open ? 1 : 0}; return; }
}
inline void _jit_ws_iter(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                        JitValue*) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_ws_id(self);
  auto* it = _iter_wrap_source<&_ws_messages_fast_fn>({{TAG_LONG, id}});
  { *__ret = {TAG_OBJECT, reinterpret_cast<int64_t>(it)}; return; }
}
inline void _jit_ws_drop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data, int64_t,
                                        JitValue*) {
  JitValue self{self_tag, self_data};
  // An owned handle's drop (a client's, the page's): close + free the
  // connection. A server handler's has none (the trampoline frees it).
  culebra::ws::remove(
      _jit_ws_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

// The methods both kinds share.
inline void _jit_ws_fill(JitObject* meta) {
  static const JitParamMeta* send_meta =
      _jit_make_handle_meta({"data"}, {false});
  static const JitParamMeta* ms_meta = _jit_make_handle_meta({"ms"}, {false});
  _jit_handle_bind_method(meta, "send", _jit_native<_jit_ws_send>, 1, send_meta);
  _jit_handle_bind_method(meta, "receive", _jit_native<_jit_ws_receive>, 0);
  _jit_handle_bind_method(meta, "try_receive", _jit_native<_jit_ws_try_receive>, 0);
  _jit_handle_bind_method(meta, "set_timeout", _jit_native<_jit_ws_set_timeout>, 1, ms_meta);
  _jit_handle_bind_method(meta, "close", _jit_native<_jit_ws_close>, 0);
  _jit_handle_bind_method(meta, "is_open", _jit_native<_jit_ws_is_open>, 0);
  _jit_handle_bind_method(meta, "iter", _jit_native<_jit_ws_iter>, 0);
}
inline void _jit_ws_owned_fill(JitObject* meta) {
  _jit_ws_fill(meta);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_ws_drop>, 0);
}

inline JitValue _jit_make_ws_handle(int64_t ws_id, bool owns) {
  return _jit_make_id_handle(owns ? kWsOwnedHandle : kWsBorrowedHandle, ws_id);
}

// Page.socket(): the page this program runs in, as a WebSocket the program
// owns. Only a page in a browser runs one (ws::page_link).
inline JitValue _ns_page_socket(JitValue*, int64_t) {
  std::string err;
  auto link = culebra::ws::page_link(err);
  if (!link)
    throw culebra::CulebraError("IOError", "Page.socket: " + err, 0, 0);
  return _jit_make_ws_handle(culebra::ws::add(std::move(link)), true);
}

#if defined(CULEBRA_HTTP_ENABLED)
namespace _http_adapt {
// Fill `headers`/`timeout`/`follow_redirects`/`params` from the slab into
// `req`. Layout from `base`: headers, timeout, follow_redirects, into (read by
// the caller — needs streaming state), params. A non-Object/non-nil headers or
// params value, or a non-String value within them, is a TypeError.
inline void common(JitValue* a, int64_t n, int base,
                   culebra::http::HttpRequest& req, const char* ctx) {
  JitValue h = _proc_adapt::at(a, n, base);
  if (h.tag == TAG_OBJECT) {
    if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(h.data),
                              req.headers)) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: header values must be String", ctx), 0, 0);
    }
  } else if (h.tag != TAG_NIL) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: headers must be an Object of String", ctx), 0, 0);
  }
  JitValue to = _proc_adapt::at(a, n, base + 1);
  // interp reads timeout via the strict Value::to_long(): a present non-Long
  // (Float/String) raises `expected Long, got <T>` rather than silently
  // coercing to 0. Nil is "absent" here — the positional trampoline pads
  // missing optional slots with nil, so nil must stay equivalent to the
  // default 0. (0/0 → backfilled to the call site.)
  if (to.tag != TAG_LONG && to.tag != TAG_NIL) {
    culebra::throw_type_mismatch("Long", _culebra_tag_name(to.tag), 0, 0);
  }
  req.timeout_sec = (to.tag == TAG_LONG && to.data > 0) ? to.data : 0;
  JitValue fr = _proc_adapt::at(a, n, base + 2);
  // interp reads follow_redirects via the strict Value::to_bool() (default
  // true): Bool/Long/Float are truthy, anything else raises `expected Bool,
  // Long, or Float, got <T>`. Nil is "absent" → the default true (the
  // positional trampoline pads missing optional slots with nil). Don't use the
  // releasing _extract_bool helper — the slab owns `fr` and frees it later.
  if (fr.tag == TAG_NIL) {
    req.follow_redirects = true;
  } else if (fr.tag == TAG_BOOL || fr.tag == TAG_LONG) {
    req.follow_redirects = fr.data != 0;
  } else if (fr.tag == TAG_FLOAT) {
    req.follow_redirects = _culebra_float_to_double(fr.data) != 0.0;
  } else {
    culebra::throw_type_mismatch("Bool, Long, or Float",
                                 _culebra_tag_name(fr.tag), 0, 0);
  }
  JitValue p = _proc_adapt::at(a, n, base + 4);  // base+3 is `into` (caller)
  if (p.tag == TAG_OBJECT) {
    if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(p.data),
                              req.params)) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: param values must be String", ctx), 0, 0);
    }
  } else if (p.tag != TAG_NIL) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: params must be an Object of String", ctx), 0, 0);
  }
}
}  // namespace _http_adapt

// get/delete/head — slab: url, headers, timeout, follow_redirects, into,
// params, events.
inline JitValue _ns_http_bodyless(JitValue* a, int64_t n,
                                  culebra::HttpMethod method, const char* ctx) {
  culebra::http::HttpRequest req;
  req.method = std::move(method);
  req.url = _ns_adapt::require_sv(a[0], "url");
  _http_adapt::common(a, n, 1, req, ctx);
  JitHttpSink st;
  _http_setup_sink(_proc_adapt::at(a, n, 4), _proc_adapt::at(a, n, 6), req,
                   st, ctx);
  return _http_run(req, st, ctx);
}
inline JitValue _ns_http_get(JitValue* a, int64_t n) {
  return _ns_http_bodyless(a, n, culebra::HttpMethod::get(), "Http.get");
}
inline JitValue _ns_http_delete(JitValue* a, int64_t n) {
  return _ns_http_bodyless(a, n, culebra::HttpMethod::del(), "Http.delete");
}
inline JitValue _ns_http_head(JitValue* a, int64_t n) {
  return _ns_http_bodyless(a, n, culebra::HttpMethod::head(), "Http.head");
}

// post/put — slab: url, body, content_type, headers, timeout,
// follow_redirects, into, params, json, form, files, events.
inline JitValue _ns_http_withbody(JitValue* a, int64_t n,
                                  culebra::HttpMethod method, const char* ctx) {
  culebra::http::HttpRequest req;
  req.method = std::move(method);
  req.url = _ns_adapt::require_sv(a[0], "url");
  _http_adapt::common(a, n, 3, req, ctx);
  JitHttpSink st;
  _http_setup_body(_proc_adapt::at(a, n, 1), _proc_adapt::at(a, n, 8),
                   _proc_adapt::at(a, n, 9), _proc_adapt::at(a, n, 10),
                   _proc_adapt::at(a, n, 2), req, st, ctx);
  _http_setup_sink(_proc_adapt::at(a, n, 6), _proc_adapt::at(a, n, 11), req,
                   st, ctx);
  return _http_run(req, st, ctx);
}
inline JitValue _ns_http_post(JitValue* a, int64_t n) {
  return _ns_http_withbody(a, n, culebra::HttpMethod::post(), "Http.post");
}
inline JitValue _ns_http_put(JitValue* a, int64_t n) {
  return _ns_http_withbody(a, n, culebra::HttpMethod::put(), "Http.put");
}

// request — slab: method, url, body, content_type, headers, timeout,
// follow_redirects, into, params, json, form, files, events.
inline JitValue _ns_http_request(JitValue* a, int64_t n) {
  culebra::http::HttpRequest req;
  req.method = culebra::HttpMethod::checked(
      _ns_adapt::require_sv(a[0], "method"), "Http.request", 0, 0);
  req.url = _ns_adapt::require_sv(a[1], "url");
  _http_adapt::common(a, n, 4, req, "Http.request");
  JitHttpSink st;
  _http_setup_body(_proc_adapt::at(a, n, 2), _proc_adapt::at(a, n, 9),
                   _proc_adapt::at(a, n, 10), _proc_adapt::at(a, n, 11),
                   _proc_adapt::at(a, n, 3), req, st, "Http.request");
  _http_setup_sink(_proc_adapt::at(a, n, 7), _proc_adapt::at(a, n, 12), req,
                   st, "Http.request");
  return _http_run(req, st, "Http.request");
}

// sse — slab: url, on_event, headers, timeout, follow_redirects. A GET read
// as an event stream: Http.get(url, events: on_event). common() at base 2 reads
// headers@2/timeout@3/follow@4 (its params@base+4 lands out of slab → nil).
inline JitValue _ns_http_sse(JitValue* a, int64_t n) {
  const char* ctx = "Http.sse";
  culebra::http::HttpRequest req;  // GET, the HttpRequest default
  req.url = _ns_adapt::require_sv(a[0], "url");
  auto* cb = _ns_adapt::require_func(a[1], "on_event");  // a typed param
  _http_adapt::common(a, n, 2, req, ctx);
  JitHttpSink st;
  _http_setup_events(cb, req, st);
  return _http_run(req, st, ctx);
}

// --- Http.client persistent-client handle (JIT) ---
// Methods take a base-url-relative path
// (no per-request timeout/follow), reuse the client's connection, and layer its
// default headers under each request.
inline void _jit_http_client_fill(JitObject* h);
inline constexpr JitIdHandleSpec kHttpClientHandle{"Http.client", _jit_http_client_fill};

inline int64_t _jit_http_client_id(JitValue self) {
  return _jit_id_of(self, kHttpClientHandle);
}

// Parse an Object-of-String slab value (headers/params) into `out`.
inline void _jit_http_client_strobj(JitValue v, culebra::http::HeaderList& out,
                                    const char* ctx, const char* container,
                                    const char* valueword) {
  if (v.tag == TAG_NIL) return;
  if (v.tag != TAG_OBJECT) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: {} must be an Object of String", ctx, container), 0, 0);
  }
  if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(v.data), out)) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: {} values must be String", ctx, valueword), 0, 0);
  }
}

inline JitValue _jit_http_client_bodyless(JitValue self, int64_t n,
                                          JitValue* args,
                                          culebra::HttpMethod method,
                                          const char* ctx) {
  int64_t id = _jit_http_client_id(self);
  auto path = _jit_handle_req_string(n, args, 0, "path");
  auto at = [&](size_t i) {
    return _jit_file_arg_present(n, args, i) ? args[i] : JitValue{TAG_NIL, 0};
  };
  return _jit_at_call_site([&] {
    culebra::http::HttpRequest req;
    req.method = std::move(method);
    req.url = std::string(path);
    _jit_http_client_strobj(at(1), req.headers, ctx, "headers", "header");
    _jit_http_client_strobj(at(2), req.params, ctx, "params", "param");
    JitHttpSink st;
    _http_setup_sink(at(3), at(4), req, st, ctx);
    return _http_run_client(id, req, st, ctx);
  });
}

inline JitValue _jit_http_client_withbody(JitValue self, int64_t n,
                                          JitValue* args,
                                          culebra::HttpMethod method,
                                          const char* ctx) {
  int64_t id = _jit_http_client_id(self);
  auto path = _jit_handle_req_string(n, args, 0, "path");
  auto at = [&](size_t i) {
    return _jit_file_arg_present(n, args, i) ? args[i] : JitValue{TAG_NIL, 0};
  };
  return _jit_at_call_site([&] {
    culebra::http::HttpRequest req;
    req.method = std::move(method);
    req.url = std::string(path);
    _jit_http_client_strobj(at(3), req.headers, ctx, "headers", "header");
    _jit_http_client_strobj(at(4), req.params, ctx, "params", "param");
    JitHttpSink st;
    _http_setup_body(at(1), at(6), at(7), at(8), at(2), req, st, ctx);
    _http_setup_sink(at(5), at(9), req, st, ctx);
    return _http_run_client(id, req, st, ctx);
  });
}

inline void _jit_http_client_get(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_client_bodyless(self, n, args, culebra::HttpMethod::get(), "client.get"); return; }
}
inline void _jit_http_client_delete(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_client_bodyless(self, n, args, culebra::HttpMethod::del(), "client.delete"); return; }
}
inline void _jit_http_client_head(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                 int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_client_bodyless(self, n, args, culebra::HttpMethod::head(), "client.head"); return; }
}
inline void _jit_http_client_post(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                 int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_client_withbody(self, n, args, culebra::HttpMethod::post(), "client.post"); return; }
}
inline void _jit_http_client_put(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_client_withbody(self, n, args, culebra::HttpMethod::put(), "client.put"); return; }
}
inline void _jit_http_client_request(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                    int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_http_client_id(self);
  auto method = _jit_handle_req_string(n, args, 0, "method");
  auto path = _jit_handle_req_string(n, args, 1, "path");
  auto at = [&](size_t i) {
    return _jit_file_arg_present(n, args, i) ? args[i] : JitValue{TAG_NIL, 0};
  };
  *__ret = _jit_at_call_site([&] {
    culebra::http::HttpRequest req;
    req.method = culebra::HttpMethod::checked(method, "client.request", 0, 0);
    req.url = std::string(path);
    _jit_http_client_strobj(at(4), req.headers, "client.request", "headers",
                            "header");
    _jit_http_client_strobj(at(5), req.params, "client.request", "params",
                            "param");
    JitHttpSink st;
    _http_setup_body(at(2), at(7), at(8), at(9), at(3), req, st,
                     "client.request");
    _http_setup_sink(at(6), at(10), req, st, "client.request");
    return _http_run_client(id, req, st, "client.request");
  });
}
inline void _jit_http_client_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  if (!culebra::http::http_client_close(_jit_http_client_id(self))) {
    throw culebra::CulebraError(
        "ValueError",
        "Http.client: cannot close a client while one of its requests is running",
        _jit_thread.call_line, _jit_thread.call_col);
  }
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_http_client_fill(JitObject* h) {
  static const JitParamMeta* bodyless_meta = _jit_make_handle_meta(
      {"path", "headers", "params", "into", "events"},
      {false, true, true, true, true});
  static const JitParamMeta* withbody_meta = _jit_make_handle_meta(
      {"path", "body", "content_type", "headers", "params", "into", "json",
       "form", "files", "events"},
      {false, true, true, true, true, true, true, true, true, true});
  static const JitParamMeta* request_meta = _jit_make_handle_meta(
      {"method", "path", "body", "content_type", "headers", "params", "into",
       "json", "form", "files", "events"},
      {false, false, true, true, true, true, true, true, true, true, true});
  _jit_handle_bind_method(h, "get", _jit_native<_jit_http_client_get>, 1, bodyless_meta);
  _jit_handle_bind_method(h, "delete", _jit_native<_jit_http_client_delete>, 1,
                          bodyless_meta);
  _jit_handle_bind_method(h, "head", _jit_native<_jit_http_client_head>, 1, bodyless_meta);
  _jit_handle_bind_method(h, "post", _jit_native<_jit_http_client_post>, 1, withbody_meta);
  _jit_handle_bind_method(h, "put", _jit_native<_jit_http_client_put>, 1, withbody_meta);
  _jit_handle_bind_method(h, "request", _jit_native<_jit_http_client_request>, 2,
                          request_meta);
  _jit_handle_bind_method(h, "close", _jit_native<_jit_http_client_close>, 0);
  _jit_handle_bind_method(h, culebra::kDropHook, _jit_native<_jit_http_client_close>, 0);
}

inline JitValue _culebra_http_build_client_handle(int64_t id) {
  return _jit_make_id_handle(kHttpClientHandle, id);
}

// Http.client(base_url, headers=nil, timeout=0, follow_redirects=true) → handle.
inline JitValue _ns_http_client(JitValue* a, int64_t n) {
  const char* ctx = "Http.client";
  std::string base_url = _ns_adapt::require_str(a[0], "base_url");
  culebra::http::HeaderList headers;
  JitValue h = _proc_adapt::at(a, n, 1);
  if (h.tag == TAG_OBJECT) {
    if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(h.data), headers)) {
      throw culebra::CulebraError("TypeError",
          culebra::format("{}: header values must be String", ctx), 0, 0);
    }
  } else if (h.tag != TAG_NIL) {
    throw culebra::CulebraError("TypeError",
        culebra::format("{}: headers must be an Object of String", ctx), 0, 0);
  }
  JitValue to = _proc_adapt::at(a, n, 2);
  if (to.tag != TAG_LONG && to.tag != TAG_NIL) {
    culebra::throw_type_mismatch("Long", _culebra_tag_name(to.tag), 0, 0);
  }
  int64_t timeout = (to.tag == TAG_LONG && to.data > 0) ? to.data : 0;
  JitValue fr = _proc_adapt::at(a, n, 3);
  bool follow;
  if (fr.tag == TAG_NIL) {
    follow = true;
  } else if (fr.tag == TAG_BOOL || fr.tag == TAG_LONG) {
    follow = fr.data != 0;
  } else if (fr.tag == TAG_FLOAT) {
    follow = _culebra_float_to_double(fr.data) != 0.0;
  } else {
    culebra::throw_type_mismatch("Bool, Long, or Float",
                                 _culebra_tag_name(fr.tag), 0, 0);
  }
  std::string err;
  int64_t id = culebra::http::http_client_open(base_url, std::move(headers),
                                               timeout, follow, err);
  if (id < 0) {
    throw culebra::CulebraError("HttpError",
        culebra::format("{}: {}", ctx, err), 0, 0);
  }
  return _culebra_http_build_client_handle(id);
}

// --- Http.server handle (JIT) ---
// v0 single-threaded: handlers run on
// the listen thread (where this runtime lives), so the trampoline calls the
// handler closure directly via _culebra_invoke1. The handle owns a +1 on the
// route handler closure for the server's lifetime (released when the server is
// closed, via the shared_ptr holder captured in the RouteHandler).

// Build the `req` Object from a neutral server request (mirrors interp
// http_request_to_object): method/path/body Strings + headers/query/params
// Objects of String.
inline JitObject* _jit_http_request_to_object(
    const culebra::http::ServerRequest& q) {
  auto* o = culebra_runtime_object_new();
  culebra_runtime_object_set(o, "method", false, TAG_STRING,
      reinterpret_cast<int64_t>(_culebra_heap_str(q.method)), 0, 0);
  culebra_runtime_object_set(o, "path", false, TAG_STRING,
      reinterpret_cast<int64_t>(_culebra_heap_str(q.path)), 0, 0);
  culebra_runtime_object_set(o, "body", false, TAG_STRING,
      reinterpret_cast<int64_t>(_culebra_heap_str(q.body)), 0, 0);
  // The client chooses these names, so each map is a dictionary from the
  // start: a name it makes up takes no Shape, which would outlive the request.
  auto to_object = [](const culebra::http::HeaderViews& m) {
    auto* obj = culebra_runtime_object_new();
    if (!m.empty()) obj->become_dict();
    for (const auto& [k, v] : m)
      _jit_object_set_keyed(obj, k, false, TAG_STRING,
                            reinterpret_cast<int64_t>(_culebra_heap_str(v)),
                            0, 0);
    return obj;
  };
  culebra_runtime_object_set(o, "headers", false, TAG_OBJECT,
      reinterpret_cast<int64_t>(to_object(q.headers)), 0, 0);
  culebra_runtime_object_set(o, "query", false, TAG_OBJECT,
      reinterpret_cast<int64_t>(to_object(q.params)), 0, 0);
  culebra_runtime_object_set(o, "params", false, TAG_OBJECT,
      reinterpret_cast<int64_t>(to_object(q.path_params)), 0, 0);
  return o;
}

// Apply a response Object's status/content_type/headers to `res` and return the
// resolved content_type (mirrors interp http_apply_response_meta). Shared by the
// buffered path (_jit_http_apply_response) and the streaming path
// (_jit_http_try_stream_response). A present, non-nil field of the wrong type is
// a TypeError — caught by the trampoline as a 500 — not a silently-defaulted
// value (interp reads these via to_long / to_string_view, same rejection).
inline std::string _jit_http_apply_response_meta(
    JitObject* o, culebra::http::ServerResponse& res) {
  int64_t status = 200;
  size_t si = o->find_slot("status");
  if (si != static_cast<size_t>(-1) && o->slots[si].value.tag != TAG_NIL) {
    JitValue v = o->slots[si].value;
    if (v.tag != TAG_LONG)
      culebra::throw_type_mismatch("Long", _culebra_tag_name(v.tag), 0, 0);
    status = v.data;
  }
  culebra::http::http_res_set_status(res, static_cast<int>(status));
  std::string content_type = "text/plain";
  size_t ci = o->find_slot("content_type");
  if (ci != static_cast<size_t>(-1) && o->slots[ci].value.tag != TAG_NIL) {
    JitValue v = o->slots[ci].value;
    if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW)
      culebra::throw_type_mismatch("String", _culebra_tag_name(v.tag), 0, 0);
    content_type = std::string(_culebra_str_view(v.tag, v.data));
  }
  size_t hi = o->find_slot("headers");
  if (hi != static_cast<size_t>(-1) && o->slots[hi].value.tag == TAG_OBJECT) {
    auto* h = reinterpret_cast<JitObject*>(o->slots[hi].value.data);
    if (h->shape) {
      // Set incrementally and throw on the first non-String value, matching
      // interp's `res.set_header(k, val.to_string_view())` loop.
      for (size_t k = 0; k < h->prop_size(); k++) {
        JitValue v = h->slots[k].value;
        if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW)
          culebra::throw_type_mismatch("String", _culebra_tag_name(v.tag), 0, 0);
        culebra::http::http_res_set_header(
            res, std::string(h->prop_name(k)),
            std::string(_culebra_str_view(v.tag, v.data)));
      }
    }
  }
  return content_type;
}

// Apply a handler's return value to the response (mirrors interp
// http_apply_response): String → 200 text/plain; Object → status/body/
// headers/content_type with defaults; nil → 200 empty; else TypeError.
inline void _jit_http_apply_response(JitValue ret,
                                     culebra::http::ServerResponse& res) {
  if (ret.tag == TAG_NIL) {
    culebra::http::http_res_set_status(res, 200);
    return;
  }
  if (ret.tag == TAG_STRING || ret.tag == TAG_STRINGVIEW) {
    culebra::http::http_res_set_status(res, 200);
    culebra::http::http_res_set_content(
        res, std::string(_culebra_str_view(ret.tag, ret.data)), "text/plain");
    return;
  }
  if (ret.tag == TAG_OBJECT) {
    auto* o = reinterpret_cast<JitObject*>(ret.data);
    std::string content_type = _jit_http_apply_response_meta(o, res);
    std::string body;
    size_t bi = o->find_slot("body");
    if (bi != static_cast<size_t>(-1) && o->slots[bi].value.tag != TAG_NIL) {
      JitValue v = o->slots[bi].value;
      if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW)
        culebra::throw_type_mismatch("String", _culebra_tag_name(v.tag), 0, 0);
      body = std::string(_culebra_str_view(v.tag, v.data));
    }
    culebra::http::http_res_set_content(res, std::move(body), content_type);
    return;
  }
  throw culebra::CulebraError(
      "TypeError",
      "Http.server: handler must return a String, an Object, or nil", 0, 0);
}

// A response stream's sink: the id of its body sink in the Http table.
inline void _jit_http_sink_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kHttpSinkHandle{"Http.sink", _jit_http_sink_fill};

// sink.write(chunk) for a streaming response. Returns Bool (false if the client
// has gone away or the sink has been invalidated).
inline void _jit_http_sink_write(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  int64_t sid = _jit_id_of({self_tag, self_data}, kHttpSinkHandle);
  auto sv = _jit_handle_req_string(n, args, 0, "data");
  bool ok = culebra::http::http_sink_write(sid, sv.data(), sv.size());
  { *__ret = {TAG_BOOL, ok ? 1 : 0}; return; }
}
inline void _jit_http_sink_fill(JitObject* meta) {
  static const JitParamMeta* write_meta =
      _jit_make_handle_meta({"data"}, {false});
  _jit_handle_bind_method(meta, "write", _jit_native<_jit_http_sink_write>, 1, write_meta);
}


// If `ret` is an Object carrying a
// `stream` Function, wire a chunked response (same status/content_type/headers
// fields, same order, same TypeError messages as _jit_http_apply_response) and
// return true; the caller then skips _jit_http_apply_response. body + stream is
// a TypeError. A mid-stream exception aborts the connection.
inline bool _jit_http_try_stream_response(JitValue ret,
                                          culebra::http::ServerResponse& res) {
  if (ret.tag != TAG_OBJECT) return false;
  auto* o = reinterpret_cast<JitObject*>(ret.data);
  size_t sti = o->find_slot("stream");
  if (sti == static_cast<size_t>(-1) || o->slots[sti].value.tag == TAG_NIL)
    return false;
  JitValue stream_v = o->slots[sti].value;
  if (stream_v.tag != TAG_FUNC)
    throw culebra::CulebraError(
        "TypeError", "Http.server: response stream must be a Function", 0, 0);
  size_t bi = o->find_slot("body");
  if (bi != static_cast<size_t>(-1) && o->slots[bi].value.tag != TAG_NIL)
    throw culebra::CulebraError(
        "TypeError", "Http.server: response cannot set both body and stream", 0,
        0);
  std::string content_type = _jit_http_apply_response_meta(o, res);
  // The provider runs after this returns (same worker thread, same response
  // write), and is dropped by httplib whether or not it ever ran.
  auto keep = _jit_keep_closure(stream_v);
  culebra::http::http_res_set_stream(
      res, content_type, [keep](int64_t sink_id) -> bool {
        auto* cls = keep.get();
        try {
          JitValue sink = _jit_make_id_handle(kHttpSinkHandle, sink_id);
          JitValue r = culebra_runtime_call_from_host([&] {
            return _culebra_invoke1(cls, sink);  // consumes sink's +1
          });
          _culebra_value_release_impl(r.tag, r.data);
          return true;
        } catch (...) {
          // thrown value: none arrives; call_from_host above makes one an
          // error. A stream whose producer fails ends there.
          return false;
        }
      });
  return true;
}

// A route recorded on a server, installed at serve, when the worker count --
// and so whether handlers must be Sendable -- is known. `handler` is a +1.
struct JitRouteRecord {
  std::string method;
  std::string pattern;
  JitValue handler;
};

// An Http.server handle's C++ half: the server's id and its recorded routes,
// each handler an edge of the handle (a handler that reaches its own server
// leaves the two garbage together). Only serve reads the handlers, to send
// them to the workers, which run their own copies; close lets them go.
struct JitHttpServer final : JitHandle {
  const int64_t id;
  bool open = true;
  std::vector<JitRouteRecord> routes;
  explicit JitHttpServer(int64_t i) : JitHandle(Kind::HttpServer), id(i) {}
  std::string show() const override {
    return open ? "[Http.server]" : "[closed Http.server]";
  }
  bool same(const JitHandle&) const override { return false; }
  void each_value(Visit visit, void* ctx) override {
    for (auto& r : routes) visit(ctx, r.handler);
  }
};

inline JitHttpServer* _jit_self_http_server(JitValue self) {
  return _jit_self_handle<JitHttpServer>(self, JitHandle::Kind::HttpServer,
                                         "Http.server handle");
}
inline int64_t _jit_http_server_id(JitValue self) {
  return _jit_self_http_server(self)->id;
}
// Per-worker deserialized handlers for a concurrent server (workers > 1): each
// worker thread rebuilds the handlers onto its own heap here.
inline thread_local std::vector<JitValue> g_jit_srv_w_handlers;

// Records `value` (a handler, or a Dir sent like one) on the server `self`;
// returns its index, which is also where each worker finds its copy in
// g_jit_srv_w_handlers.
inline size_t _jit_http_server_record(JitValue self, std::string method,
                                      std::string pattern, JitValue value) {
  auto& recs = _jit_self_http_server(self)->routes;
  culebra_runtime_value_retain(value.tag, value.data);
  recs.push_back({std::move(method), std::move(pattern), value});
  return recs.size() - 1;
}

// A Dir of the program's own, served by srv.static. It is recorded with the
// routes (method "STATIC") and so sent and rebuilt per worker like a handler;
// each worker reads its own copy, g_jit_srv_w_handlers[index], through the
// copy's methods. A throw from them answers 500, as a handler's does.
struct _JitWorkerDir : culebra::Dir {
  size_t index;
  explicit _JitWorkerDir(size_t i) : index(i) {}
  // `dir.name(path)`, owned.
  JitValue call(const char* name, std::string_view path) const {
    JitValue d = g_jit_srv_w_handlers[index];
    auto method = _jit_dir_method(reinterpret_cast<JitObject*>(d.data), name);
    if (!method)
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("server.static: the Dir's {} is not a method", name),
          0, 0);
    JitOwnedVal p(_ns_adapt::str(path));
    return culebra_runtime_call_from_host([&] {
      return _culebra_invoke_method1(method, d, p.borrow());
    });
  }
  bool ask(const char* name, std::string_view path) const {
    JitOwnedVal r(call(name, path));
    return r.borrow().tag == TAG_BOOL && r.borrow().data;
  }
  bool is_file(std::string_view path) const override {
    return ask("is_file", path);
  }
  bool is_dir(std::string_view path) const override {
    return ask("is_dir", path);
  }
  bool read(std::string_view path, std::string& out) const override {
    if (!is_file(path)) return false;
    JitOwnedVal r(call("read", path));
    JitValue v = r.borrow();
    if (v.tag != TAG_STRING && v.tag != TAG_STRINGVIEW)
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("server.static: the Dir's read('{}') returned {}, not String",
                          path, culebra_runtime_type_of(v.tag)),
          0, 0);
    out.assign(_culebra_str_view(v.tag, v.data));
    return true;
  }
  bool list_dir(std::string_view path,
                std::vector<std::string>& out) const override {
    if (!is_dir(path)) return false;
    JitOwnedVal r(call("list_dir", path));
    JitValue v = r.borrow();
    out.clear();
    if (v.tag != TAG_ARRAY) return false;
    auto* arr = reinterpret_cast<JitArray*>(v.data);
    for (size_t i = 0; i < arr->size; i++)
      if (arr->items[i].tag == TAG_STRING ||
          arr->items[i].tag == TAG_STRINGVIEW)
        out.emplace_back(_culebra_str_view(arr->items[i].tag, arr->items[i].data));
    return true;
  }
  bool size(std::string_view path, std::uintmax_t& out) const override {
    if (!is_file(path)) return false;
    JitOwnedVal r(call("size", path));
    if (r.borrow().tag != TAG_LONG) return false;
    out = static_cast<std::uintmax_t>(r.borrow().data);
    return true;
  }
};

inline JitValue _jit_http_server_route(JitValue self, int64_t n, JitValue* args,
                                       const char* method) {
  auto pattern = _jit_handle_req_string(n, args, 0, "pattern");
  if (!_jit_file_arg_present(n, args, 1)) _jit_file_missing_arg("handler");
  if (args[1].tag != TAG_FUNC)
    _jit_file_param_type_error("handler", "Function", 1);
  _jit_http_server_record(self, method, std::string(pattern), args[1]);
  culebra_runtime_value_retain(self.tag, self.data);  // chainable return (+1)
  return self;
}

inline void _jit_http_server_get(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "GET"); return; }
}
inline void _jit_http_server_post(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                 int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "POST"); return; }
}
inline void _jit_http_server_put(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "PUT"); return; }
}
inline void _jit_http_server_delete(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "DELETE"); return; }
}
inline void _jit_http_server_patch(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "PATCH"); return; }
}
inline void _jit_http_server_options(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                    int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "OPTIONS"); return; }
}
inline void _jit_http_server_ws(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_route(self, n, args, "WS"); return; }
}

// A Dir module instance as a C++ Dir that holds no Culebra value, or null for
// any other object (defined with the _Dir natives below).
inline std::unique_ptr<culebra::Dir> _dir_rebuild(JitObject* o);

inline void _jit_http_server_static(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t id = _jit_http_server_id(self);
  std::string mount(_jit_handle_req_string(n, args, 0, "mount"));
  if (!_jit_file_arg_present(n, args, 1)) _jit_file_missing_arg("dir");
  *__ret = _jit_at_call_site([&] {
    std::string err;
    // dir is a String path (live disk via mount point) or a Dir. One of the
    // Dir module's, known by its class (JitSpecialTable::dir_kind), is
    // rebuilt from its fields as a C++ Dir the server owns, so no Culebra
    // value reaches the server's threads.
    auto bad_dir = [] {
      throw culebra::CulebraError(
          "TypeError", "server.static: dir must be a String path or a Dir", 0,
          0);
    };
    if (args[1].tag == TAG_OBJECT) {
      std::unique_ptr<culebra::Dir> dir =
          _dir_rebuild(reinterpret_cast<JitObject*>(args[1].data));
      if (!dir) {
        // A Dir of the program's own: sent to the workers with the routes
        // (retained and pinned as a handler is), read there.
        if (!_culebra_value_matches_type(args[1].tag, args[1].data, "Dir"))
          bad_dir();
        dir = std::make_unique<_JitWorkerDir>(
            _jit_http_server_record(self, "STATIC", mount, args[1]));
      }
      culebra::http::http_server_serve_dir(id, mount, std::move(dir), err);
    } else if (args[1].tag == TAG_STRING || args[1].tag == TAG_STRINGVIEW) {
      culebra::http::http_server_static(
          id, mount, std::string(_culebra_str_view(args[1].tag, args[1].data)),
          err);
    } else {
      bad_dir();
    }
    if (!err.empty())
      throw culebra::CulebraError("HttpError",
                                  culebra::format("server.static: {}", err), 0, 0);
    culebra_runtime_value_retain(self.tag, self.data);  // chainable return (+1)
    return self;
  });
}

// Register the recorded routes and serve. Handlers always run on a worker pool
// (serialized once here, rebuilt per worker — so they must be Sendable); the
// accept loop never runs a handler. `async` selects background vs blocking serve.
inline JitValue _jit_http_server_do_serve(JitValue self, int64_t workers,
                                          bool async, const char* ctx) {
  auto* srv = _jit_self_http_server(self);
  int64_t id = srv->id;
  std::string err;
  // Reject an unservable handle before installing any route trampoline, so a
  // rejected serve() leaves the handle exactly as it was.
  if (!culebra::http::http_server_serve_ready(id, err))
    throw culebra::CulebraError("HttpError", culebra::format("{}: {}", ctx, err), 0,
                                0);
  const auto& recs = srv->routes;
  {
    // One message, so the routes share a worker's copy of what they hold.
    auto snodes = std::make_shared<std::vector<sendable::SendNode>>();
    JitSerCtx sc;
    for (const auto& rec : recs) {
      try {
        snodes->push_back(jit_serialize(rec.handler, sc));
      } catch (culebra::CulebraError& e) {
        throw culebra::CulebraError(
            "SendError",
            rec.method == "STATIC"
                ? culebra::format("{}: the Dir served at {} is not Sendable: {}",
                                  ctx, rec.pattern, e.what())
                : culebra::format("{}: handler for {} {} is not Sendable: {}",
                                  ctx, rec.method, rec.pattern, e.what()),
            0, 0);
      }
    }
    for (size_t i = 0; i < recs.size(); i++) {
      size_t ri = i;
      std::string rerr;
      if (recs[i].method == "STATIC") continue;  // served by its _JitWorkerDir
      if (recs[i].method == "WS") {
        culebra::http::WsHandler wh =
            [ri](const culebra::http::ServerRequest& q,
                culebra::http::WebSocketRef* ws) {
              int64_t wsid = culebra::http::ws_register_server(ws);
              try {
                JitOwnedVal req(JitValue{
                    TAG_OBJECT,
                    reinterpret_cast<int64_t>(_jit_http_request_to_object(q))});
                JitOwnedVal wsh(_jit_make_ws_handle(wsid, false));
                auto* cb = reinterpret_cast<JitClosure*>(
                    g_jit_srv_w_handlers[ri].data);
                // The invoke consumes both +1s; owning them until then covers
                // a throw while the second one is still being built.
                JitOwnedVal r(culebra_runtime_call_from_host([&] {
                  return _culebra_invoke2(cb, req.consume(), wsh.consume());
                }));
              } catch (...) {
                // thrown value: none arrives; call_from_host above makes one
                // an error. A handler that fails closes its own connection.
              }
              culebra::ws::remove(wsid);
            };
        culebra::http::http_server_ws(id, recs[i].pattern, std::move(wh), rerr);
      } else {
        culebra::http::RouteHandler rh =
            [ri](const culebra::http::ServerRequest& q,
                culebra::http::ServerResponse& res) {
              try {
                JitValue req{TAG_OBJECT, reinterpret_cast<int64_t>(
                                             _jit_http_request_to_object(q))};
                auto* cb = reinterpret_cast<JitClosure*>(
                    g_jit_srv_w_handlers[ri].data);
                // Owned: applying the response raises a TypeError on a
                // malformed one (bad `status`, `stream` plus `body`, …), and
                // the catch below turns that into a 500 — a tail release would
                // never run, stranding the handler's result and its captures.
                JitOwnedVal ret(culebra_runtime_call_from_host(
                    [&] { return _culebra_invoke1(cb, req); }));
                if (!_jit_http_try_stream_response(ret.borrow(), res))
                  _jit_http_apply_response(ret.borrow(), res);
              } catch (const std::exception& e) {
                culebra::http::http_res_set_status(res, 500);
                culebra::http::http_res_set_content(res, e.what(),
                                                    "text/plain");
              }
            };
        culebra::http::http_server_route(id, recs[i].method, recs[i].pattern,
                                         std::move(rh), rerr);
      }
      if (!rerr.empty())
        throw culebra::CulebraError("HttpError",
                                    culebra::format("{}: {}", ctx, rerr), 0, 0);
    }
    auto setup = [snodes, defaults = jit_snapshot_trait_defaults(),
                  source = culebra::current_source_origin()]() {
      // A worker runs the handlers' code, so it holds the source they came from.
      if (source) culebra::set_source_origin(culebra::current_runtime(), source);
      jit_install_trait_defaults(defaults);
      g_jit_srv_w_handlers.clear();
      g_jit_srv_w_handlers.reserve(snodes->size());
      JitDeCtx dc;
      for (const auto& sn : *snodes) {
        JitValue h = jit_deserialize(sn, dc).consume();
        // Held only in this C++ vector → pin so the GC backstop won't sweep it.
        _gc_heap().pin(reinterpret_cast<void*>(h.data));
        g_jit_srv_w_handlers.push_back(h);
      }
    };
    auto teardown = []() {
      for (auto& h : g_jit_srv_w_handlers)
        culebra_runtime_value_release(h.tag, h.data);
      g_jit_srv_w_handlers.clear();
    };
    bool ok = async ? culebra::http::http_server_serve_async(
                          id, static_cast<int>(workers), setup, teardown, err)
                    : culebra::http::http_server_serve(
                          id, static_cast<int>(workers), setup, teardown, err);
    if (!ok)
      throw culebra::CulebraError("HttpError", culebra::format("{}: {}", ctx, err),
                                  0, 0);
    return {TAG_NIL, 0};
  }
}

// args[0] = port, args[1] = host. Shared by bind and listen. The caller has
// already checked that port is present.
inline int64_t _jit_http_server_bind_args(int64_t id, int64_t n, JitValue* args,
                                          const char* ctx) {
  if (args[0].tag != TAG_LONG)
    culebra::throw_type_mismatch("Long", _culebra_tag_name(args[0].tag), 0, 0);
  auto port = culebra::Port::checked(args[0].data, ctx, 0, 0);
  std::string host = "0.0.0.0";
  if (_jit_file_arg_present(n, args, 1) && args[1].tag != TAG_NIL)
    host = std::string(_culebra_str_view(args[1].tag, args[1].data));
  std::string err;
  int bound = culebra::http::http_server_bind(id, host, port, err);
  if (bound < 0)
    throw culebra::CulebraError("HttpError", culebra::format("{}: {}", ctx, err), 0,
                                0);
  return bound;
}

// `workers` at args[idx]; absent / nil = 0 = the CPU-scaled pool.
inline int64_t _jit_http_server_workers_arg(int64_t n, JitValue* args,
                                            int64_t idx) {
  if (!_jit_file_arg_present(n, args, idx) || args[idx].tag == TAG_NIL) return 0;
  if (args[idx].tag != TAG_LONG)
    culebra::throw_type_mismatch("Long", _culebra_tag_name(args[idx].tag), 0,
                                 0);
  return args[idx].data;
}

inline void _jit_http_server_bind(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                 int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("port");
  *__ret = _jit_at_call_site([&] {
    return JitValue{TAG_LONG,
                    _jit_http_server_bind_args(_jit_http_server_id(self), n,
                                               args, "server.bind")};
  });
}

// Shared body for serve (async=false, blocks) and serve_async (returns).
inline JitValue _jit_http_server_serve_impl(JitValue self, int64_t n,
                                            JitValue* args, bool async) {
  return _jit_at_call_site([&] {
    return _jit_http_server_do_serve(
        self, _jit_http_server_workers_arg(n, args, 0), async,
        async ? "server.serve_async" : "server.serve");
  });
}
inline void _jit_http_server_serve(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_serve_impl(self, n, args, /*async=*/false); return; }
}
inline void _jit_http_server_serve_async(JitValue* __ret, JitClosure*,
                                                        int8_t self_tag, int64_t self_data,
                                                        int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_serve_impl(self, n, args, /*async=*/true); return; }
}

// listen = bind + serve. Blocking returns nil (it only returns once stopped);
// async returns the bound port — the only way to learn a port-0 one.
inline JitValue _jit_http_server_listen_impl(JitValue self, int64_t n,
                                             JitValue* args, bool async) {
  int64_t id = _jit_http_server_id(self);
  if (!_jit_file_arg_present(n, args, 0)) _jit_file_missing_arg("port");
  return _jit_at_call_site([&] {
    const char* ctx = async ? "server.listen_async" : "server.listen";
    int64_t bound = _jit_http_server_bind_args(id, n, args, ctx);
    int64_t workers = _jit_http_server_workers_arg(n, args, 2);
    JitValue r = _jit_http_server_do_serve(self, workers, async, ctx);
    return async ? JitValue{TAG_LONG, bound} : r;
  });
}
inline void _jit_http_server_listen(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                   int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_listen_impl(self, n, args, /*async=*/false); return; }
}
inline void _jit_http_server_listen_async(JitValue* __ret, JitClosure*,
                                                         int8_t self_tag, int64_t self_data,
                                                         int64_t n,
                                                         JitValue* args) {
  JitValue self{self_tag, self_data};
  { *__ret = _jit_http_server_listen_impl(self, n, args, /*async=*/true); return; }
}
inline void _jit_http_server_stop(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                 int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::http::http_server_stop(_jit_http_server_id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

// close and drop: the server closes and its recorded handlers go. Nothing
// calls an original handler meanwhile (the workers run their copies).
inline void _jit_http_server_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                                  int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  auto* srv = _jit_self_http_server(self);
  srv->open = false;
  auto routes = std::exchange(srv->routes, {});
  for (auto& rec : routes)
    culebra_runtime_value_release(rec.handler.tag, rec.handler.data);
  culebra::http::http_server_close(srv->id);
  { *__ret = {TAG_NIL, 0}; return; }
}

// The meta every Http.server handle points its `proto` at. Borrowed.
inline JitObject* _jit_http_server_meta() {
  return _jit_pinned_meta(culebra::kSlotHttpServerMeta, 0, [] {
    auto* meta = culebra_runtime_object_new();
    static const JitParamMeta* route_meta =
        _jit_make_handle_meta({"pattern", "handler"}, {false, false});
    static const JitParamMeta* static_meta =
        _jit_make_handle_meta({"mount", "dir"}, {false, false});
    static const JitParamMeta* bind_meta =
        _jit_make_handle_meta({"port", "host"}, {false, true});
    static const JitParamMeta* serve_meta =
        _jit_make_handle_meta({"workers"}, {true});
    static const JitParamMeta* listen_meta =
        _jit_make_handle_meta({"port", "host", "workers"}, {false, true, true});
    _jit_handle_bind_method(meta, "get", _jit_native<_jit_http_server_get>, 2, route_meta);
    _jit_handle_bind_method(meta, "post", _jit_native<_jit_http_server_post>, 2, route_meta);
    _jit_handle_bind_method(meta, "put", _jit_native<_jit_http_server_put>, 2, route_meta);
    _jit_handle_bind_method(meta, "delete", _jit_native<_jit_http_server_delete>, 2,
                            route_meta);
    _jit_handle_bind_method(meta, "patch", _jit_native<_jit_http_server_patch>, 2,
                            route_meta);
    _jit_handle_bind_method(meta, "options", _jit_native<_jit_http_server_options>, 2,
                            route_meta);
    _jit_handle_bind_method(meta, "ws", _jit_native<_jit_http_server_ws>, 2, route_meta);
    _jit_handle_bind_method(meta, "static", _jit_native<_jit_http_server_static>, 2,
                            static_meta);
    _jit_handle_bind_method(meta, "bind", _jit_native<_jit_http_server_bind>, 1, bind_meta);
    _jit_handle_bind_method(meta, "serve", _jit_native<_jit_http_server_serve>, 0,
                            serve_meta);
    _jit_handle_bind_method(meta, "serve_async", _jit_native<_jit_http_server_serve_async>,
                            0, serve_meta);
    _jit_handle_bind_method(meta, "listen", _jit_native<_jit_http_server_listen>, 1,
                            listen_meta);
    _jit_handle_bind_method(meta, "listen_async",
                            _jit_native<_jit_http_server_listen_async>, 1, listen_meta);
    _jit_handle_bind_method(meta, "stop", _jit_native<_jit_http_server_stop>, 0);
    _jit_handle_bind_method(meta, "close", _jit_native<_jit_http_server_close>, 0);
    _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_http_server_close>, 0);
    return meta;
  });
}

inline JitValue _culebra_http_build_server_handle(int64_t id) {
  JitValue v = _jit_make_handle(new JitHttpServer(id), _jit_http_server_meta());
  _jit_owned_bind_drop(reinterpret_cast<JitObject*>(v.data));
  return v;
}

// Http.server() → server handle.
inline JitValue _ns_http_server(JitValue*, int64_t) {
  return _culebra_http_build_server_handle(culebra::http::http_server_open());
}

// Http.ws(url) → connected WebSocket client handle (HttpError on failure).
inline JitValue _ns_http_ws(JitValue* a, int64_t) {
  std::string url = _ns_adapt::require_str(a[0], "url");
  std::string err;
  int64_t id = culebra::http::ws_client_open(url, err);
  if (id < 0) throw culebra::CulebraError("HttpError", err, 0, 0);
  return _jit_make_ws_handle(id, true);
}
#endif  // CULEBRA_HTTP_ENABLED

// Isolate.spawn(fn, *args): a[0] = closure, a[1..] = positional args.
inline JitValue _ns_isolate_spawn(JitValue* a, int64_t n) {
  if (n < 1) {
    throw culebra::CulebraError("TypeError",
        "Isolate.spawn: first argument must be a function");
  }
  return culebra_jit_isolate_spawn(a[0].tag, a[0].data, n - 1, a + 1, 0, 0);
}

// Isolate.spawn_source(source, *args, name:): a kwarg slab, a[0] = source,
// a[1] = the args Array, a[2] = name.
inline JitValue _ns_isolate_spawn_source(JitValue* a, int64_t) {
  std::string source = _ns_adapt::require_str(a[0], "source");
  std::string name = _ns_adapt::require_str(a[2], "name");
  return culebra_jit_isolate_spawn_source(
      std::move(source), std::move(name),
      reinterpret_cast<const JitArray*>(a[1].data), 0, 0);
}

inline JitValue _ns_channel_new(JitValue* a, int64_t n) {
  return culebra_jit_channel_new(n, a, 0, 0);
}
inline JitValue _ns_channel_fan_in(JitValue* a, int64_t n) {
  return culebra_jit_channel_fan_in(n, a, 0, 0);
}

// Signal.notify(tx) / Signal.reset() — JIT mirror of make_signal_namespace.
inline JitValue _ns_signal_notify(JitValue* a, int64_t n) {
  auto* end = n >= 1 ? _jit_chan_end(a[0]) : nullptr;
  if (!end || end->role != 0) {
    throw culebra::CulebraError(
        "TypeError", "Signal.notify: argument must be a channel tx endpoint", 0,
        0);
  }
  signal_notify_register(end->core);
  return {TAG_NIL, 0};
}
inline JitValue _ns_signal_reset(JitValue*, int64_t) {
  signal_notify_reset();
  return {TAG_NIL, 0};
}

// Shared.new(value): freeze the value (JitSvFreezer) and hand back the
// root view. Slow-path only, like the other isolate-family namespaces.
inline JitValue _ns_shared_new(JitValue* a, int64_t n) {
  if (n != 1) {
    throw culebra::CulebraError("ArityError",
        "Shared.new: expected 1 argument (value)");
  }
  culebra::FrozenTree frozen;
  try {
    frozen = JitSvFreezer::freeze(a[0]);
  } catch (const culebra::CulebraError& e) {
    throw culebra::CulebraError(e.kind,
        culebra::format("Shared.new: {}", e.what()), e.line, e.col);
  }
  auto [id, core] = culebra::shared_val_register(std::move(frozen));
  return _jit_shared_val_root(core, id, 0);
}

// SharedBuffer.new(count, Cls): allocate a zero-initialized byte store of
// `count` @packable records and return a buffer handle. Slow-path only (no
// compile_ns_call fast path); the adapter builds everything directly.
inline JitValue _ns_sharedbuffer_new(JitValue* a, int64_t n) {
  if (n != 2) {
    throw culebra::CulebraError("ArityError",
        "SharedBuffer.new: expected 2 arguments (count, Class)");
  }
  if (a[0].tag != TAG_LONG) {
    // Match interp's `count.to_long()`, which raises the canonical
    // `expected Long, got <T>` (position backfilled by dispatch).
    culebra::throw_type_mismatch("Long", _culebra_tag_name(a[0].tag), 0, 0);
  }
  int64_t count = a[0].data;
  if (count < 0) {
    throw culebra::CulebraError("ValueError",
        "SharedBuffer.new: count must be >= 0");
  }
  std::string_view cname = _jit_packable_class_name(a[1]);
  if (cname.empty()) {
    throw culebra::CulebraError("TypeError",
        "SharedBuffer.new: second argument must be a @packable class");
  }
  auto layout = culebra::lookup_packable_layout(cname);
  if (!layout) {
    throw culebra::CulebraError("TypeError",
        culebra::format("SharedBuffer.new: no @packable layout for `{}`", cname));
  }
  auto core = culebra::make_shared_buffer(*layout, std::string(cname),
                                        static_cast<size_t>(count));
  return _jit_make_shared_buffer_handle(std::move(core));
}

// SharedBuffer.file(path, count, Cls): file-backed mmap (persistent). Mirrors
// _ns_sharedbuffer_new + the interp `file` method.
inline JitValue _ns_sharedbuffer_file(JitValue* a, int64_t n) {
  if (n != 3) {
    throw culebra::CulebraError("ArityError",
        "SharedBuffer.file: expected 3 arguments (path, count, Class)");
  }
  if (a[0].tag != TAG_STRING && a[0].tag != TAG_STRINGVIEW) {
    throw culebra::CulebraError("TypeError",
        "SharedBuffer.file: path must be a String");
  }
  std::string path(_culebra_str_view(a[0].tag, a[0].data));
  if (a[1].tag != TAG_LONG) {
    culebra::throw_type_mismatch("Long", _culebra_tag_name(a[1].tag), 0, 0);
  }
  int64_t count = a[1].data;
  if (count < 0) {
    throw culebra::CulebraError("ValueError",
        "SharedBuffer.file: count must be >= 0");
  }
  std::string_view cname = _jit_packable_class_name(a[2]);
  if (cname.empty()) {
    throw culebra::CulebraError("TypeError",
        "SharedBuffer.file: type must be a @packable class");
  }
  auto layout = culebra::lookup_packable_layout(cname);
  if (!layout) {
    throw culebra::CulebraError("TypeError",
        culebra::format("SharedBuffer.file: no @packable layout for `{}`", cname));
  }
  auto core = culebra::make_shared_buffer_file(*layout, std::string(cname),
                                             static_cast<size_t>(count), path);
  return _jit_make_shared_buffer_handle(std::move(core));
}

// SharedBuffer.shared(count, Cls): anonymous fd-backed RAM, shareable with a
// child process via Proc.run `share:`. Mirrors _ns_sharedbuffer_new.
inline JitValue _ns_sharedbuffer_shared(JitValue* a, int64_t n) {
  if (n != 2) {
    throw culebra::CulebraError("ArityError",
        "SharedBuffer.shared: expected 2 arguments (count, Class)");
  }
  if (a[0].tag != TAG_LONG) {
    culebra::throw_type_mismatch("Long", _culebra_tag_name(a[0].tag), 0, 0);
  }
  int64_t count = a[0].data;
  if (count < 0) {
    throw culebra::CulebraError("ValueError",
        "SharedBuffer.shared: count must be >= 0");
  }
  std::string_view cname = _jit_packable_class_name(a[1]);
  if (cname.empty()) {
    throw culebra::CulebraError("TypeError",
        "SharedBuffer.shared: second argument must be a @packable class");
  }
  auto layout = culebra::lookup_packable_layout(cname);
  if (!layout) {
    throw culebra::CulebraError("TypeError",
        culebra::format("SharedBuffer.shared: no @packable layout for `{}`", cname));
  }
  auto core = culebra::make_shared_buffer_shared(*layout, std::string(cname),
                                               static_cast<size_t>(count));
  return _jit_make_shared_buffer_handle(std::move(core));
}

// SharedBuffer.receive(name, Cls): child side — mmap the buffer the parent
// passed via Proc.run `share:`. `count` is the parent's (read from the env).
inline JitValue _ns_sharedbuffer_receive(JitValue* a, int64_t n) {
  if (n != 2) {
    throw culebra::CulebraError("ArityError",
        "SharedBuffer.receive: expected 2 arguments (name, Class)");
  }
  if (a[0].tag != TAG_STRING && a[0].tag != TAG_STRINGVIEW) {
    throw culebra::CulebraError("TypeError",
        "SharedBuffer.receive: name must be a String");
  }
  std::string_view name = _culebra_str_view(a[0].tag, a[0].data);
  std::string_view cname = _jit_packable_class_name(a[1]);
  if (cname.empty()) {
    throw culebra::CulebraError("TypeError",
        "SharedBuffer.receive: second argument must be a @packable class");
  }
  auto layout = culebra::lookup_packable_layout(cname);
  if (!layout) {
    throw culebra::CulebraError("TypeError",
        culebra::format("SharedBuffer.receive: no @packable layout for `{}`",
                        cname));
  }
  return _jit_make_shared_buffer_handle(culebra::make_shared_buffer_from_share_env(
      *layout, std::string(cname), name));
}

// Parallel.{map,each,map_settled,race}(items, fn, limit = 0). `limit` arrives in
// slab slot 2 — resolved from a positional arg or a `limit:` kwarg by the
// NsParamMeta hook (kParallelMeta), defaulting to 0 (= the cap). The four modes
// share one dispatch; the table needs a distinct fn pointer per method.
inline JitValue _ns_parallel_dispatch(JitValue* a, int64_t n,
                                      culebra::PMode mode) {
  if (n < 2) {
    throw culebra::CulebraError("TypeError",
        culebra::format("Parallel.{}: expected (items, fn)",
                        culebra::parallel_mode_name(mode)));
  }
  int64_t limit = (n >= 3 && a[2].tag == TAG_LONG) ? a[2].data : 0;
  JitValue on_progress = (n >= 4) ? a[3] : JitValue{TAG_NIL, 0};
  return jit_parallel_run(a[0], a[1], limit, mode, 0, 0, on_progress);
}
inline JitValue _ns_parallel_map(JitValue* a, int64_t n) {
  return _ns_parallel_dispatch(a, n, culebra::PMode::Map);
}
inline JitValue _ns_parallel_each(JitValue* a, int64_t n) {
  return _ns_parallel_dispatch(a, n, culebra::PMode::Each);
}
inline JitValue _ns_parallel_map_settled(JitValue* a, int64_t n) {
  return _ns_parallel_dispatch(a, n, culebra::PMode::MapSettled);
}
inline JitValue _ns_parallel_race(JitValue* a, int64_t n) {
  return _ns_parallel_dispatch(a, n, culebra::PMode::Race);
}
inline JitValue _ns_proc_spawn(JitValue* a, int64_t n) {
  // slab: cmd, cwd, env, input, share, inherit_env, stdin, stdout, stderr
  std::string cwd_str;
  const std::string* cwd = _proc_adapt::str_slot(_proc_adapt::at(a, n, 1),
                                                 cwd_str) ? &cwd_str : nullptr;
  culebra::proc::EnvSpec spec;
  _proc_adapt::env_slot(_proc_adapt::at(a, n, 2), spec.vars, 0, 0);
  std::string input;
  _proc_adapt::str_slot(_proc_adapt::at(a, n, 3), input);
  std::vector<int> fds;
  _proc_adapt::share_slot(_proc_adapt::at(a, n, 4), "Proc.spawn", spec.vars, fds);
  spec.inherit = _proc_adapt::inherit_env_slot(_proc_adapt::at(a, n, 5));
  auto io = _proc_adapt::stdio_slots(a, n, 6, input, "Proc.spawn");
  const auto* env = spec.is_default() ? nullptr : &spec;
  return _culebra_proc_spawn_build(a[0].tag, a[0].data, cwd, env, input,
                                   0, 0, fds.empty() ? nullptr : &fds, io);
}
// Proc.exec: this process becomes `cmd`, so it returns only by throwing. Under
// a test runner's exit guard it throws ExitError instead, as Sys.exit does: the
// command would replace the runner.
inline JitValue _ns_proc_exec(JitValue* a, int64_t n) {
  // slab: cmd, env, inherit_env
  auto argv = _culebra_proc_argv(a[0].tag, a[0].data, "Proc.exec", 0, 0);
  culebra::proc::EnvSpec spec;
  _proc_adapt::env_slot(_proc_adapt::at(a, n, 1), spec.vars, 0, 0);
  spec.inherit = _proc_adapt::inherit_env_slot(_proc_adapt::at(a, n, 2));
  if (test_exit_guard()) {
    throw culebra::CulebraError(
        "ExitError", culebra::format("Proc.exec({}) called", argv[0]));
  }
  auto sr = culebra::proc::exec_replace(
      argv, spec.is_default() ? nullptr : &spec);
  throw culebra::CulebraError(
      "ProcessError",
      culebra::format("Proc.exec: {} failed: {}.", sr.err_what,
                      std::system_category().message(sr.err_no)));
}

// JSON.stringify(v, indent=0, sort_keys=false, lines=false): the resolver
// fills a full 4-slot slab (defaults for omitted params); a bare positional
// value-call (`let f = JSON.stringify; f(x)`) passes a 1..4 prefix, so read
// each optional slot only when present. Each typed param is validated here so
// the as-value path (which runs no compile-side check) rejects a wrong type
// with the interp binder's wording; a direct call's compile-side positional
// check fires first at the argument's position.
inline JitValue _ns_json_stringify(JitValue* a, int64_t n) {
  int64_t indent = (n > 1) ? _ns_adapt::require_long(a[1], "indent") : 0;
  int8_t sort_keys =
      (n > 2) ? (_ns_adapt::require_bool(a[2], "sort_keys") ? 1 : 0) : 0;
  int8_t lines = (n > 3) ? (_ns_adapt::require_bool(a[3], "lines") ? 1 : 0) : 0;
  return _ns_adapt::v_string(
      culebra_runtime_json_stringify(a[0].tag, a[0].data, indent, sort_keys,
                                     lines));
}
// JSON.parse(s, lines=false, number_mode="auto", jsonc=false): same
// variable-prefix slab.
inline JitValue _ns_json_parse(JitValue* a, int64_t n) {
  auto s = _ns_adapt::require_sv(a[0], "s");
  int8_t lines = (n > 1) ? (_ns_adapt::require_bool(a[1], "lines") ? 1 : 0) : 0;
  std::string mode =
      (n > 2) ? _ns_adapt::require_str(a[2], "number_mode") : "auto";
  int8_t jsonc = (n > 3) ? (_ns_adapt::require_bool(a[3], "jsonc") ? 1 : 0) : 0;
  if (mode != "auto" && mode != "float") {
    // interp validates this in the method body (a ValueError, not a typed-param
    // TypeError); 0/0 backfills to the call site like the interp's position.
    culebra::throw_runtime_error_at(
        "ValueError", "JSON.parse: number_mode must be 'auto' or 'float'", 0, 0);
  }
  return culebra_runtime_json_parse(s.data(), static_cast<int64_t>(s.size()),
                                    mode.c_str(), lines, jsonc);
}

// Encoding.html.{escape,unescape}: the codec logic is shared with interp via
// shared.h. Slow-path only (nested namespaces bypass compile_ns_call), so
// these are reached through the ns-method closure trampoline.
inline JitValue _ns_encoding_html_escape(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::html_escape(_ns_adapt::require_sv(a[0], "s"))));
}
inline JitValue _ns_encoding_html_unescape(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::html_unescape(_ns_adapt::require_sv(a[0], "s"))));
}
// Encoding.base64.{encode,decode}: shared codec; decode raises ValueError on
// invalid input (same as interp). require_sv's length keeps the codecs
// binary-safe — embedded NUL bytes must not truncate the input.
inline JitValue _ns_encoding_base64_encode(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::base64_encode(_ns_adapt::require_sv(a[0], "s"))));
}
inline JitValue _ns_encoding_base64_decode(JitValue* a, int64_t) {
  auto r = culebra::base64_decode(_ns_adapt::require_sv(a[0], "s"));
  if (!r) {
    throw culebra::CulebraError("ValueError",
        "Encoding.base64.decode: invalid base64", 0, 0);
  }
  return _ns_adapt::v_string(_culebra_heap_str(*r));
}
// Encoding.hex.{encode,decode}: shared codec; decode raises ValueError on
// invalid input (same as interp).
inline JitValue _ns_encoding_hex_encode(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::hex_encode(_ns_adapt::require_sv(a[0], "s"))));
}
inline JitValue _ns_encoding_hex_decode(JitValue* a, int64_t) {
  auto r = culebra::hex_decode(_ns_adapt::require_sv(a[0], "s"));
  if (!r) {
    throw culebra::CulebraError("ValueError",
        "Encoding.hex.decode: invalid hex", 0, 0);
  }
  return _ns_adapt::v_string(_culebra_heap_str(*r));
}
// Encoding.utf16.{encode,decode}: the shared codec (shared.h); both raise
// ValueError naming what is wrong and where.
inline JitValue _ns_encoding_utf16_encode(JitValue* a, int64_t n) {
  bool bom = n > 1 && _ns_adapt::require_bool(a[1], "bom");
  std::string err;
  auto r = culebra::utf16_encode(_ns_adapt::require_sv(a[0], "s"), bom, err);
  if (!r)
    throw culebra::CulebraError("ValueError", "Encoding.utf16.encode: " + err,
                                0, 0);
  return _ns_adapt::str(*r);
}
inline JitValue _ns_encoding_utf16_decode(JitValue* a, int64_t) {
  std::string err;
  auto r = culebra::utf16_decode(_ns_adapt::require_sv(a[0], "bytes"), err);
  if (!r)
    throw culebra::CulebraError("ValueError", "Encoding.utf16.decode: " + err,
                                0, 0);
  return _ns_adapt::str(*r);
}
// Encoding.url.{encode,decode}: percent-encoding; decode is lenient (never
// fails), matching interp.
inline JitValue _ns_encoding_url_encode(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::url_encode(_ns_adapt::require_sv(a[0], "s"))));
}
inline JitValue _ns_encoding_url_decode(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::url_decode(_ns_adapt::require_sv(a[0], "s"))));
}

// Compress.{gzip,gunzip}: shared zlib logic via compress.h; gunzip raises
// ValueError on malformed input (same message as interp). require_sv keeps the
// data binary-safe (embedded NUL must not truncate). Slow-path only.
inline JitValue _ns_compress_gzip(JitValue* a, int64_t) {
  auto r = culebra::compress::gzip(_ns_adapt::require_sv(a[0], "data"));
  if (!r.error.empty()) {
    throw culebra::CulebraError("ValueError", "Compress.gzip: " + r.error, 0, 0);
  }
  return _ns_adapt::v_string(_culebra_heap_str(r.data));
}
inline JitValue _ns_compress_gunzip(JitValue* a, int64_t) {
  auto r = culebra::compress::gunzip(_ns_adapt::require_sv(a[0], "data"));
  if (!r.error.empty()) {
    throw culebra::CulebraError("ValueError", "Compress.gunzip: " + r.error, 0,
                                0);
  }
  return _ns_adapt::v_string(_culebra_heap_str(r.data));
}
// deflate(data, level=-1): level is optional, matching FS.remove's
// recursive=false shape — the kwarg resolver fills a[1] from either a
// positional or a `level:` call before this adapter ever runs, so `n > 1`
// alone distinguishes "omitted" from "given" and the type/arity checks it
// implies are already done at the canonical NsParamMeta layer.
inline JitValue _ns_compress_deflate(JitValue* a, int64_t n) {
  int64_t level = n > 1 ? _ns_adapt::take_long(a[1]) : -1;
  auto r = culebra::compress::deflate_zlib(_ns_adapt::require_sv(a[0], "data"),
                                           static_cast<int>(level));
  if (!r.error.empty()) {
    throw culebra::CulebraError("ValueError", "Compress.deflate: " + r.error,
                                0, 0);
  }
  return _ns_adapt::v_string(_culebra_heap_str(r.data));
}

// Compress.zip(files): the bytes of a .zip holding `files` — an Object of
// path to contents, normalized as Dir.memory takes it, or any Dir (its
// files() and read(path)). Entries go in sorted by path with one fixed
// timestamp, so the same files make the same bytes.
inline JitValue _ns_compress_zip(JitValue* a, int64_t) {
  auto fail = [](const char* kind, const std::string& msg) {
    culebra::throw_runtime_error_at(kind, "Compress.zip: " + msg, 0, 0);
  };
  auto bad_type = [](std::string_view got) {
    culebra::throw_runtime_error_at(
        "TypeError",
        culebra::format("Compress.zip expects Object|Dir, got {}",
                        got),
        0, 0);
  };
  auto* o = a[0].tag == TAG_OBJECT ? reinterpret_cast<JitObject*>(a[0].data)
                                   : nullptr;
  if (!o || culebra_runtime_is_namespace(a[0].data))
    bad_type(culebra_runtime_type_of(a[0].tag));
  std::map<std::string, std::string> files;  // sorted by path
  auto add = [&](std::string_view path, JitValue body) {
    if (body.tag != TAG_STRING && body.tag != TAG_STRINGVIEW)
      fail("TypeError", culebra::format("'{}' holds {}, not String", path,
                                        culebra_runtime_type_of(body.tag)));
    // A reader takes `\` for a separator and `C:` for a drive, so neither
    // may reach an entry name (APPNOTE 4.4.17).
    std::string key;
    if (!culebra::dir_path_normalize(path, key) || key.empty() ||
        culebra::zip::Index::has_drive(key))
      fail("ValueError",
           culebra::format("'{}' is not a file inside the archive", path));
    if (key.find('\\') != std::string::npos)
      fail("ValueError",
           culebra::format("'{}' holds a backslash, which an archive reads "
                           "as a separator",
                           path));
    if (files.count(key))
      fail("ValueError",
           culebra::format("'{}' names a file another path already names",
                           path));
    files.emplace(std::move(key),
                  std::string(_culebra_str_view(body.tag, body.data)));
  };
  if (o->proto()) {
    // A class instance: a Dir, asked for its files and their bytes.
    if (!_culebra_type_matches_single(TAG_OBJECT, a[0].data, "Dir"))
      bad_type(_jit_meta_class_name(o));
    auto method = [&](const char* name) {
      auto m = _jit_dir_method(o, name);
      if (!m)
        fail("TypeError", culebra::format("the Dir's {} is not a method", name));
      return m;
    };
    auto files = method("files");
    JitOwnedVal list(_culebra_invoke_method0(files, a[0]));
    if (list.borrow().tag != TAG_ARRAY)
      fail("TypeError", "files() did not return an Array");
    auto* arr = reinterpret_cast<JitArray*>(list.borrow().data);
    auto read = method("read");
    for (size_t i = 0; i < arr->size; i++) {
      JitValue p = arr->items[i];
      if (p.tag != TAG_STRING && p.tag != TAG_STRINGVIEW)
        fail("TypeError", "files() listed a path that is not a String");
      JitOwnedVal body(_culebra_invoke_method1(read, a[0], p));
      add(_culebra_str_view(p.tag, p.data), body.borrow());
    }
  } else {
    for (size_t i = 0; o->shape && i < o->prop_size(); i++)
      add(o->prop_name(i), o->slots[i].value);
    if (o->non_string_props && !o->non_string_props->empty())
      fail("TypeError", "a path is a String");
  }
  // As Dir.memory refuses: a path a file and a directory both.
  for (const auto& [key, _] : files)
    for (auto slash = key.find('/'); slash != std::string::npos;
         slash = key.find('/', slash + 1))
      if (files.count(key.substr(0, slash)))
        fail("ValueError",
             culebra::format("'{}' is both a file and a directory",
                             key.substr(0, slash)));
  std::vector<std::pair<std::string, std::string>> entries(files.begin(),
                                                           files.end());
  std::string out, err;
  if (!culebra::zip::pack(entries, out, err)) fail("ValueError", err);
  return _ns_adapt::str(out);
}

// Hash.{sha256,sha1,sha512,md5} + Hash.hmac_*: self-hosted digests via hash.h,
// returning the lowercase hex digest. require_sv keeps the input binary-safe
// and raises the binder's canonical `parameter '<name>' expects String` for a
// non-String argument (matching interp). Slow-path only.
inline JitValue _ns_hash_sha256(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(
      culebra::hashing::sha256(_ns_adapt::require_sv(a[0], "data"))));
}
inline JitValue _ns_hash_sha1(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(
      culebra::hashing::sha1(_ns_adapt::require_sv(a[0], "data"))));
}
inline JitValue _ns_hash_sha512(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(
      culebra::hashing::sha512(_ns_adapt::require_sv(a[0], "data"))));
}
inline JitValue _ns_hash_md5(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(
      culebra::hashing::md5(_ns_adapt::require_sv(a[0], "data"))));
}
inline JitValue _ns_hash_hmac_sha256(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(culebra::hashing::hmac_sha256(
      _ns_adapt::require_sv(a[0], "key"), _ns_adapt::require_sv(a[1], "data"))));
}
inline JitValue _ns_hash_hmac_sha1(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(culebra::hashing::hmac_sha1(
      _ns_adapt::require_sv(a[0], "key"), _ns_adapt::require_sv(a[1], "data"))));
}
inline JitValue _ns_hash_hmac_sha512(JitValue* a, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(culebra::hashing::hmac_sha512(
      _ns_adapt::require_sv(a[0], "key"), _ns_adapt::require_sv(a[1], "data"))));
}

// CSV.{parse,stringify}: shared RFC-4180-ish logic via csv.h. parse returns
// Array<Array<String>>; stringify takes an Array of Array rows and renders
// each field via value_to_display (the to_string conversion, symmetric with
// interp). require_sv keeps parse binary-safe. Slow-path only.
// `delimiter:` is the optional second slot the kwarg-slab binder fills (after
// the required positional), defaulting to ',' — matching interp's csv_delim_char.
inline char _csv_delim(JitValue* a, int64_t n) {
  if (n < 2) return ',';
  auto sv = _ns_adapt::require_sv(a[1], "delimiter");
  return sv.empty() ? ',' : sv[0];
}
// Map a coerced CSV cell to a JitValue (JIT side of the neutral result).
inline JitValue _csv_coerced_to_jit(const culebra::csv::CoercedCell& cc) {
  using CT = culebra::csv::ColType;
  switch (cc.kind) {
    case CT::Long:  return {TAG_LONG, cc.long_val};
    case CT::Float: return jit_float(cc.float_val);
    case CT::Bool:  return {TAG_BOOL, cc.bool_val ? 1 : 0};
    case CT::String:
      break;
  }
  return {TAG_STRING,
          reinterpret_cast<int64_t>(_culebra_heap_str(std::string(cc.str_val)))};
}
inline JitValue _ns_csv_parse(JitValue* a, int64_t n) {
  namespace ccsv = culebra::csv;
  auto rows =
      ccsv::parse(_ns_adapt::require_sv(a[0], "text"), _csv_delim(a, n));
  // header (slot 2): Bool, default false (nil/absent → false). types (slot 3):
  // an Object of String type names, or nil. Layout derives from interp params.
  JitValue hv = _proc_adapt::at(a, n, 2);
  bool header;
  if (hv.tag == TAG_NIL) header = false;  // absent (positional slow path) → default
  else if (hv.tag == TAG_BOOL) header = hv.data != 0;
  else {
    // Match interp's typed-param binder wording (the kwarg resolver does no
    // per-param type check, so this adapter is where `header:` is validated).
    culebra::throw_runtime_error_at(
        "TypeError", "parameter 'header' expects Bool", 0, 0);
  }
  JitValue tv = _proc_adapt::at(a, n, 3);
  bool has_types = tv.tag != TAG_NIL;
  if (has_types && !header) {
    throw culebra::CulebraError("TypeError",
        "CSV.parse: types requires header: true", 0, 0);
  }
  if (!header) {
    auto* outer = culebra_runtime_array_new();
    for (auto& row : rows) {
      auto* inner = culebra_runtime_array_new();
      for (auto& f : row)
        culebra_runtime_array_push(
            inner, TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(f)));
      culebra_runtime_array_push(outer, TAG_ARRAY,
                                 reinterpret_cast<int64_t>(inner));
    }
    return _ns_adapt::v_array(outer);
  }
  auto* outer = culebra_runtime_array_new();
  if (rows.empty()) return _ns_adapt::v_array(outer);  // no header row → empty
  const auto& head = rows[0];
  std::vector<std::pair<std::string, std::string>> tpairs;
  if (has_types) {
    if (tv.tag != TAG_OBJECT) {
      throw culebra::CulebraError("TypeError",
          "CSV.parse: types must be an Object of String", 0, 0);
    }
    if (!_ns_env_object_pairs(reinterpret_cast<JitObject*>(tv.data), tpairs)) {
      throw culebra::CulebraError("TypeError",
          "CSV.parse: type values must be String", 0, 0);
    }
  }
  std::vector<ccsv::ColType> cts;
  std::string err;
  if (!ccsv::resolve_col_types(head, tpairs, cts, err)) {
    throw culebra::CulebraError("ValueError", "CSV.parse: " + err, 0, 0);
  }
  for (size_t r = 1; r < rows.size(); r++) {
    const auto& row = rows[r];
    if (row.size() != head.size()) {
      throw culebra::CulebraError("ValueError",
          culebra::format("CSV.parse: row {} has {} fields, but the header has {}",
                          r + 1, row.size(), head.size()), 0, 0);
    }
    auto* obj = culebra_runtime_object_new();
    for (size_t c = 0; c < head.size(); c++) {
      ccsv::CoercedCell cc;
      if (!ccsv::coerce_cell(row[c], cts[c], cc)) {
        throw culebra::CulebraError("ValueError",
            culebra::format("CSV.parse: row {}, column '{}': expected {}, got '{}'",
                            r + 1, head[c], ccsv::col_type_name(cts[c]), row[c]),
            0, 0);
      }
      JitValue v = _csv_coerced_to_jit(cc);
      _jit_object_set_keyed(obj, head[c], false, v.tag, v.data, 0, 0);
    }
    culebra_runtime_array_push(outer, TAG_OBJECT,
                               reinterpret_cast<int64_t>(obj));
  }
  return _ns_adapt::v_array(outer);
}
inline JitValue _ns_csv_stringify(JitValue* a, int64_t n) {
  // a[0] is Array (the binder enforces the declared type at the arg position).
  auto* rows = reinterpret_cast<JitArray*>(a[0].data);
  std::vector<std::vector<std::string>> grid;
  for (size_t i = 0; i < rows->size; i++) {
    const JitValue& rv = rows->items[i];
    if (rv.tag != TAG_ARRAY)
      culebra::throw_type_mismatch("Array", _culebra_tag_name(rv.tag), 0, 0);
    auto* r = reinterpret_cast<JitArray*>(rv.data);
    std::vector<std::string> out;
    for (size_t j = 0; j < r->size; j++) {
      const JitValue& fv = r->items[j];
      // A String field keeps its exact bytes (length-aware, NUL-safe — matching
      // interp's str_display); value_to_display returns a C string that would
      // truncate at an embedded NUL. Non-string scalars display NUL-free.
      if (fv.tag == TAG_STRING || fv.tag == TAG_STRINGVIEW)
        out.emplace_back(_culebra_str_view(fv.tag, fv.data));
      else
        out.emplace_back(culebra_runtime_value_to_display(fv.tag, fv.data));
    }
    grid.push_back(std::move(out));
  }
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::csv::stringify(grid, _csv_delim(a, n))));
}

// TOML.{parse,stringify}: shared grammar/serialization via toml.h. parse
// returns the Object/Array/scalar tree (date-times as raw Strings); stringify
// takes an Object and renders it with `[section]` expansion. Mirrors the
// interp converters so the backends agree byte-for-byte. Slow-path only;
// `sort_keys:` is the optional second slot the kwarg-slab binder fills.

// Build a JitValue tree from a neutral toml::Node (each heap object is +1
// owned by the caller, handed to the user binding).
inline JitValue _toml_node_to_jit(const culebra::toml::Node& n) {
  using K = culebra::toml::Kind;
  switch (n.kind) {
    case K::String:
      return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(n.s))};
    case K::Int:   return {TAG_LONG, n.i};
    case K::Float: return {TAG_FLOAT, _culebra_double_to_bits(n.f)};
    case K::Bool:  return {TAG_BOOL, n.b ? 1 : 0};
    case K::Array: {
      auto* arr = culebra_runtime_array_new();
      for (const auto& e : n.elems) {
        auto v = _toml_node_to_jit(e);
        culebra_runtime_array_push(arr, v.tag, v.data);
      }
      return {TAG_ARRAY, reinterpret_cast<int64_t>(arr)};
    }
    case K::Table: {
      auto* obj = culebra_runtime_object_new();
      for (const auto& kv : n.items) {
        auto v = _toml_node_to_jit(kv.second);
        _jit_object_set_keyed(obj, kv.first, false, v.tag, v.data, 0, 0);
      }
      return {TAG_OBJECT, reinterpret_cast<int64_t>(obj)};
    }
  }
  return {TAG_NIL, 0};
}

inline void _toml_check_stringify_depth(int64_t depth, int64_t line,
                                        int64_t col) {
  if (depth >= culebra::toml::kTomlDepthLimit) {
    throw culebra::CulebraError("ValueError",
        "TOML.stringify: " + culebra::toml::depth_message(), line, col);
  }
}

// Convert a JitValue into a neutral toml::Node for serialization. Objects
// become tables (non-String keys rejected, like JSON); Array/Tuple/Set become
// arrays; scalars map across; everything else is a TypeError. `depth` guards
// the recursion: a loop can build a value deeper than any parse.
inline culebra::toml::Node _jit_to_toml_node(int8_t tag, int64_t data,
                                             int64_t line, int64_t col,
                                             int64_t depth = 0) {
  using N = culebra::toml::Node;
  switch (tag) {
    case TAG_BOOL:  return N::boolean(data != 0);
    case TAG_LONG:  return N::integer(data);
    case TAG_FLOAT: return N::floating(_culebra_float_to_double(data));
    case TAG_STRING:
    case TAG_STRINGVIEW:
      return N::string(std::string(_culebra_str_view(tag, data)));
    case TAG_ARRAY:
    case TAG_TUPLE: {
      _toml_check_stringify_depth(depth, line, col);
      auto* arr = reinterpret_cast<JitArray*>(data);
      N a = N::array();
      for (size_t i = 0; i < arr->size; i++)
        a.elems.push_back(_jit_to_toml_node(arr->items[i].tag,
                                            arr->items[i].data, line, col,
                                            depth + 1));
      return a;
    }
    case TAG_SET: {
      _toml_check_stringify_depth(depth, line, col);
      auto* set = reinterpret_cast<JitSet*>(data);
      N a = N::array();
      for (const auto& m : set->members)
        a.elems.push_back(_jit_to_toml_node(m.value().tag, m.value().data, line,
                                            col, depth + 1));
      return a;
    }
    case TAG_OBJECT: {
      _toml_check_stringify_depth(depth, line, col);
      auto* obj = reinterpret_cast<JitObject*>(data);
      // A view is written as the value it reads as.
      if (JitValue whole; _jit_view_plain(obj, &whole, line, col)) {
        JitOwnedVal plain(whole);
        return _jit_to_toml_node(plain.v.tag, plain.v.data, line, col, depth);
      }
      // Any other handle is a resource, with nothing to write (as JSON).
      if (auto* h = obj->handle_of()) {
        throw culebra::CulebraError(
            "TypeError", "TOML.stringify: cannot serialize " + h->what(), line,
            col);
      }
      if (obj->non_string_props && !obj->non_string_props->empty()) {
        throw culebra::CulebraError("TypeError",
            "TOML.stringify: Object has non-String keys", line, col);
      }
      N t = N::table();
      if (obj->shape) {
        for (size_t i = 0; i < obj->prop_size(); i++)
          t.set(std::string(obj->prop_name(i)),
                _jit_to_toml_node(obj->slots[i].value.tag,
                                  obj->slots[i].value.data, line, col,
                                  depth + 1));
      }
      return t;
    }
  }
  throw culebra::CulebraError("TypeError", culebra::format(
      "TOML.stringify: cannot serialize {}", _culebra_tag_name(tag)), line, col);
}

inline JitValue _ns_toml_parse(JitValue* a, int64_t /*n*/) {
  try {
    auto root = culebra::toml::parse(_ns_adapt::require_sv(a[0], "text"));
    return _toml_node_to_jit(root);
  } catch (const culebra::toml::ParseError& e) {
    throw culebra::CulebraError("ValueError",
        culebra::format("TOML.parse: {}", e.message), e.line, e.col);
  }
}

inline JitValue _ns_toml_stringify(JitValue* a, int64_t n) {
  // a[0] is Object (the binder enforces the declared type at the arg position).
  // a[1] is the `sort_keys` Bool slot, default false when the slab left it off.
  bool sort_keys = (n >= 2) && (a[1].data != 0);
  auto root = _jit_to_toml_node(a[0].tag, a[0].data, 0, 0);
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::toml::stringify(root, sort_keys)));
}

// XML.{parse,events,find,find_all,find_iter,text,stringify}: the parser, the
// path language and stringify live in xml.h; these policies and adapters are
// the JitValue side of it. Slow-path only; every optional parameter is a slot
// of the kwarg slab.

// Each element is +1 owned by its parent's children (the root by the caller),
// so a throw mid-parse releases everything through the root. `meta` is the
// shared element meta (borrowed); each element's `proto` holds a +1 on it.
struct _JitXmlBuilder {
  using Value = JitValue;
  JitObject* meta;
  struct Elem {
    JitObject* obj;
    JitArray* kids;  // borrowed: `obj` owns it
  };
  static JitValue ns_value(bool has_ns, const std::string& ns) {
    return has_ns ? _ns_adapt::str(ns) : _ns_adapt::v_nil();
  }
  // The `attrs` Object: parse and events shape it the same way.
  static JitValue attrs_object(const std::vector<culebra::xml::Attr>& attrs) {
    auto* a = culebra_runtime_object_new();
    for (const auto& at : attrs) {
      JitValue v = _ns_adapt::str(at.value);
      _jit_object_set_keyed(a, at.name, false, v.tag, v.data, 0, 0);
    }
    return _ns_adapt::v_object(a);
  }
  Elem element_new(std::string_view tag, bool has_ns, const std::string& ns,
                   const std::vector<culebra::xml::Attr>& attrs) {
    auto* o = culebra_runtime_object_new();
    _ns_adapt::set_field(o, "tag", _ns_adapt::str(tag));
    _ns_adapt::set_field(o, "ns", ns_value(has_ns, ns));
    _ns_adapt::set_field(o, "attrs", attrs_object(attrs));
    auto* kids = culebra_runtime_array_new();
    _ns_adapt::set_field(o, "children", _ns_adapt::v_array(kids));
    meta->refcount++;  // the element's own reference, released with it
    o->set_proto(meta);
    return {o, kids};
  }
  void append_element(Elem& parent, Elem& child) {
    auto v = _ns_adapt::v_object(child.obj);
    culebra_runtime_array_push(parent.kids, v.tag, v.data);
  }
  void append_text(Elem& parent, std::string_view text) {
    auto v = _ns_adapt::str(text);
    culebra_runtime_array_push(parent.kids, v.tag, v.data);
  }
  JitValue element_done(Elem& root) { return _ns_adapt::v_object(root.obj); }
  void element_abandon(Elem& root) {
    JitOwnedVal drop(_ns_adapt::v_object(root.obj));
  }
};

struct _JitXmlReader {
  using Value = JitValue;
  static culebra::xml::VKind kind(const JitValue& v) {
    using culebra::xml::VKind;
    switch (v.tag) {
      case TAG_NIL:        return VKind::Nil;
      case TAG_STRING:
      case TAG_STRINGVIEW: return VKind::String;
      case TAG_LONG:       return VKind::Long;
      case TAG_FLOAT:      return VKind::Float;
      case TAG_BOOL:       return VKind::Bool;
      case TAG_ARRAY:      return VKind::Array;
      case TAG_OBJECT:     return VKind::Object;
    }
    return VKind::Other;
  }
  static std::string_view as_string(const JitValue& v) {
    return _culebra_str_view(v.tag, v.data);
  }
  static std::string scalar_text(const JitValue& v) {
    return _culebra_value_to_str_impl(v.tag, v.data);
  }
  static const JitValue* field(const JitValue& v, std::string_view name) {
    if (v.tag != TAG_OBJECT) return nullptr;
    auto* obj = reinterpret_cast<JitObject*>(v.data);
    size_t i = obj->find_slot(name);
    return i == static_cast<size_t>(-1) ? nullptr : &obj->slots[i].value;
  }
  static size_t array_size(const JitValue& v) {
    return reinterpret_cast<JitArray*>(v.data)->size;
  }
  static const JitValue& array_at(const JitValue& v, size_t i) {
    return reinterpret_cast<JitArray*>(v.data)->items[i];
  }
  static std::vector<std::pair<std::string_view, const JitValue*>>
  object_entries(const JitValue& v) {
    auto* obj = reinterpret_cast<JitObject*>(v.data);
    std::vector<std::pair<std::string_view, const JitValue*>> entries;
    if (!obj->shape && !obj->is_dict) return entries;
    entries.reserve(obj->prop_size());
    for (size_t i = 0; i < obj->prop_size(); i++) {
      entries.emplace_back(obj->prop_name(i), &obj->slots[i].value);
    }
    return entries;
  }
  static std::string_view type_name(const JitValue& v) {
    return _culebra_tag_name(v.tag);
  }
};

inline JitObject* _xml_element_meta();

inline JitValue _ns_xml_parse(JitValue* a, int64_t n) {
  auto text = _ns_adapt::require_sv(a[0], "text");
  bool keep_space = n > 1 && _ns_adapt::require_bool(a[1], "keep_space");
  _JitXmlBuilder b{_xml_element_meta()};
  return culebra::xml::parse(b, text, keep_space, "XML.parse");
}

// The `namespaces:` Object as prefix -> URI pairs (nil: none).
inline culebra::xml::NsMap _xml_ns_map(JitValue* a, int64_t n, int64_t idx,
                                       const char* fn) {
  culebra::xml::NsMap m;
  if (n <= idx || a[idx].tag == TAG_NIL) return m;
  _ns_adapt::require_object(a[idx], "namespaces");
  for (const auto& [k, v] : _JitXmlReader::object_entries(a[idx])) {
    if (v->tag != TAG_STRING && v->tag != TAG_STRINGVIEW) {
      culebra::throw_runtime_error_at(
          "TypeError",
          culebra::format("{}: namespace '{}' must map to a String, got {}", fn,
                          k, _culebra_tag_name(v->tag)),
          0, 0);
    }
    m.emplace_back(std::string(k), std::string(_culebra_str_view(v->tag, v->data)));
  }
  return m;
}

// find / find_all / find_iter / text share the argument shape
// (el, path, namespaces); `text` defaults its path.
inline std::vector<const JitValue*> _xml_select(JitValue* a, int64_t n,
                                                const char* fn,
                                                std::string_view path,
                                                int64_t ns_idx) {
  _ns_adapt::require_object(a[0], "el");
  auto ns = _xml_ns_map(a, n, ns_idx, fn);
  return culebra::xml::select<_JitXmlReader>(a[0], path, ns, fn);
}

// A match lives inside the borrowed `el`, so the caller gets its own +1.
inline JitValue _xml_match_owned(const JitValue* v) {
  return JitOwnedVal::from_borrowed(*v).consume();
}

inline JitValue _xml_matches_array(JitValue* a, int64_t n, const char* fn) {
  auto hits = _xml_select(a, n, fn, _ns_adapt::require_sv(a[1], "path"), 2);
  auto* arr = culebra_runtime_array_new();
  for (const auto* v : hits) {
    auto owned = _xml_match_owned(v);
    culebra_runtime_array_push(arr, owned.tag, owned.data);
  }
  return _ns_adapt::v_array(arr);
}

inline JitValue _ns_xml_find(JitValue* a, int64_t n) {
  auto hits =
      _xml_select(a, n, "XML.find", _ns_adapt::require_sv(a[1], "path"), 2);
  if (hits.empty()) return _ns_adapt::v_nil();
  return _xml_match_owned(hits[0]);
}
inline JitValue _ns_xml_find_all(JitValue* a, int64_t n) {
  return _xml_matches_array(a, n, "XML.find_all");
}
inline JitValue _ns_xml_find_iter(JitValue* a, int64_t n) {
  JitOwnedVal arr(_xml_matches_array(a, n, "XML.find_iter"));
  auto v = arr.borrow();
  return _ns_adapt::v_object(_iter_from_array_obj(v.tag, v.data));
}
inline JitValue _ns_xml_text(JitValue* a, int64_t n) {
  std::string_view path =
      n > 1 ? _ns_adapt::require_sv(a[1], "path") : std::string_view(".");
  auto hits = _xml_select(a, n, "XML.text", path, 2);
  if (hits.empty()) return _ns_adapt::v_nil();
  return _ns_adapt::str(
      culebra::xml::string_value<_JitXmlReader>(*hits[0], "XML.text"));
}

inline JitValue _ns_xml_stringify(JitValue* a, int64_t n) {
  _ns_adapt::require_object(a[0], "el");
  int64_t indent = n > 1 ? _ns_adapt::require_long(a[1], "indent") : 0;
  bool declaration = n > 2 && _ns_adapt::require_bool(a[2], "declaration");
  return _ns_adapt::str(
      culebra::xml::stringify<_JitXmlReader>(a[0], indent, declaration));
}

// The element methods: `el.find(path)` is `XML.find(el, path)`, and so on.
// Parsed elements reach them through `proto`, one meta per Runtime whose
// methods are captureless; a hand-built Object has none and uses the
// functions.
inline void _xml_elem_call(JitValue* ret, int8_t self_tag, int64_t self_data,
                           int64_t n, JitValue* args,
                           JitValue (*fn)(JitValue*, int64_t),
                           std::initializer_list<JitValue> defaults,
                           const char* required = nullptr) {
  if (n > static_cast<int64_t>(defaults.size())) {
    _ns_adapt::arity_error("XML", "", static_cast<int>(defaults.size()), n,
                           _jit_thread.call_line, _jit_thread.call_col);
  }
  if (required && !_jit_file_arg_present(n, args, 0)) {
    culebra::throw_missing_required_arg_at(required, _jit_thread.call_line,
                                           _jit_thread.call_col);
  }
  JitValue a[3] = {{self_tag, self_data}};  // self + the widest two params
  assert(defaults.size() < std::size(a));
  size_t k = 1;
  for (auto d : defaults) {
    a[k] = _jit_file_arg_present(n, args, k - 1) ? args[k - 1] : d;
    k++;
  }
  *ret = _jit_at_call_site([&] { return fn(a, static_cast<int64_t>(k)); });
}
// find / find_all / find_iter: (path, namespaces=nil). One instantiation,
// so one process-wide fn_ptr, per function.
template <JitValue (*Fn)(JitValue*, int64_t)>
inline void _xml_elem_path_method(JitValue* ret, JitClosure*, int8_t st,
                                  int64_t sd, int64_t n, JitValue* args) {
  _xml_elem_call(ret, st, sd, n, args, Fn,
                 {_ns_adapt::v_nil(), _ns_adapt::v_nil()}, "path");
}
inline void _xml_elem_text(JitValue* ret, JitClosure*, int8_t st, int64_t sd,
                           int64_t n, JitValue* args) {
  std::optional<JitOwnedVal> dot;  // the default path, only when it is used
  if (!_jit_file_arg_present(n, args, 0)) {
    dot.emplace(_ns_adapt::str("."));
  }
  _xml_elem_call(ret, st, sd, n, args, &_ns_xml_text,
                 {dot ? dot->borrow() : _ns_adapt::v_nil(), _ns_adapt::v_nil()});
}
inline void _xml_elem_stringify(JitValue* ret, JitClosure*, int8_t st,
                                int64_t sd, int64_t n, JitValue* args) {
  _xml_elem_call(ret, st, sd, n, args, &_ns_xml_stringify,
                 {_ns_adapt::v_long(0), _ns_adapt::v_bool(false)});
}

// The shared element meta: a plain Object (not a class meta, so `type_of`,
// `inspect`, equality and JSON see the four fields alone), pinned per Runtime
// like the native metas: the table holds a +1 and every element one more.
// Its methods are portable, so an element keeps them across an Isolate.
inline JitObject* _xml_element_meta() {
  return _jit_pinned_meta(culebra::kSlotXmlElementMeta, 0, [] {
    auto* meta = culebra_runtime_object_new();
    static const JitParamMeta* find_meta =
        _jit_make_handle_meta({"path", "namespaces"}, {false, true});
    static const JitParamMeta* text_meta =
        _jit_make_handle_meta({"path", "namespaces"}, {true, true});
    static const JitParamMeta* stringify_meta =
        _jit_make_handle_meta({"indent", "declaration"}, {true, true});
    _jit_bind_portable_method(
        meta, "find", _jit_native<_xml_elem_path_method<&_ns_xml_find>>, 1, find_meta);
    _jit_bind_portable_method(meta, "find_all",
                              _jit_native<_xml_elem_path_method<&_ns_xml_find_all>>, 1,
                              find_meta);
    _jit_bind_portable_method(meta, "find_iter",
                              _jit_native<_xml_elem_path_method<&_ns_xml_find_iter>>, 1,
                              find_meta);
    _jit_bind_portable_method(meta, "text", _jit_native<_xml_elem_text>, 0, text_meta);
    _jit_bind_portable_method(meta, "stringify", _jit_native<_xml_elem_stringify>, 0,
                              stringify_meta);
    return meta;
  });
}

// XML.events: the pull parser behind a lazy iterator. Its state is native, so
// it lives in a holder Object whose `drop` frees it: the iterator owns the
// holder, and the state goes when the iterator does, when it is drained or
// fails, or when a `break` disposes it.
struct _XmlEventsState {
  std::string text;  // the parser reads this copy
  culebra::xml::PullParser parser;
  _XmlEventsState(std::string_view t, bool keep_space)
      : text(t), parser(text, keep_space, "XML.events") {}
};

// The parser an XML.events iterator steps, held by the iterator and
// freed with it, or as soon as the walk ends or is disposed.
struct JitXmlEvents final : JitHandle {
  std::unique_ptr<_XmlEventsState> state;
  explicit JitXmlEvents(std::unique_ptr<_XmlEventsState> s)
      : JitHandle(Kind::XmlEvents), state(std::move(s)) {}
  std::string show() const override { return "[XML.events]"; }
  bool same(const JitHandle&) const override { return false; }
};

inline void _xml_events_fill(JitObject*) {}
inline constexpr JitIdHandleSpec kXmlEventsHandle{"XML.events", _xml_events_fill};

inline JitXmlEvents* _xml_events_holder(JitIter* it) {
  return _jit_self_handle<JitXmlEvents>(it->v[0],
                                        JitHandle::Kind::XmlEvents, "XML.events");
}

inline void _xml_events_fast_fn(JitIter* it, bool* done,
                                int8_t* out_tag, int64_t* out_data) {
  auto* holder = _xml_events_holder(it);
  auto* st = holder->state.get();
  if (!st) {
    *done = true;
    return;
  }
  culebra::xml::Event ev;
  bool got;
  try {
    got = st->parser.next(ev);
  } catch (...) {
    holder->state.reset();
    throw;
  }
  if (!got) {
    holder->state.reset();
    *done = true;
    return;
  }
  using K = culebra::xml::EventKind;
  using B = _JitXmlBuilder;
  auto* o = culebra_runtime_object_new();
  _ns_adapt::set_field(o, "kind", _ns_adapt::str(ev.kind == K::Start ? "start"
                                                 : ev.kind == K::End ? "end"
                                                                     : "text"));
  if (ev.kind == K::Text) {
    _ns_adapt::set_field(o, "text", _ns_adapt::str(ev.text));
  } else {
    _ns_adapt::set_field(o, "tag", _ns_adapt::str(ev.tag));
    _ns_adapt::set_field(o, "ns", B::ns_value(ev.has_ns, ev.ns));
    if (ev.kind == K::Start) {
      _ns_adapt::set_field(o, "attrs", B::attrs_object(ev.attrs));
    }
  }
  *done = false;
  *out_tag = TAG_OBJECT;
  *out_data = reinterpret_cast<int64_t>(o);
}

inline void _xml_events_close(JitIter* it) {
  _xml_events_holder(it)->state.reset();
}

inline JitValue _ns_xml_events(JitValue* a, int64_t n) {
  auto text = _ns_adapt::require_sv(a[0], "text");
  bool keep_space = n > 1 && _ns_adapt::require_bool(a[1], "keep_space");
  // No methods: nothing but the iterator reaches it.
  JitValue holder = _jit_make_spec_handle(
      new JitXmlEvents(std::make_unique<_XmlEventsState>(text, keep_space)),
      kXmlEventsHandle);
  auto* it =
      _iter_wrap_source<&_xml_events_fast_fn, &_xml_events_close>({holder});
  return _ns_adapt::v_object(it);
}

// Env.{parse,load}: dotenv parsing via env.h (shared with interp). Both return
// an Object of String values; `load` also reads a file and sets each entry into
// the process environment (overwriting only when `override: true`).
inline JitObject* _env_build_object(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
  auto* o = culebra_runtime_object_new();
  for (const auto& [k, v] : pairs)
    _jit_object_set_keyed(o, k, /*mut=*/false, TAG_STRING,
                          reinterpret_cast<int64_t>(_culebra_heap_str(v)), 0,
                          0);
  return o;
}
inline JitValue _ns_env_parse(JitValue* a, int64_t) {
  auto pairs = culebra::env::parse(_ns_adapt::require_sv(a[0], "text"));
  return _ns_adapt::v_object(_env_build_object(pairs));
}
inline JitValue _ns_env_load(JitValue* a, int64_t n) {
  // Kwarg slab: a[0]=path (".env" default), a[1]=override (false default).
  // require_bool enforces the declared Bool type so a non-Bool `override:`
  // raises the same TypeError as the interp binder (not a silent coerce).
  std::string path = n > 0 ? _ns_adapt::require_str(a[0], "path") : ".env";
  bool overwrite = n > 1 && _ns_adapt::require_bool(a[1], "override");
  culebra::io_record(culebra::IoKind::Read, path);
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs)
    throw culebra::CulebraError(
        "IOError", culebra::format("Env.load: cannot open '{}'", path), 0, 0);
  std::string content;
  culebra::read_rest(ifs, content);
  auto pairs = culebra::env::parse(content);
  for (const auto& [k, v] : pairs)
    os_setenv(k.c_str(), v.c_str(), overwrite ? 1 : 0);
  return _ns_adapt::v_object(_env_build_object(pairs));
}

// String.from_code_point(cp): shared with interp via string_from_code_point
// (shared.h) — raises ValueError for values above U+10FFFF or in the
// surrogate range, same boundary the `\u`/`\U` literal escapes enforce.
inline JitValue _ns_string_from_code_point(JitValue* a, int64_t) {
  return _ns_adapt::v_string(
      _culebra_heap_str(culebra::string_from_code_point(_ns_adapt::take_long(a[0]))));
}

// String.from_bytes(bytes): the inverse of `.bytes()`. Interp twin walks
// `bytes` the same way (element-by-element, TypeError on a non-Long,
// append_checked_byte from shared.h for the ValueError gate) so both
// backends agree on which element fails and with what message.
inline JitValue _ns_string_from_bytes(JitValue* a, int64_t) {
  ::JitArray* arr = _ns_adapt::take_array(a[0]);
  std::string out;
  out.reserve(arr->size);
  for (size_t i = 0; i < arr->size; i++) {
    if (arr->items[i].tag != ::TAG_LONG)
      culebra::throw_type_mismatch(
          "Long", _culebra_tag_name(arr->items[i].tag), 0, 0);
    culebra::append_checked_byte(out, _ns_adapt::take_long(arr->items[i]));
  }
  return _ns_adapt::v_string(_culebra_heap_str(out));
}

// String.from_code_points(cps): the plural inverse of `.code_points()`.
// Same element-by-element walk as `from_bytes`, gated by
// append_checked_code_point instead — the same scalar-value check
// `from_code_point` uses, so `from_code_points([cp]) == from_code_point(cp)`.
inline JitValue _ns_string_from_code_points(JitValue* a, int64_t) {
  ::JitArray* arr = _ns_adapt::take_array(a[0]);
  std::string out;
  out.reserve(arr->size);
  for (size_t i = 0; i < arr->size; i++) {
    if (arr->items[i].tag != ::TAG_LONG)
      culebra::throw_type_mismatch(
          "Long", _culebra_tag_name(arr->items[i].tag), 0, 0);
    culebra::append_checked_code_point(out, _ns_adapt::take_long(arr->items[i]));
  }
  return _ns_adapt::v_string(_culebra_heap_str(out));
}

// String.pack(type, values, endian) / String.unpack(type, data, at, count,
// into, endian) / String.pack_size(type): an Array of fixed-width scalars, or
// of @packable records, <-> their bytes. The scalar bytes are
// scalar_bytes.h's and a record's fixed.inc.h's; these walk the Array and word
// each failure.

// What `type` names: a scalar type ("u16"), or a @packable class (`record`).
struct _NsPackType {
  culebra::scalar_bytes::Type scalar{};
  JitRecordType record{};
  std::string_view name() const { return record.cls ? record.name() : scalar.name; }
  size_t width() const { return record.cls ? record.info->wire_size : scalar.width; }
};
inline _NsPackType _ns_pack_type(JitValue v, std::string_view fn) {
  if (v.tag == TAG_STRING || v.tag == TAG_STRINGVIEW) {
    auto name = _culebra_str_view(v.tag, v.data);
    if (const auto* t = culebra::scalar_bytes::find_type(name)) return {*t, {}};
    throw culebra::CulebraError(
        "ValueError", culebra::format("{}: unknown type '{}' (one of {}).", fn, name,
                                      culebra::scalar_bytes::type_names()));
  }
  if (auto rec = _jit_record_type(v, fn); rec.cls) return {{}, rec};
  throw culebra::CulebraError(
      "TypeError",
      culebra::format("{}: type must be a scalar type's name or a @packable "
                      "class, got {}.",
                      fn, _culebra_tag_name(v.tag)));
}
// True for big-endian; little when the slot was not passed.
inline bool _ns_pack_endian(JitValue* a, int64_t n, int64_t i, std::string_view fn) {
  if (n <= i) return false;
  auto endian = _ns_adapt::require_sv(a[i], "endian");
  if (endian == "little") return false;
  if (endian == "big") return true;
  throw culebra::CulebraError(
      "ValueError",
      culebra::format("{}: endian must be 'little' or 'big', not '{}'.", fn, endian));
}

inline JitValue _ns_string_pack(JitValue* a, int64_t n) {
  namespace sb = culebra::scalar_bytes;
  constexpr std::string_view fn = "String.pack";
  const _NsPackType type = _ns_pack_type(a[0], fn);
  ::JitArray* arr = _ns_adapt::require_array(a[1], "values");
  const bool big = _ns_pack_endian(a, n, 2, fn);
  // Filled in place: nothing below allocates, so the fresh string is not
  // collected before it is returned.
  const size_t count = arr->size;
  const JitValue* items = arr->items;
  char* out = _str_alloc(count * type.width());
  auto* p = reinterpret_cast<uint8_t*>(out);
  if (type.record.cls) {
    for (size_t i = 0; i < count; i++, p += type.width())
      _jit_record_write(p, items[i], type.record, big, fn, i);
    return _ns_adapt::v_string(out);
  }
  const sb::Type t = type.scalar;
  const auto [lo, hi] = sb::int_range(t);
  // The width is picked once, so the loop stores whole words.
  sb::with_word(t.width, [&](auto word) {
    using W = decltype(word);
    for (size_t i = 0; i < count; i++, p += sizeof(W)) {
      const JitValue& e = items[i];
      switch (_jit_scalar_put<W>(p, t.kind, lo, hi, e, big)) {
        case JitScalarPut::Ok: break;
        case JitScalarPut::WrongType:
          throw culebra::CulebraError(
              "TypeError",
              culebra::format("{}: {} takes {} elements, got {} at index {}.", fn,
                              t.name, sb::value_kind_name(t.kind),
                              _culebra_tag_name(e.tag), i));
        case JitScalarPut::OutOfRange:
          throw culebra::CulebraError(
              "ValueError",
              culebra::format("{}: {} at index {} is out of range for {} ({} to {}).",
                              fn, e.data, i, t.name, lo, hi));
      }
    }
  });
  return _ns_adapt::v_string(out);
}

inline JitValue _ns_string_unpack(JitValue* a, int64_t n) {
  namespace sb = culebra::scalar_bytes;
  constexpr std::string_view fn = "String.unpack";
  const _NsPackType type = _ns_pack_type(a[0], fn);
  const std::string_view data = _ns_adapt::require_sv(a[1], "data");
  const int64_t at = n > 2 ? _ns_adapt::require_long(a[2], "at") : 0;
  const JitValue count_v = n > 3 ? a[3] : _ns_adapt::v_nil();
  const JitValue into_v = n > 4 ? a[4] : _ns_adapt::v_nil();
  const bool big = _ns_pack_endian(a, n, 5, fn);
  const int64_t size = static_cast<int64_t>(data.size());
  const int64_t width = static_cast<int64_t>(type.width());
  if (at < 0 || at > size) {
    throw culebra::CulebraError(
        "IndexError",
        culebra::format("{}: at {} is outside the {} bytes of data.", fn, at, size));
  }
  const int64_t avail = size - at;
  ::JitArray* into = nullptr;
  int64_t count;
  if (into_v.tag != ::TAG_NIL) {
    into = _ns_adapt::require_array(into_v, "into");
    if (count_v.tag != ::TAG_NIL) {
      throw culebra::CulebraError(
          "ValueError", culebra::format("{}: pass count or into, not both.", fn));
    }
    count = static_cast<int64_t>(into->size);
  } else if (count_v.tag == ::TAG_NIL) {
    // A record with no fields takes no bytes: there is no count to derive.
    if (width == 0 || avail % width != 0) {
      throw culebra::CulebraError(
          "ValueError",
          culebra::format("{}: the {} bytes from {} are not a whole number of {} "
                          "({} bytes each).",
                          fn, avail, at, type.name(), width));
    }
    count = avail / width;
  } else {
    count = _ns_adapt::require_long(count_v, "count");
    if (count < 0) {
      throw culebra::CulebraError(
          "ValueError",
          culebra::format("{}: count must not be negative, got {}.", fn, count));
    }
  }
  if (width != 0 && count > avail / width) {
    throw culebra::CulebraError(
        "IndexError",
        culebra::format("{}: {} {} from {} run past the end ({} bytes remain).",
                        fn, count, type.name(), at, avail));
  }
  const auto* p = reinterpret_cast<const uint8_t*>(data.data()) + at;
  // Fills `into` through the ordinary slot store — releasing an old element
  // can run a `drop` that shrinks it, and array_set checks the index every
  // time — or a fresh Array, which is filled as it grows.
  auto fill = [&](auto&& element) -> JitValue {
    if (into) {
      for (int64_t i = 0; i < count; i++) {
        JitValue v = element(i);
        culebra_runtime_array_set(into, i, v.tag, v.data, 0, 0);
      }
      return JitOwnedVal::from_borrowed(into_v).consume();
    }
    ::JitArray* r = _jit_array_new_reserved(count, "String.unpack result");
    for (int64_t i = 0; i < count; i++) {
      r->items[i] = element(i);
      r->size = static_cast<size_t>(i + 1);
    }
    return _ns_adapt::v_array(r);
  };
  if (type.record.cls) {
    // A record read allocates its instance and its String fields, each held
    // only here until it is stored: no collection until the Array has them.
    culebra::gc::Heap::CollectPause pause(_gc_heap());
    return fill([&](int64_t i) {
      return _jit_record_read(p + i * width, type.record, big);
    });
  }
  const sb::Type t = type.scalar;
  // The width is picked once, so the loop loads whole words.
  return sb::with_word(t.width, [&](auto word) {
    using W = decltype(word);
    return fill([&](int64_t i) {
      return _jit_scalar_get<W>(p + i * sizeof(W), t.kind, big);
    });
  });
}

inline JitValue _ns_string_pack_size(JitValue* a, int64_t) {
  return _ns_adapt::v_long(
      static_cast<int64_t>(_ns_pack_type(a[0], "String.pack_size").width()));
}

// Set(x, y, ...) / Set.new(...): a Set of the arguments in order, a repeat
// dropped. The arguments are borrowed; a member is retained as it enters.
inline JitValue _ns_set_new(JitValue* a, int64_t n) {
  auto* s = _set_new_reserved(static_cast<size_t>(n));
  JitOwnedVal owned(JitValue{TAG_SET, reinterpret_cast<int64_t>(s)});
  for (int64_t i = 0; i < n; i++) _set_take(s, JitHashedKey::of(a[i]));
  return owned.consume();
}

// UUID.{v4,v7}: canonical UUID strings via uuid.h (shared entropy/format).
inline JitValue _ns_uuid_v4(JitValue*, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(culebra::uuid::v4()));
}
inline JitValue _ns_uuid_v7(JitValue*, int64_t) {
  return _ns_adapt::v_string(_culebra_heap_str(culebra::uuid::v7()));
}

// Tensor
inline JitValue _ns_tensor_zeros(JitValue* a, int64_t n) {
  return _ns_adapt::v_tensor(culebra_runtime_tensor_zeros(a, n, 0, 0));
}
inline JitValue _ns_tensor_ones(JitValue* a, int64_t n) {
  return _ns_adapt::v_tensor(culebra_runtime_tensor_ones(a, n, 0, 0));
}
inline JitValue _ns_tensor_randn(JitValue* a, int64_t n) {
  return _ns_adapt::v_tensor(culebra_runtime_tensor_randn(a, n, 0, 0));
}
inline JitValue _ns_tensor_from(JitValue* a, int64_t) {
  return _ns_adapt::v_tensor(
      culebra_runtime_tensor_from(_ns_adapt::take_array(a[0]), 0, 0));
}
inline JitValue _ns_tensor_concat(JitValue* a, int64_t n) {
  int64_t axis = n >= 2 ? _ns_adapt::take_long(a[1]) : 0;
  return _ns_adapt::v_tensor(culebra_runtime_tensor_concat(
      _ns_adapt::take_array(a[0]), axis, 0, 0));
}
inline JitValue _ns_tensor_where(JitValue* a, int64_t) {
  return _ns_adapt::v_tensor(culebra_runtime_tensor_where(
      _ns_adapt::take_tensor(a[0]), a[1].tag, a[1].data, a[2].tag, a[2].data));
}
inline JitValue _ns_tensor_index_add(JitValue* a, int64_t) {
  return _ns_adapt::v_tensor(culebra_runtime_tensor_index_add(
      _ns_adapt::take_tensor(a[0]), _ns_adapt::take_tensor(a[1]),
      _ns_adapt::take_array(a[2])));
}
inline JitValue _ns_tensor_scatter_to_axis(JitValue* a, int64_t) {
  return _ns_adapt::v_tensor(culebra_runtime_tensor_scatter_to_axis(
      _ns_adapt::take_tensor(a[0]), _ns_adapt::take_tensor(a[1]),
      _ns_adapt::take_long(a[2])));
}
inline JitValue _ns_tensor_from_csv(JitValue* a, int64_t) {
  return _ns_adapt::v_tensor(
      culebra_runtime_tensor_from_csv(
          _ns_adapt::require_str(a[0], "path").c_str()));
}
inline JitValue _ns_tensor_adam_step(JitValue* a, int64_t) {
  culebra_runtime_tensor_adam_step(
      _ns_adapt::take_tensor(a[0]), _ns_adapt::take_tensor(a[1]),
      _ns_adapt::take_tensor(a[2]), _ns_adapt::take_tensor(a[3]),
      _ns_adapt::take_double(a[4]), _ns_adapt::take_double(a[5]),
      _ns_adapt::take_double(a[6]), _ns_adapt::take_double(a[7]),
      _ns_adapt::take_long(a[8]));
  return _ns_adapt::v_nil();
}
// The "Function" gate also admits a structural callable (a __call__ object),
// but the closure-invoke ABI only handles real closures, so the adapters
// check again rather than reinterpret_cast into a crash.
inline JitValue _ns_tensor_no_grad(JitValue* a, int64_t) {
  return culebra_runtime_tensor_no_grad(_ns_adapt::require_func(a[0], "fn"));
}
// Tensor.profile(fn): fn under a profiling session; what it returns is
// dropped and the session's rows come back as an Array of Objects. Like
// GC.stat, the Objects are built here: nothing needs a runtime symbol.
inline JitValue _ns_tensor_profile(JitValue* a, int64_t) {
  JitClosure* fn = _ns_adapt::require_func(a[0], "fn");
  culebra::TensorProfileSession session;
  { JitOwnedVal dropped(_culebra_invoke0(fn)); }
  auto* arr = culebra_runtime_array_new();
  for (const auto& row : session.rows()) {
    auto* o = culebra_runtime_object_new();
    _ns_adapt::set_field(o, "kind", _ns_adapt::v_string(_intern_str(row.kind)));
    _ns_adapt::set_field(o, "path",
                         _ns_adapt::v_string(_culebra_heap_str(row.path)));
    _ns_adapt::set_field(o, "kernel",
                         _ns_adapt::v_string(_culebra_heap_str(row.kernel)));
    _ns_adapt::set_field(o, "count", _ns_adapt::v_long(row.count));
    _ns_adapt::set_field(o, "host_ms", _ns_adapt::v_float(row.host_ms));
    _ns_adapt::set_field(o, "device_ms", _ns_adapt::v_float(row.device_ms));
    _ns_adapt::set_field(o, "device_timed", _ns_adapt::v_long(row.device_timed));
    _ns_adapt::set_field(o, "bytes", _ns_adapt::v_long(row.bytes));
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return _ns_adapt::v_array(arr);
}
// Tensor.profile_scope(label, fn): fn's evaluations attributed under `label`
// (nested inside whatever scope is open), returning what fn returns.
inline JitValue _ns_tensor_profile_scope(JitValue* a, int64_t) {
  culebra::TensorProfileScope scope(_ns_adapt::require_sv(a[0], "label"));
  return _culebra_invoke0(_ns_adapt::require_func(a[1], "fn"));
}
// Activations relu/sigmoid/softmax are Tensor instance methods
// (`t.relu()`), dispatched in compile_builtin_method — not namespace
// functions.
inline JitValue _ns_tensor_eval(JitValue* a, int64_t n) {
  for (int64_t i = 0; i < n; i++) {
    if (auto* t = _ns_adapt::take_tensor(a[i])) {
      culebra_runtime_tensor_eval_one(t);
    }
  }
  return _ns_adapt::v_nil();
}

// Device selection. The setters call tl through backend-free wrappers; the
// query is choked (weak stub -> false) so a no-tensor binary links no Metal
// even though the dispatch table retains all these adapters.
inline JitValue _ns_tensor_use_cpu(JitValue*, int64_t) {
  culebra::tensor_use_cpu();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_tensor_use_gpu(JitValue*, int64_t) {
  culebra::tensor_use_gpu();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_tensor_use_auto(JitValue*, int64_t) {
  culebra::tensor_use_auto();
  return _ns_adapt::v_nil();
}
inline JitValue _ns_tensor_gpu_available(JitValue*, int64_t) {
  return _ns_adapt::v_bool(culebra::tensor_gpu_available());
}
inline JitValue _ns_tensor_device(JitValue*, int64_t) {
  // tensor_device returns a static literal; intern it so the surfaced
  // TAG_STRING carries a length header like any other String.
  return _ns_adapt::v_string(_intern_str(culebra::tensor_device()));
}

// --- The dispatch table ---

//===-- Regex: the `Regex` namespace functions. Like GC.stat, no fast-path
// branch or runtime helper is needed — these slow-path adapters do the work
// and build the JitObject/JitArray results directly. All take (pattern,
// subject, ...); flags are inline ((?i)/(?m)/(?s)). A Match is a data object
// { value, start, end, groups:[Group|nil], named:{name:Group} }; no-match nil.
// The engine sits behind regex.h's value-neutral choke (the Regex AOT axis):
// the spans it returns are absolute byte offsets into the subject.
//===------------------------------------------------------------------------//
inline culebra::regex::Handle _jit_regex_compile(JitValue pattern) {
  return culebra::regex::compile(
      _ns_adapt::require_sv(pattern, "pattern", "StringLike"));
}

// { value, start, end } for one group; nil for an unmatched one.
inline JitValue _jit_regex_group(std::string_view subject,
                                 const culebra::regex::Span& g) {
  if (!g.matched) return _ns_adapt::v_nil();
  auto* o = culebra_runtime_object_new();
  culebra_runtime_object_set(
      o, "value", false, TAG_STRING,
      reinterpret_cast<int64_t>(_culebra_heap_str(g.text(subject))), 0, 0);
  culebra_runtime_object_set(o, "start", false, TAG_LONG,
                             static_cast<int64_t>(g.begin), 0, 0);
  culebra_runtime_object_set(o, "end", false, TAG_LONG,
                             static_cast<int64_t>(g.end), 0, 0);
  return _ns_adapt::v_object(o);
}

// A Match object from one row of a Matches table (group 0 first); `named` is
// the Regex's name->index map.
inline JitValue _jit_regex_match(
    std::string_view subject, std::span<const culebra::regex::Span> row,
    const culebra::regex::NameMap& named) {
  auto mv = _jit_regex_group(subject, row[0]);  // the whole match, always set
  auto* o = reinterpret_cast<JitObject*>(mv.data);
  o->is_match = true;  // route `m[i]` / `m["name"]` to capture groups
  auto* groups = culebra_runtime_array_new();
  for (const auto& g : row) {
    auto gv = _jit_regex_group(subject, g);
    culebra_runtime_array_push(groups, gv.tag, gv.data);
  }
  culebra_runtime_object_set(o, "groups", false, TAG_ARRAY,
                             reinterpret_cast<int64_t>(groups), 0, 0);
  auto* named_o = culebra_runtime_object_new();
  for (const auto& kv : named) {
    auto gv = _jit_regex_group(subject, row[kv.second]);
    _jit_object_set_keyed(named_o, kv.first, false, gv.tag, gv.data, 0, 0);
  }
  culebra_runtime_object_set(o, "named", false, TAG_OBJECT,
                             reinterpret_cast<int64_t>(named_o), 0, 0);
  return mv;
}

inline JitValue _ns_regex_check(JitValue* a, int64_t) {
  _jit_regex_compile(a[0]);  // validate; throws on bad pattern
  return _ns_adapt::v_nil();
}
inline JitValue _ns_regex_test(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  return _ns_adapt::v_bool(
      culebra::regex::test(*re, _ns_adapt::require_sv(a[1], "s", "StringLike")));
}
inline JitValue _ns_regex_find(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  auto m = culebra::regex::search(*re, s);
  return m.size() ? _jit_regex_match(s, m[0], culebra::regex::named_groups(*re))
                  : _ns_adapt::v_nil();
}
inline JitValue _ns_regex_match(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  auto m = culebra::regex::match(*re, s);
  return m.size() ? _jit_regex_match(s, m[0], culebra::regex::named_groups(*re))
                  : _ns_adapt::v_nil();
}
inline JitValue _ns_regex_find_all(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  const auto& named = culebra::regex::named_groups(*re);
  auto ms = culebra::regex::find_all(*re, s);
  auto* arr = culebra_runtime_array_new();
  for (size_t i = 0; i < ms.size(); i++) {
    auto mv = _jit_regex_match(s, ms[i], named);
    culebra_runtime_array_push(arr, mv.tag, mv.data);
  }
  return _ns_adapt::v_array(arr);
}
// find_all_str(pattern, s) -> [String]: matched texts only, no Match objects
// (the per-match Object structure dominated match-dense workloads).
inline JitValue _ns_regex_find_all_str(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  auto* arr = culebra_runtime_array_new();
  for (const auto& m : culebra::regex::find_all_spans(*re, s)) {
    culebra_runtime_array_push(
        arr, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(m.text(s))));
  }
  return _ns_adapt::v_array(arr);
}
// count(pattern, s) -> Long: number of non-overlapping matches, no objects.
inline JitValue _ns_regex_count(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  return JitValue{TAG_LONG, static_cast<int64_t>(culebra::regex::count(
                                *re, _ns_adapt::require_sv(a[1], "s", "StringLike")))};
}
// find_all_index(pattern, s) -> [Int]: flat byte spans [s0,e0,s1,e1,...].
// Longs are inline in the JitArray, so the whole result is one allocation.
inline JitValue _ns_regex_find_all_index(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  auto* arr = culebra_runtime_array_new();
  for (const auto& m : culebra::regex::find_all_spans(*re, s)) {
    culebra_runtime_array_push(arr, TAG_LONG, static_cast<int64_t>(m.begin));
    culebra_runtime_array_push(arr, TAG_LONG, static_cast<int64_t>(m.end));
  }
  return _ns_adapt::v_array(arr);
}
inline JitValue _ns_regex_replace_all(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  std::string out = culebra::regex::replace_all(
      *re, _ns_adapt::require_sv(a[1], "s", "StringLike"),
      _ns_adapt::require_sv(a[2], "repl", "StringLike"));
  return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(out))};
}
// replace_first(pattern, s, repl) -> String: like replace_all but only the
// leftmost match. Same $-template grammar (regexlib::replace_first).
inline JitValue _ns_regex_replace_first(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  std::string out = culebra::regex::replace_first(
      *re, _ns_adapt::require_sv(a[1], "s", "StringLike"),
      _ns_adapt::require_sv(a[2], "repl", "StringLike"));
  return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(out))};
}
// find_from(pattern, s, pos) -> { m: Match|nil, nxt: Int }: one stateless
// find_at scan step (absolute offsets, engine-owned empty-match resume rule,
// anchors see the full subject).
inline JitValue _ns_regex_find_from(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  int64_t pos = a[2].data;
  auto* out = culebra_runtime_object_new();
  auto r = culebra::regex::find_at(
      *re, s, pos < 0 ? s.size() + 1 : static_cast<size_t>(pos));
  if (r.m.size()) {
    auto mv = _jit_regex_match(s, r.m[0], culebra::regex::named_groups(*re));
    culebra_runtime_object_set(out, "m", false, mv.tag, mv.data, 0, 0);
  } else {
    culebra_runtime_object_set(out, "m", false, TAG_NIL, 0, 0, 0);
  }
  culebra_runtime_object_set(out, "nxt", false, TAG_LONG,
                             static_cast<int64_t>(r.next_pos), 0, 0);
  return _ns_adapt::v_object(out);
}
inline JitValue _ns_regex_split(JitValue* a, int64_t) {
  auto re = _jit_regex_compile(a[0]);
  auto s = _ns_adapt::require_sv(a[1], "s", "StringLike");
  auto* arr = culebra_runtime_array_new();
  size_t cursor = 0;
  for (const auto& m : culebra::regex::find_all_spans(*re, s)) {
    auto piece = s.substr(cursor, m.begin - cursor);
    culebra_runtime_array_push(
        arr, TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(piece)));
    cursor = m.end;
  }
  auto last = s.substr(cursor);
  culebra_runtime_array_push(
      arr, TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(last)));
  return _ns_adapt::v_array(arr);
}

//===-- PEG: the `PEG` namespace functions. Like Regex, slow-path adapters
// with no fast-path branch: they do the work and build the result objects
// directly. The engine sits behind peg.h's value-neutral choke. A node is a
// data object { name, token, nodes, line, column, position, length, is_token,
// choice }; `start` is a String whose emptiness means "the grammar's first
// rule", so every parameter here is plainly typed.
//===------------------------------------------------------------------------//


// The flat node table, back to front. Prefix order puts every child after its
// parent, so one backward pass has each node's children already built when it
// reaches the node — the tree is materialized without recursing to a depth the
// program chose (peg.h bounds that depth anyway, this just doesn't rely on it).
inline JitValue _jit_peg_tree(const culebra::pegparser::Tree& t) {
  // `built` is a C++ vector, which the conservative collector does not scan,
  // so every node is registered-but-unrooted until its parent takes it — a
  // whole tree's worth of window. A GC_STRESS collect in there swept them
  // (caught by that lane, not by the ordinary ones). Same pause the ns-object
  // and dispatch-slab builders take, for the same reason.
  culebra::gc::Heap::CollectPause _pause(_gc_heap());
  std::vector<JitValue> built(t.nodes.size());
  for (size_t i = t.nodes.size(); i-- > 0;) {
    const auto& n = t.nodes[i];
    auto* kids = culebra_runtime_array_new();
    for (size_t k = 0; k < n.child_count; k++) {
      // Each node has exactly one parent, so the push hands over the only
      // reference — nothing left in `built` needs releasing but the root.
      auto v = built[t.children[n.child_begin + k]];
      culebra_runtime_array_push(kids, v.tag, v.data);
    }
    auto* o = culebra_runtime_object_new();
    auto set_str = [&](JitKeyName key, std::string_view s) {
      _jit_object_set_named(
          o, key, false, TAG_STRING,
          reinterpret_cast<int64_t>(_culebra_heap_str(s)), 0, 0);
    };
    auto set_long = [&](JitKeyName key, size_t x) {
      _jit_object_set_named(o, key, false, TAG_LONG,
                                 static_cast<int64_t>(x), 0, 0);
    };
    set_str("name", n.name);
    set_str("token", n.token);
    culebra_runtime_object_set(o, "nodes", false, TAG_ARRAY,
                               reinterpret_cast<int64_t>(kids), 0, 0);
    set_long("line", n.line);
    set_long("column", n.column);
    set_long("position", n.position);
    set_long("length", n.length);
    culebra_runtime_object_set(o, "is_token", false, TAG_BOOL,
                               n.is_token ? 1 : 0, 0, 0);
    set_long("choice", n.choice);
    built[i] = _ns_adapt::v_object(o);
  }
  return built[0];
}

// cpp-peglib's load_grammar(): a = grammar, start. Answers (ok, diags,
// no_ast_opt): whether it loaded, what peglib's logger is told of it, each as
// (line, col, msg, rule), and the node names of its `no_ast_opt` rules.
inline JitValue _ns_peg_load(JitValue* a, int64_t) {
  namespace pp = culebra::pegparser;
  std::vector<pp::Diag> diags;
  auto h = pp::load(_ns_adapt::require_sv(a[0], "grammar", "StringLike"),
                    _ns_adapt::require_sv(a[1], "start"), diags);
  // Nothing below is rooted until the Tuple that is returned holds it.
  culebra::gc::Heap::CollectPause pause(_gc_heap());
  auto tuple = [](std::initializer_list<JitValue> items) {
    auto* t = culebra_runtime_tuple_new(static_cast<int64_t>(items.size()));
    for (JitValue v : items) culebra_runtime_tuple_push(t, v.tag, v.data);
    return JitValue{TAG_TUPLE, reinterpret_cast<int64_t>(t)};
  };
  auto* told = culebra_runtime_array_new();
  for (const auto& d : diags) {
    JitValue t = tuple({_ns_adapt::v_long(static_cast<int64_t>(d.line)),
                        _ns_adapt::v_long(static_cast<int64_t>(d.col)),
                        _ns_adapt::str(d.msg), _ns_adapt::str(d.rule)});
    culebra_runtime_array_push(told, t.tag, t.data);
  }
  static const std::vector<std::string> none;
  return tuple({_ns_adapt::v_bool(h != nullptr), _ns_adapt::v_array(told),
                _ns_adapt::string_array(h ? h->no_ast_opt : none)});
}

//===-- PEG callbacks: `hooks` is the Object the `PEG` module builds from a
// parser's `parser["RULE"]` members -- { actions, predicates, enter, leave }
// (each rule name -> Function) and `log`. peg.h's `std::any` payload is
// opaque to it by design (no JitValue there), so this JitAny is where a
// JitValue rides inside one: a copyable handle safe to sit inside a
// `std::any` for as long as the CollectPause the parse takes spans it (every
// value an action produces or reads lives only in refcounted, retained slots
// -- peglib's own SemanticValues vectors, which the conservative collector
// can't scan -- for the parse's duration). Composed from JitOwnedVal rather
// than holding a bare JitValue: every retain/release this needs already
// exists on that RAII type (rt_runtime.inc.h), so copying, assigning and
// destroying a JitAny adds no new hand-placed RC call for the ratchet in
// tools/checks/check_rc_discipline.sh to count.
//===------------------------------------------------------------------------//
struct JitAny {
  JitOwnedVal v;
  JitAny() : v(TAG_NIL, 0) {}
  explicit JitAny(JitValue val) : v(val) {}  // takes ownership of val's +1
  // std::any needs it, and so do the readers that leave the value where it
  // is: a predicate and a `leave` handler see values an action reads after
  // them (peg.h's _peek). Duplicating an owned reference has no path that
  // skips a retain, so this is the one the ratchet has to see.
  JitAny(const JitAny& o) : v(TAG_NIL, 0) {
    JitValue val = o.v.borrow();
    culebra_runtime_value_retain(val.tag, val.data);
    v = JitOwnedVal(val);
  }
  JitAny(JitAny&& o) noexcept : v(std::move(o.v)) {}
  JitAny& operator=(JitAny o) noexcept {  // copy-and-swap: one body, either way
    v = std::move(o.v);
    return *this;
  }
};

// Moves `a`'s own JitAny out (rather than reading it by const reference and
// retaining a second one) — safe wherever `a` is a value this call owns
// outright and won't read again.
inline JitValue _jit_peg_take_value(std::any& a) {
  return a.has_value() ? std::any_cast<JitAny>(std::move(a)).v.consume()
                       : JitValue{TAG_NIL, 0};
}

// A reference of its own to a value that stays where it is.
inline JitValue _jit_peg_copy_value(const std::any& a) {
  return a.has_value() ? JitAny(std::any_cast<const JitAny&>(a)).v.consume()
                       : JitValue{TAG_NIL, 0};
}

// One Sv (see peg.h) as the Object the `PEG` module's SemanticValues reads.
// `sv` is a fresh, single-use local, so every value moves out of it into the
// Array below rather than being retained a second time.
inline JitValue _jit_peg_sv_object(culebra::pegparser::Sv& sv) {
  auto* values = culebra_runtime_array_new();
  for (auto& v : sv.values) {
    JitValue jv = _jit_peg_take_value(v);
    culebra_runtime_array_push(values, jv.tag, jv.data);
  }
  auto* o = culebra_runtime_object_new();
  auto set_str = [&](JitKeyName key, std::string_view s) {
    _jit_object_set_named(
        o, key, false, TAG_STRING,
        reinterpret_cast<int64_t>(_culebra_heap_str(s)), 0, 0);
  };
  auto set_long = [&](JitKeyName key, size_t x) {
    _jit_object_set_named(o, key, false, TAG_LONG,
                               static_cast<int64_t>(x), 0, 0);
  };
  set_str("name", sv.name);
  set_str("sv", sv.sv);
  _ns_adapt::set_field(o, "tokens", _ns_adapt::string_array(sv.tokens));
  culebra_runtime_object_set(o, "values", false, TAG_ARRAY,
                             reinterpret_cast<int64_t>(values), 0, 0);
  set_long("line", sv.line);
  set_long("column", sv.column);
  set_long("choice", sv.choice);
  set_long("choice_count", sv.choice_count);
  return _ns_adapt::v_object(o);
}

// `o[key]` kept for the parse (_jit_keep_closure) when it is a Function, else
// empty: `o` is the program's, and a hook may take the entry out of it
// mid-parse.
inline std::shared_ptr<JitClosure> _jit_peg_keep_hook(JitObject* o,
                                                      JitKeyName key) {
  int8_t tag;
  int64_t data;
  _jit_object_get(o, key, &tag, &data);
  return tag == TAG_FUNC ? _jit_keep_closure({tag, data}) : nullptr;
}

// Calls `f(rule, fn)` for each Function `hooks[key]` names a rule for, `fn`
// kept for the parse (_jit_peg_keep_hook). A non-Function entry is skipped.
template <typename F>
inline void _jit_peg_each_callback(JitObject* hooks, JitKeyName key, F f) {
  int8_t mtag;
  int64_t mdata;
  _jit_object_get(hooks, key, &mtag, &mdata);
  if (mtag != TAG_OBJECT) return;
  auto* map = reinterpret_cast<JitObject*>(mdata);
  // object_keys() hands back a fresh, retained (+1) array of retained (+1)
  // keys; JitOwnedVal on the array itself and on each key it holds releases
  // both without a bare call living in this file.
  JitOwnedVal keys_owned{TAG_ARRAY,
                        reinterpret_cast<int64_t>(culebra_runtime_object_keys(map))};
  auto* keys = reinterpret_cast<JitArray*>(keys_owned.borrow().data);
  for (int64_t i = 0; i < keys->size; i++) {
    JitOwnedVal k{keys->items[i]};
    if (k.borrow().tag != TAG_STRING) continue;
    std::string rule(_culebra_str_view(k.borrow().tag, k.borrow().data));
    if (auto cb = _jit_peg_keep_hook(map, rule)) {
      f(std::move(rule), std::move(cb));
    }
  }
}

// A callback's arguments are handed over: the callee's frame owns them.
template <size_t N>
inline JitOwnedVal _jit_peg_call(const std::shared_ptr<JitClosure>& cb,
                                 JitValue (&&args)[N]) {
  return JitOwnedVal{_jit_invoke(cb.get(), {TAG_NO_SELF, 0}, N, args)};
}

// `hooks` as peg.h's Hooks. nil is a parse with nothing to call.
inline culebra::pegparser::Hooks _jit_peg_hooks(JitValue hooks_val) {
  namespace pp = culebra::pegparser;
  pp::Hooks out;
  if (hooks_val.tag != TAG_OBJECT) return out;
  auto* hooks = reinterpret_cast<JitObject*>(hooks_val.data);

  _jit_peg_each_callback(hooks, "actions", [&](std::string rule, std::shared_ptr<JitClosure> cb) {
    out.actions.emplace(
        std::move(rule),
        [cb = std::move(cb)](pp::Sv& sv,
                             const std::any& predicate_data) -> std::any {
          JitOwnedVal ret = _jit_peg_call(
              cb, {_jit_peg_sv_object(sv), _jit_peg_copy_value(predicate_data)});
          return std::any(JitAny(ret.consume()));
        });
  });
  out.reduces = !out.actions.empty();
  // A predicate answers the Tuple the `PEG` module makes of what the
  // program's own returned: (ok, msg, predicate_data). The Tuple itself is
  // what rides to the rule's action, which the module unwraps there: moving
  // it on takes no reference that picking its third field out would.
  _jit_peg_each_callback(hooks, "predicates", [&](std::string rule, std::shared_ptr<JitClosure> cb) {
    out.predicates.emplace(std::move(rule), [cb = std::move(cb)](
                                                pp::Sv& sv) -> pp::Verdict {
      JitOwnedVal ret = _jit_peg_call(cb, {_jit_peg_sv_object(sv)});
      JitValue r = ret.borrow();
      auto* t = reinterpret_cast<JitArray*>(r.data);
      if (r.tag != TAG_TUPLE || t->size != 3 || t->items[0].tag != TAG_BOOL) {
        throw culebra::CulebraError(
            "TypeError", "PEG: a predicate answers (Bool, String, Any)", 0, 0);
      }
      pp::Verdict v;
      v.ok = t->items[0].data != 0;
      v.msg = std::string(_culebra_str_view(t->items[1].tag, t->items[1].data));
      v.data = JitAny(ret.consume());
      return v;
    });
  });
  _jit_peg_each_callback(hooks, "enter", [&](std::string rule, std::shared_ptr<JitClosure> cb) {
    out.enter.emplace(std::move(rule), [cb = std::move(cb)](size_t pos) {
      _jit_peg_call(cb, {_ns_adapt::v_long(static_cast<int64_t>(pos))});
    });
  });
  _jit_peg_each_callback(hooks, "leave", [&](std::string rule, std::shared_ptr<JitClosure> cb) {
    out.leave.emplace(
        std::move(rule),
        [cb = std::move(cb)](size_t pos, size_t matchlen,
                             const std::any& value) {
          // peglib's size_t(-1) for a rule that did not match is -1 here too.
          _jit_peg_call(cb, {_ns_adapt::v_long(static_cast<int64_t>(pos)),
                             _ns_adapt::v_long(static_cast<int64_t>(matchlen)),
                             _jit_peg_copy_value(value)});
        });
  });
  if (auto cb = _jit_peg_keep_hook(hooks, "log")) {
    out.log = [cb = std::move(cb)](
                  size_t line, size_t col, const std::string& msg,
                  const std::string& rule) {
      _jit_peg_call(cb, {_ns_adapt::v_long(static_cast<int64_t>(line)),
                         _ns_adapt::v_long(static_cast<int64_t>(col)),
                         _ns_adapt::str(msg), _ns_adapt::str(rule)});
    };
  }
  return out;
}

// One parse for `_PEG.parse` and `_PEG.run`. `value` is what it yields: the
// start rule's reduction when a rule has an action, else the tree when
// `tree` asks for one, optimized with `optimize` as its `opt_mode` when that
// is set.
struct _JitPegParsed {
  culebra::pegparser::Parsed r;
  JitValue value{TAG_NIL, 0};
};
inline _JitPegParsed _jit_peg_run(JitValue grammar, JitValue text_val,
                                  JitValue start, JitValue packrat,
                                  JitValue hooks_val, bool tree,
                                  std::optional<bool> optimize) {
  auto h = culebra::pegparser::compile(
      _ns_adapt::require_sv(grammar, "grammar", "StringLike"),
      _ns_adapt::require_sv(start, "start"));
  bool memoize = _ns_adapt::require_bool(packrat, "packrat");
  auto text = _ns_adapt::require_sv(text_val, "text", "StringLike");
  // The whole parse, not just tree materialization: every reduction along the
  // way lives only in peglib's own SemanticValues vectors (heap buffers the
  // conservative collector can't scan), refcounted but unrooted until its
  // parent consumes it -- the same hazard `_jit_peg_tree` pauses for.
  culebra::gc::Heap::CollectPause pause(_gc_heap());
  auto hooks = _jit_peg_hooks(hooks_val);
  hooks.packrat = memoize;
  bool want_value = tree || hooks.reduces;
  _JitPegParsed out;
  out.r = culebra::pegparser::run(*h, text, hooks, optimize, want_value);
  if (out.r.ok && want_value) {
    out.value = hooks.reduces ? _jit_peg_take_value(out.r.value)
                              : _jit_peg_tree(out.r.tree);
  }
  return out;
}

// The value, or a PEGError, for the library's own grammars: a = grammar,
// text, start, optimize, packrat, path, hooks.
inline JitValue _ns_peg_parse(JitValue* a, int64_t) {
  auto path = _ns_adapt::require_sv(a[5], "path", "StringLike");
  auto optimize = _ns_adapt::require_bool(a[3], "optimize");
  auto p = _jit_peg_run(a[0], a[1], a[2], a[4], a[6], true,
                        optimize ? std::optional<bool>(true) : std::nullopt);
  if (!p.r.ok) culebra::pegparser::fail(p.r, path);
  return p.value;
}

// (ok, value), cpp-peglib's `bool parse(s, val)` with its out parameter: a =
// grammar, text, start, ast, packrat, hooks. A subject that does not parse
// is `(false, nil)`, told to `hooks.log`. `ast` is what enable_ast() was
// called with: 0 not called, 1 the tree as it is built, 2 and 3 that tree
// through optimize_ast() with `opt_mode` true and false.
inline JitValue _ns_peg_run(JitValue* a, int64_t) {
  auto ast = _ns_adapt::require_long(a[3], "ast");
  auto p = _jit_peg_run(a[0], a[1], a[2], a[4], a[5], ast != 0,
                        ast >= 2 ? std::optional<bool>(ast == 2) : std::nullopt);
  auto* tup = culebra_runtime_tuple_new(2);
  culebra_runtime_tuple_push(tup, TAG_BOOL, p.r.ok ? 1 : 0);
  culebra_runtime_tuple_push(tup, p.value.tag, p.value.data);
  return {TAG_TUPLE, reinterpret_cast<int64_t>(tup)};
}

//===-- FST: the `FST` namespace functions. Like Regex and PEG, slow-path
// adapters that build the JitArray / JitObject results directly. Every one
// takes the dictionary's byte code String as a[0] and rebuilds the matcher
// from it (fst.h measures why that beats holding a handle open), so the
// culebra classes in the FST preamble carry nothing but that String. Map and
// IndexMap share one adapter body per operation, instantiated for
// std::string and for index_t; the NsMethod table names both instantiations.
//===------------------------------------------------------------------------//

namespace _fst_adapt {

using _ns_adapt::set_field;
using _ns_adapt::str;

// A key list: Array of String, element-checked the way String.from_bytes
// checks its Longs, so the failing element is named at the same call.
inline std::vector<std::string> keys(JitValue v) {
  auto* arr = _ns_adapt::take_array(v);
  std::vector<std::string> out;
  out.reserve(arr->size);
  for (size_t i = 0; i < arr->size; i++) {
    if (arr->items[i].tag != ::TAG_STRING &&
        arr->items[i].tag != ::TAG_STRINGVIEW) {
      throw culebra::CulebraError("TypeError", "FST: keys must be Strings", 0,
                                  0);
    }
    out.emplace_back(
        _culebra_str_view(arr->items[i].tag, arr->items[i].data));
  }
  return out;
}

// One entry's value, per output type.
template <typename O> inline O value_of(JitValue v) {
  if constexpr (std::is_same_v<O, std::string>) {
    if (v.tag != ::TAG_STRING && v.tag != ::TAG_STRINGVIEW) {
      throw culebra::CulebraError("TypeError",
                                  "FST: Map values must be Strings", 0, 0);
    }
    return std::string(_culebra_str_view(v.tag, v.data));
  } else {
    if (v.tag != ::TAG_LONG) {
      throw culebra::CulebraError("TypeError",
                                  "FST: IndexMap values must be Longs", 0, 0);
    }
    auto n = _ns_adapt::take_long(v);
    if (n < culebra::fstdict::kIndexMin || n > culebra::fstdict::kIndexMax) {
      throw culebra::CulebraError(
          "ValueError",
          culebra::format("FST: IndexMap value {} is outside 0..{}", n,
                          culebra::fstdict::kIndexMax),
          0, 0);
    }
    return static_cast<culebra::fstdict::index_t>(n);
  }
}

// An entries argument: an Object, whose keys are the dictionary's. A
// non-String key lives in the sidecar rather than in the shape, so reject one
// outright instead of compiling a dictionary that silently lacks it.
template <typename O>
inline std::vector<std::pair<std::string, O>> entries(JitValue v) {
  auto* obj = _ns_adapt::take_object(v);
  if (obj->non_string_props && !obj->non_string_props->empty()) {
    throw culebra::CulebraError("TypeError", "FST: keys must be Strings", 0, 0);
  }
  std::vector<std::pair<std::string, O>> out;
  out.reserve(obj->prop_size());
  for (size_t i = 0; i < obj->prop_size(); i++) {
    out.emplace_back(std::string(obj->prop_name(i)),
                     value_of<O>(obj->slots[i].value));
  }
  return out;
}

template <typename O> inline JitValue surfaced(const O& v) {
  if constexpr (std::is_same_v<O, std::string>) {
    return str(v);
  } else {
    return _ns_adapt::v_long(static_cast<int64_t>(v));
  }
}


template <typename O>
inline JitValue entry_array(
    const std::vector<culebra::fstdict::Entry<O>>& list) {
  auto* arr = culebra_runtime_array_new_reserved(list.size());
  for (const auto& e : list) {
    auto* o = culebra_runtime_object_new();
    set_field(o, "key", str(e.key));
    set_field(o, "value", surfaced<O>(e.value));
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return _ns_adapt::v_array(arr);
}

// The edit budget is a count; the three costs must be positive, since a
// zero-cost edit lets the automaton accept without bound.
inline size_t budget(JitValue v, const char* param) {
  auto n = _ns_adapt::require_long(v, param);
  if (n < 0) {
    throw culebra::CulebraError(
        "ValueError", culebra::format("FST: {} must be >= 0", param), 0, 0);
  }
  return static_cast<size_t>(n);
}
inline size_t cost(JitValue v, const char* param) {
  auto n = _ns_adapt::require_long(v, param);
  if (n < 1) {
    throw culebra::CulebraError(
        "ValueError", culebra::format("FST: {} must be >= 1", param), 0, 0);
  }
  return static_cast<size_t>(n);
}

inline std::string_view bytecode(JitValue v) {
  return _ns_adapt::require_sv(v, "bytecode", "StringLike");
}

}  // namespace _fst_adapt

// _Dir — the natives behind the Dir module (src/preambles/dir.cul). The
// path rule every kind of Dir answers by: the normalized relative path, or
// nil for one that is not inside the directory (vfs.h dir_path_normalize).
inline JitValue _ns_dir_normalize(JitValue* a, int64_t) {
  std::string out;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(a[0], "path"), out))
    return _ns_adapt::v_nil();
  return _ns_adapt::str(out);
}

// `_Dir.mark(self, kind)`, from a Dir class's constructor: the class says
// which kind it is on its meta, once for all its instances (dir_kind).
inline JitValue _ns_dir_mark(JitValue* a, int64_t) {
  auto kind = _ns_adapt::require_sv(a[1], "kind");
  int8_t k = kind == "disk"       ? int8_t(culebra::DirKind::Disk)
             : kind == "memory"   ? int8_t(culebra::DirKind::Memory)
             : kind == "embedded" ? int8_t(culebra::DirKind::Embedded)
             : kind == "zip"      ? int8_t(culebra::DirKind::Zip)
                                  : int8_t(culebra::DirKind::None);
  JitObject* meta = a[0].tag == TAG_OBJECT
                        ? reinterpret_cast<JitObject*>(a[0].data)->proto()
                        : nullptr;
  if (!meta || !meta->is_class_meta || !meta->specials || !k)
    culebra::throw_runtime_error_at(
        "TypeError", "_Dir.mark: expects a class instance and a Dir kind", 0,
        0);
  meta->specials->dir_kind = k;
  return _ns_adapt::v_nil();
}

// The reads behind Dir.embedded and Dir.disk (src/preambles/dir.cul), over
// the C++ Dir each is (vfs.h): `path` is the user's, normalized here. A path
// that is not there — absent, or outside the directory (a null Dir) —
// answers false / nil; the class raises the IOError, worded like every Dir.
// A file that is there and cannot be read is an IOError here.
inline JitValue _dir_read(const culebra::Dir* d, std::string_view p) {
  std::string out;
  if (d && d->read(p, out)) return _ns_adapt::str(out);
  if (d && d->is_file(p))
    culebra::throw_runtime_error_at(
        "IOError", culebra::format("Dir.read: cannot read '{}'", p), 0, 0);
  return _ns_adapt::v_nil();
}
inline JitValue _dir_list_dir(const culebra::Dir* d, std::string_view p) {
  std::vector<std::string> names;
  if (!d || !d->list_dir(p, names)) return _ns_adapt::v_nil();
  return _ns_adapt::string_array(names);
}
inline JitValue _dir_is_file(const culebra::Dir* d, std::string_view p) {
  return {TAG_BOOL, d && d->is_file(p) ? 1 : 0};
}
inline JitValue _dir_is_dir(const culebra::Dir* d, std::string_view p) {
  return {TAG_BOOL, d && d->is_dir(p) ? 1 : 0};
}
inline JitValue _dir_size(const culebra::Dir* d, std::string_view p) {
  std::uintmax_t n = 0;
  return d && d->size(p, n) ? JitValue{TAG_LONG, static_cast<int64_t>(n)}
                            : _ns_adapt::v_nil();
}
// `_Dir.embedded_*(name, path)`.
template <JitValue (*Op)(const culebra::Dir*, std::string_view)>
inline JitValue _ns_dir_embedded(JitValue* a, int64_t) {
  auto name = _ns_adapt::require_sv(a[0], "name");
  std::string rel;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(a[1], "path"), rel))
    return Op(nullptr, rel);
  return Op(culebra::open_embed_dir(std::string(name)).get(), rel);
}
// `_Dir.disk_*(real, path)`: `real` is the root's real path, which the
// DiskDir took when it was made.
inline culebra::RootDir _dir_disk_root(JitValue real) {
  return culebra::RootDir(
      std::filesystem::path(_ns_adapt::require_sv(real, "real")));
}
template <JitValue (*Op)(const culebra::Dir*, std::string_view)>
inline JitValue _ns_dir_disk(JitValue* a, int64_t) {
  auto root = _dir_disk_root(a[0]);
  std::string rel;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(a[1], "path"), rel))
    return Op(nullptr, rel);
  return Op(&root, rel);
}
inline JitValue _ns_dir_disk_files(JitValue* a, int64_t) {
  return _ns_adapt::string_array(_dir_disk_root(a[0]).files());
}
// `_Dir.embedded_read_at(name, path, at, size)` and `_Dir.disk_read_at(real,
// path, at, size)`: those bytes of the file, without the rest of it; nil
// when it is not there or they are not all in it (the class has looked at
// both, so that is a file that changed under it).
inline JitValue _dir_read_at(const culebra::Dir* d, std::string_view p,
                             JitValue* a) {
  const int64_t at = _ns_adapt::require_long(a[2], "at");
  const int64_t n = _ns_adapt::require_long(a[3], "size");
  std::string out;
  if (d && at >= 0 && n >= 0 &&
      d->read_at(p, static_cast<std::uintmax_t>(at),
                 static_cast<std::uintmax_t>(n), out))
    return _ns_adapt::str(out);
  return _ns_adapt::v_nil();
}
inline JitValue _ns_dir_embedded_read_at(JitValue* a, int64_t) {
  auto name = _ns_adapt::require_sv(a[0], "name");
  std::string rel;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(a[1], "path"), rel))
    return _dir_read_at(nullptr, rel, a);
  return _dir_read_at(culebra::open_embed_dir(std::string(name)).get(), rel, a);
}
inline JitValue _ns_dir_disk_read_at(JitValue* a, int64_t) {
  auto root = _dir_disk_root(a[0]);
  std::string rel;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(a[1], "path"), rel))
    return _dir_read_at(nullptr, rel, a);
  return _dir_read_at(&root, rel, a);
}

// The archives Dir.zip opened, by the id a ZipArchive holds. Per Runtime, so
// no other thread reaches one, and the Runtime's end closes what the program
// left open. An id is unique in the process: a ZipArchive sent to an isolate
// keeps its id, and the receiving Runtime opens the archive again under it
// (_dir_zip_open_of).
struct _DirZipTable {
  struct Open {
    culebra::zip::Reader* reader;
    culebra::zip::Index index;
  };
  std::unordered_map<int64_t, Open> entries;
  ~_DirZipTable() {
    for (auto& [_, a] : entries) culebra::zip::close(a.reader);
  }
};
inline std::atomic<int64_t> g_dir_zip_next_id{1};
inline _DirZipTable& _dir_zip_table() {
  return culebra::runtime_substate<_DirZipTable>(culebra::kSlotZipArchives);
}

[[noreturn]] inline void _dir_zip_throw(const char* kind,
                                        const std::string& msg) {
  culebra::throw_runtime_error_at(kind, msg, 0, 0);
}

inline _DirZipTable::Open& _dir_zip_register(culebra::zip::Opened o,
                                             const std::string& what,
                                             int64_t id) {
  if (!o.reader) _dir_zip_throw("ValueError", "Dir.zip: " + what + o.error);
  return _dir_zip_table()
      .entries.emplace(id, _DirZipTable::Open{o.reader, std::move(o.index)})
      .first->second;
}
inline JitValue _dir_zip_register_new(culebra::zip::Opened o,
                                      const std::string& what) {
  int64_t id = g_dir_zip_next_id++;
  _dir_zip_register(std::move(o), what, id);
  return {TAG_LONG, id};
}
// A missing or unreadable archive file is an IOError, like any file read.
inline void _dir_zip_need_file(const std::string& path) {
  culebra::io_record(culebra::IoKind::Read, path);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec))
    _dir_zip_throw("IOError", "Dir.zip: no such file '" + path + "'");
  if (!std::ifstream(path, std::ios::binary))
    _dir_zip_throw("IOError", "Dir.zip: cannot open '" + path + "'");
}

// The open archive of the ZipArchive `self`. One this Runtime has not opened
// yet arrived from another isolate: it opens here, from its `path` or its
// `bytes`, under the id it carries. A nil id is a closed archive.
inline _DirZipTable::Open& _dir_zip_open_of(JitValue self) {
  if (self.tag != TAG_OBJECT)
    _dir_zip_throw("TypeError", "Dir.zip: expects a ZipArchive");
  auto* o = reinterpret_cast<JitObject*>(self.data);
  JitValue id = _jit_slot_or_nil(o, "_id");
  if (id.tag != TAG_LONG)
    _dir_zip_throw("ClosedError", "Dir.zip: the archive is closed");
  auto& t = _dir_zip_table();
  if (auto it = t.entries.find(id.data); it != t.entries.end())
    return it->second;
  JitValue path = _jit_slot_or_nil(o, "path");
  if (path.tag != TAG_NIL) {
    std::string p = _ns_adapt::require_str(path, "path");
    _dir_zip_need_file(p);
    return _dir_zip_register(culebra::zip::open_file(p), "'" + p + "': ",
                             id.data);
  }
  return _dir_zip_register(
      culebra::zip::open_bytes(
          _ns_adapt::require_sv(_jit_slot_or_nil(o, "bytes"), "bytes")),
      "", id.data);
}

// `_Dir.zip_open(path)`: a missing or unreadable file is an IOError, like any
// file read; one that is there and holds no archive is a ValueError, with the
// reason.
inline JitValue _ns_dir_zip_open(JitValue* a, int64_t) {
  std::string path = _ns_adapt::require_str(a[0], "path");
  _dir_zip_need_file(path);
  return _dir_zip_register_new(culebra::zip::open_file(path),
                               "'" + path + "': ");
}
// `_Dir.zip_open_bytes(bytes)`: the archive reads the caller's String in
// place (the ZipArchive keeps it as its `bytes`), nothing is copied.
inline JitValue _ns_dir_zip_open_bytes(JitValue* a, int64_t) {
  return _dir_zip_register_new(
      culebra::zip::open_bytes(_ns_adapt::require_sv(a[0], "bytes")), "");
}

// The entry of `path`, or null: absent, or outside the archive.
inline const std::pair<const std::string, culebra::zip::Entry>* _dir_zip_find(
    _DirZipTable::Open& z, JitValue path) {
  std::string key;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(path, "path"), key))
    return nullptr;
  auto it = z.index.files.find(key);
  return it == z.index.files.end() ? nullptr : &*it;
}
inline const culebra::zip::Entry* _dir_zip_entry(_DirZipTable::Open& z,
                                                 JitValue path) {
  const auto* found = _dir_zip_find(z, path);
  return found ? &found->second : nullptr;
}
// `_Dir.zip_read(self, path)`: an archive in memory reads the `bytes` the
// ZipArchive holds now; anything but a String reads as no archive at all.
inline JitValue _ns_dir_zip_read(JitValue* a, int64_t) {
  auto& z = _dir_zip_open_of(a[0]);
  const auto* found = _dir_zip_find(z, a[1]);
  if (!found) return _ns_adapt::v_nil();
  JitValue held =
      _jit_slot_or_nil(reinterpret_cast<JitObject*>(a[0].data), "bytes");
  std::string_view bytes = _culebra_str_view(held.tag, held.data);
  std::string out, err;
  if (!culebra::zip::read(z.reader, bytes, found->second, found->first, out,
                          err))
    _dir_zip_throw("ValueError",
                   culebra::format("Dir.zip: '{}': {}",
                                   _ns_adapt::require_sv(a[1], "path"), err));
  return _ns_adapt::str(out);
}
inline JitValue _ns_dir_zip_is_file(JitValue* a, int64_t) {
  return {TAG_BOOL, _dir_zip_entry(_dir_zip_open_of(a[0]), a[1]) ? 1 : 0};
}
inline JitValue _ns_dir_zip_is_dir(JitValue* a, int64_t) {
  auto& z = _dir_zip_open_of(a[0]);
  std::string key;
  bool in = culebra::dir_path_normalize(_ns_adapt::require_sv(a[1], "path"),
                                        key) &&
            z.index.is_dir(key);
  return {TAG_BOOL, in ? 1 : 0};
}
inline JitValue _ns_dir_zip_list_dir(JitValue* a, int64_t) {
  auto& z = _dir_zip_open_of(a[0]);
  std::string key;
  std::vector<std::string> names;
  if (!culebra::dir_path_normalize(_ns_adapt::require_sv(a[1], "path"), key) ||
      !z.index.list_dir(key, names))
    return _ns_adapt::v_nil();
  return _ns_adapt::string_array(names);
}
inline JitValue _ns_dir_zip_size(JitValue* a, int64_t) {
  const auto* e = _dir_zip_entry(_dir_zip_open_of(a[0]), a[1]);
  return e ? JitValue{TAG_LONG, static_cast<int64_t>(e->size)}
           : _ns_adapt::v_nil();
}
inline JitValue _ns_dir_zip_files(JitValue* a, int64_t) {
  // A std::map: its keys come sorted by bytes.
  return _ns_adapt::string_array(std::views::keys(_dir_zip_open_of(a[0]).index.files));
}
// `_Dir.zip_close(id)`: closing twice, an archive this Runtime never opened,
// or a ZipArchive whose constructor never got an id, is a no-op.
inline JitValue _ns_dir_zip_close(JitValue* a, int64_t) {
  auto& t = _dir_zip_table();
  if (a[0].tag == TAG_LONG) {
    if (auto it = t.entries.find(a[0].data); it != t.entries.end()) {
      auto* r = it->second.reader;
      t.entries.erase(it);
      culebra::zip::close(r);
    }
  }
  return _ns_adapt::v_nil();
}

// What a Dir module instance is made of, read off its fields: `_real` for
// Dir.disk, `contents` for Dir.memory, `name` for Dir.embedded, `path` or
// `bytes` for Dir.zip. The copy owns everything it reads — a memory Dir's
// contents and an archive's bytes are copied once, an archive file is opened
// again — so it lives as long as its owner wants, on any thread.
inline std::unique_ptr<culebra::Dir> _dir_rebuild(JitObject* o) {
  auto field = [o](JitKeyName name) { return _jit_slot_or_nil(o, name); };
  auto text = [&]<size_t N>(const char (&name)[N]) {
    return _ns_adapt::require_str(field(name), name);
  };
  switch (static_cast<culebra::DirKind>(_jit_meta_dir_kind(o))) {
    case culebra::DirKind::Disk:
      return std::make_unique<culebra::RootDir>(
          std::filesystem::path(text("_real")));
    case culebra::DirKind::Memory: {
      JitValue c = field("contents");
      if (c.tag != TAG_OBJECT)
        culebra::throw_runtime_error_at(
            "TypeError", "Dir.memory: its contents are not an Object", 0, 0);
      auto* co = reinterpret_cast<JitObject*>(c.data);
      std::map<std::string, std::string> files;
      for (size_t i = 0; i < co->prop_size(); i++) {
        std::string key(co->prop_name(i));
        files.emplace(key, _ns_adapt::require_sv(co->slots[i].value, key.c_str()));
      }
      return std::make_unique<culebra::MapDir>(std::move(files));
    }
    case culebra::DirKind::Embedded:
      return culebra::open_embed_dir(text("name"));
    case culebra::DirKind::Zip: {
      if (field("_id").tag != TAG_LONG)
        _dir_zip_throw("ClosedError", "Dir.zip: the archive is closed");
      std::string error;
      std::unique_ptr<culebra::zip::ZipDir> z;
      if (field("path").tag != TAG_NIL) {
        std::string path = text("path");
        _dir_zip_need_file(path);
        z = culebra::zip::ZipDir::open_file(path, error);
        if (!z) _dir_zip_throw("ValueError", "Dir.zip: '" + path + "': " + error);
      } else {
        z = culebra::zip::ZipDir::open_bytes(text("bytes"), error);
        if (!z) _dir_zip_throw("ValueError", "Dir.zip: " + error);
      }
      return z;
    }
    default:
      return nullptr;
  }
}

inline JitValue _ns_fst_compile_set(JitValue* a, int64_t) {
  return _fst_adapt::str(culebra::fstdict::compile_set(
      _fst_adapt::keys(a[0]), _ns_adapt::require_bool(a[1], "sorted")));
}
inline JitValue _ns_fst_compile_auto_index(JitValue* a, int64_t) {
  return _fst_adapt::str(culebra::fstdict::compile_auto_index(
      _fst_adapt::keys(a[0]), _ns_adapt::require_bool(a[1], "sorted")));
}
template <typename O> inline JitValue _ns_fst_compile_map(JitValue* a, int64_t) {
  return _fst_adapt::str(culebra::fstdict::compile_map<O>(
      _fst_adapt::entries<O>(a[0]), _ns_adapt::require_bool(a[1], "sorted")));
}

inline JitValue _ns_fst_set_check(JitValue* a, int64_t) {
  culebra::fstdict::set_check(_fst_adapt::bytecode(a[0]));
  return _ns_adapt::v_nil();
}
inline JitValue _ns_fst_set_contains(JitValue* a, int64_t) {
  return _ns_adapt::v_bool(culebra::fstdict::set_contains(
      _fst_adapt::bytecode(a[0]), _ns_adapt::require_sv(a[1], "key",
                                                        "StringLike")));
}
inline JitValue _ns_fst_set_common_prefix_search(JitValue* a, int64_t) {
  auto lengths = culebra::fstdict::set_common_prefix_search(
      _fst_adapt::bytecode(a[0]), _ns_adapt::require_sv(a[1], "text",
                                                        "StringLike"));
  auto* arr = culebra_runtime_array_new_reserved(lengths.size());
  for (auto len : lengths) {
    culebra_runtime_array_push(arr, TAG_LONG, static_cast<int64_t>(len));
  }
  return _ns_adapt::v_array(arr);
}
// nil, not 0, for "nothing matched": a key is never empty (EmptyKey is a
// compile error), so a real 0-length prefix hit cannot occur.
inline JitValue _ns_fst_set_longest_common_prefix_search(JitValue* a, int64_t) {
  auto len = culebra::fstdict::set_longest_common_prefix_search(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "text", "StringLike"));
  return len ? _ns_adapt::v_long(static_cast<int64_t>(len))
             : _ns_adapt::v_nil();
}
inline JitValue _ns_fst_set_predictive_search(JitValue* a, int64_t) {
  return _ns_adapt::string_array(culebra::fstdict::set_predictive_search(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "prefix", "StringLike")));
}
inline JitValue _ns_fst_set_edit_distance_search(JitValue* a, int64_t) {
  return _ns_adapt::string_array(culebra::fstdict::set_edit_distance_search(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "word", "StringLike"),
      _fst_adapt::budget(a[2], "max_edits"),
      _fst_adapt::cost(a[3], "insert_cost"),
      _fst_adapt::cost(a[4], "delete_cost"),
      _fst_adapt::cost(a[5], "replace_cost")));
}
inline JitValue _ns_fst_set_suggest(JitValue* a, int64_t) {
  auto ranked = culebra::fstdict::set_suggest(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "word", "StringLike"));
  auto* arr = culebra_runtime_array_new_reserved(ranked.size());
  for (const auto& r : ranked) {
    auto* o = culebra_runtime_object_new();
    _fst_adapt::set_field(o, "ratio", _ns_adapt::v_float(r.ratio));
    _fst_adapt::set_field(o, "key", _fst_adapt::str(r.key));
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return _ns_adapt::v_array(arr);
}

template <typename O> inline JitValue _ns_fst_map_check(JitValue* a, int64_t) {
  culebra::fstdict::map_check<O>(_fst_adapt::bytecode(a[0]));
  return _ns_adapt::v_nil();
}
template <typename O> inline JitValue _ns_fst_map_get(JitValue* a, int64_t) {
  O out{};
  if (!culebra::fstdict::map_get<O>(
          _fst_adapt::bytecode(a[0]),
          _ns_adapt::require_sv(a[1], "key", "StringLike"), out)) {
    return _ns_adapt::v_nil();
  }
  return _fst_adapt::surfaced<O>(out);
}
template <typename O>
inline JitValue _ns_fst_map_common_prefix_search(JitValue* a, int64_t) {
  auto hits = culebra::fstdict::map_common_prefix_search<O>(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "text", "StringLike"));
  auto* arr = culebra_runtime_array_new_reserved(hits.size());
  for (const auto& hit : hits) {
    auto* o = culebra_runtime_object_new();
    _fst_adapt::set_field(o, "length",
                          _ns_adapt::v_long(static_cast<int64_t>(hit.length)));
    _fst_adapt::set_field(o, "value", _fst_adapt::surfaced<O>(hit.value));
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return _ns_adapt::v_array(arr);
}
template <typename O>
inline JitValue _ns_fst_map_longest_common_prefix_search(JitValue* a, int64_t) {
  O out{};
  auto len = culebra::fstdict::map_longest_common_prefix_search<O>(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "text", "StringLike"), out);
  if (!len) return _ns_adapt::v_nil();
  auto* o = culebra_runtime_object_new();
  _fst_adapt::set_field(o, "length",
                        _ns_adapt::v_long(static_cast<int64_t>(len)));
  _fst_adapt::set_field(o, "value", _fst_adapt::surfaced<O>(out));
  return _ns_adapt::v_object(o);
}
template <typename O>
inline JitValue _ns_fst_map_predictive_search(JitValue* a, int64_t) {
  return _fst_adapt::entry_array<O>(
      culebra::fstdict::map_predictive_search<O>(
          _fst_adapt::bytecode(a[0]),
          _ns_adapt::require_sv(a[1], "prefix", "StringLike")));
}
template <typename O>
inline JitValue _ns_fst_map_edit_distance_search(JitValue* a, int64_t) {
  return _fst_adapt::entry_array<O>(
      culebra::fstdict::map_edit_distance_search<O>(
          _fst_adapt::bytecode(a[0]),
          _ns_adapt::require_sv(a[1], "word", "StringLike"),
          _fst_adapt::budget(a[2], "max_edits"),
          _fst_adapt::cost(a[3], "insert_cost"),
          _fst_adapt::cost(a[4], "delete_cost"),
          _fst_adapt::cost(a[5], "replace_cost")));
}
template <typename O> inline JitValue _ns_fst_map_suggest(JitValue* a, int64_t) {
  auto ranked = culebra::fstdict::map_suggest<O>(
      _fst_adapt::bytecode(a[0]),
      _ns_adapt::require_sv(a[1], "word", "StringLike"));
  auto* arr = culebra_runtime_array_new_reserved(ranked.size());
  for (const auto& r : ranked) {
    auto* o = culebra_runtime_object_new();
    _fst_adapt::set_field(o, "ratio", _ns_adapt::v_float(r.ratio));
    _fst_adapt::set_field(o, "key", _fst_adapt::str(r.key));
    _fst_adapt::set_field(o, "value", _fst_adapt::surfaced<O>(r.value));
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return _ns_adapt::v_array(arr);
}

//===-- Search: the `Search` namespace. An index is a live native handle over
// search.h's value-neutral core — the SQLite/Net shape rather than FST's, so
// that the engine's in-memory state has an owner and a deterministic close.
// This layer only does the JitValue/JitObject marshalling.
//===------------------------------------------------------------------------//

// A Segmenter: the id of its model in the segmenter table.
inline void _jit_search_segmenter_fill(JitObject* meta);
inline constexpr JitIdHandleSpec kSegmenterHandle{"Segmenter", _jit_search_segmenter_fill};

namespace _search_adapt {

inline int64_t id(JitValue self) { return _jit_id_of(self, kSegmenterHandle); }

// Where Search.segmenter keeps the models it fetches: `Sys.data_dir("culebra")
// /models`, asked about on the terminal, fetched through the Http namespace's
// client. `CULEBRA_OFFLINE` set to anything but `0` turns a miss into the hint
// without asking (a build box with no network, or one that must not use it).
inline culebra::search::ModelStore default_model_store() {
  culebra::search::ModelStore store;
  store.dir =
      std::filesystem::path(culebra::_sys_data_dir("culebra", 0, 0)) / "models";
  const char* offline = std::getenv("CULEBRA_OFFLINE");
  store.offline = offline && *offline && std::string_view(offline) != "0";
  store.confirm = [](std::string_view q) { return culebra::confirm_on_tty(q); };
  store.fetch = [](const std::string& url, std::string& body,
                   std::string& err) {
#if defined(CULEBRA_HTTP_ENABLED)
    return culebra::http::download(url, body, err);
#else
    (void)url, (void)body;
    err = "this build has no HTTP support";
    return false;
#endif
  };
  return store;
}

// Whether `v` (the analyzer's `splitter`) is a Segmenter.
inline bool is_segmenter(JitValue v) {
  return _jit_id_handle_in(v, {&kSegmenterHandle}) != nullptr;
}

// The class name a wrapped handle shows, for an index's shape. Empty when
// `v` is not such a handle — only a wrapped class carries a C++ type.
inline std::string foreign_class_name(JitValue v) {
  if (v.tag != TAG_OBJECT) return {};
  auto* h = reinterpret_cast<JitObject*>(v.data);
  if (_jit_meta_foreign_state_fn(h) < 0) return {};
  const char* name = _jit_meta_class_name(h);
  return name ? std::string(name) : std::string();
}

// A wrapped C++ splitter in the analyzer's `splitter` slot: a handle of a
// class deriving from ISplitter (wrap.h). Resolved at every call, so a handle
// dropped after the index was built raises ClosedError at the next add or
// search, as any use of a dropped instance does -- the instance is the
// wrapper's, unlike a Segmenter's model, which the index shares. `v`
// is kept on the index handle, as the closure hooks are (see make_analyzer).
inline culebra::search::Analyzer::NativeSplitter foreign_splitter(JitValue v) {
  auto of = culebra::wrapped_implementer<culebra::search::ISplitter>(v);
  if (!of) return nullptr;
  return [v, of](std::string_view text, size_t offset,
                 const culebra::search::SplitEmit& emit) {
    return of(v)->split(text, offset, emit);
  };
}

using _ns_adapt::set_field;

inline JitValue hits(const std::vector<culebra::search::Hit>& list) {
  auto* arr = culebra_runtime_array_new_reserved(list.size());
  for (const auto& h : list) {
    auto* o = culebra_runtime_object_new();
    set_field(o, "key", _ns_adapt::v_string(_culebra_heap_str(h.key)));
    set_field(o, "score", _ns_adapt::v_float(h.score));
    auto* ranges = culebra_runtime_array_new_reserved(h.ranges.size());
    for (const auto& r : h.ranges) {
      auto* ro = culebra_runtime_object_new();
      set_field(ro, "position",
                _ns_adapt::v_long(static_cast<int64_t>(r.position)));
      set_field(ro, "length",
                _ns_adapt::v_long(static_cast<int64_t>(r.length)));
      culebra_runtime_array_push(ranges, TAG_OBJECT,
                                 reinterpret_cast<int64_t>(ro));
    }
    set_field(o, "ranges", _ns_adapt::v_array(ranges));
    culebra_runtime_array_push(arr, TAG_OBJECT, reinterpret_cast<int64_t>(o));
  }
  return _ns_adapt::v_array(arr);
}

// How an analyzer is described in a saved index. One place, so that an
// omitted analyzer and an empty one cannot describe themselves differently
// (they are the same analyzer).
inline std::string analyzer_shape(std::string_view splitter,
                                  bool custom_normalizer, size_t filters) {
  return culebra::format("splitter={};normalizer={};filters={}", splitter,
                         custom_normalizer ? "closure" : "builtin", filters);
}

// A culebra analyzer object as the value-neutral hooks search.h asks for.
// What the hooks reach raw -- the closures (called through _culebra_invoke1)
// and a wrapped splitter's handle -- goes into `kept`, the index handle's
// (JitSearchIndex): the program can assign the analyzer's fields meanwhile.
// A segmenter is not in it: the index copies its model.
inline culebra::search::Analyzer make_analyzer(JitValue v,
                                               std::vector<JitValue>& kept) {
  culebra::search::Analyzer analyzer;
  auto keep = [&kept](JitValue x) {
    culebra_runtime_value_retain(x.tag, x.data);
    kept.push_back(x);
  };
  // A Function the index calls raw, kept.
  auto keep_fn = [&](JitValue fn) {
    keep(fn);
    return reinterpret_cast<JitClosure*>(fn.data);
  };
  if (v.tag == TAG_NIL) {
    analyzer.shape = analyzer_shape("builtin", false, 0);
    return analyzer;
  }
  if (v.tag != TAG_OBJECT) {
    throw culebra::CulebraError(
        "TypeError", "Search: analyzer must be a Search.Analyzer or nil",
        _jit_thread.call_line, _jit_thread.call_col);
  }
  auto* obj = reinterpret_cast<JitObject*>(v.data);

  auto field = [&](JitKeyName name) -> JitValue {
    int8_t tag = TAG_NIL;
    int64_t data = 0;
    _jit_object_get(obj, name, &tag, &data);
    return {tag, data};
  };
  auto hook = [&](JitKeyName name, const char* expected = "a Function")
      -> JitClosure* {
    auto v = field(name);
    if (v.tag == TAG_NIL) return nullptr;
    if (v.tag != TAG_FUNC) {
      throw culebra::CulebraError(
          "TypeError",
          culebra::format("Search: analyzer {} must be {}", name.view(),
                          expected),
          _jit_thread.call_line, _jit_thread.call_col);
    }
    return keep_fn(v);
  };
  auto called = [](JitClosure* cb, std::string_view arg) {
    JitOwnedVal in{_ns_adapt::v_string(_culebra_heap_str(arg))};
    return JitOwnedVal{_culebra_invoke1(cb, in.consume())};
  };
  auto type_error = [](const char* what) -> std::string {
    return culebra::format("Search: {}", what);
  };

  if (auto* cb = hook("normalizer")) {
    analyzer.normalizer = [cb, called,
                           type_error](std::string_view s) -> std::string {
      auto ret = called(cb, s);
      auto rv = ret.borrow();
      if (rv.tag != TAG_STRING && rv.tag != TAG_STRINGVIEW) {
        throw culebra::CulebraError(
            "TypeError", type_error("a normalizer must return a String"),
            _jit_thread.call_line, _jit_thread.call_col);
      }
      return std::string(_culebra_str_view(rv.tag, rv.data));
    };
  }

  // The splitter slot takes a closure, a Segmenter or a wrapped
  // C++ splitter's handle.
  //
  // Each branch also names itself in `analyzer.shape`, which a saved index
  // records: the hooks are std::functions with no identity to compare, so
  // what a file can say is which kind of splitter cut its terms, which model
  // or which wrapped class it was, and how many filters ran. See
  // Analyzer::shape.
  std::string splitter_shape = "builtin";
  if (auto seg = field("splitter"); is_segmenter(seg)) {
    analyzer.segmenter = id(seg);
    splitter_shape =
        "model:" + culebra::search::segmenter_model_tag(analyzer.segmenter);
  } else if (auto native = foreign_splitter(seg)) {
    keep(seg);
    analyzer.native_splitter = std::move(native);
    splitter_shape = "native:" + foreign_class_name(seg);
  } else if (auto* cb = hook("splitter",
                             "a Function, a Segmenter or a wrapped "
                             "splitter")) {
    splitter_shape = "closure";
    analyzer.splitter =
        [cb, called, type_error](
            std::string_view text,
            const culebra::search::Analyzer::Emit& emit) {
          auto ret = called(cb, text);
          auto rv = ret.borrow();
          if (rv.tag != TAG_ARRAY) {
            throw culebra::CulebraError(
                "TypeError",
                type_error("a splitter must return an Array of "
                           "{term, position, length}"),
                _jit_thread.call_line, _jit_thread.call_col);
          }
          auto* arr = reinterpret_cast<JitArray*>(rv.data);
          for (int64_t i = 0; i < arr->size; i++) {
            auto item = arr->items[i];
            if (item.tag != TAG_OBJECT) {
              throw culebra::CulebraError(
                  "TypeError",
                  type_error("a splitter must return an Array of "
                             "{term, position, length}"),
                  _jit_thread.call_line, _jit_thread.call_col);
            }
            auto* o = reinterpret_cast<JitObject*>(item.data);
            int8_t tag = TAG_NIL;
            int64_t data = 0;
            culebra_runtime_object_get(o, "term", &tag, &data);
            if (tag != TAG_STRING && tag != TAG_STRINGVIEW) {
              throw culebra::CulebraError(
                  "TypeError", type_error("a split piece needs a String term"),
                  _jit_thread.call_line, _jit_thread.call_col);
            }
            auto term = _culebra_str_view(tag, data);
            auto span = [&](JitKeyName name) -> size_t {
              int8_t t = TAG_NIL;
              int64_t d = 0;
              _jit_object_get(o, name, &t, &d);
              if (t != TAG_LONG || d < 0) {
                throw culebra::CulebraError(
                    "TypeError",
                    culebra::format(
                        "Search: a split piece needs a Long {} >= 0",
                        name.view()),
                    _jit_thread.call_line, _jit_thread.call_col);
              }
              return static_cast<size_t>(d);
            };
            emit(term, span("position"), span("length"));
          }
        };
  }

  int8_t tag = TAG_NIL;
  int64_t data = 0;
  culebra_runtime_object_get(obj, "filters", &tag, &data);
  if (tag == TAG_ARRAY) {
    auto* arr = reinterpret_cast<JitArray*>(data);
    for (int64_t i = 0; i < arr->size; i++) {
      if (arr->items[i].tag != TAG_FUNC) {
        throw culebra::CulebraError(
            "TypeError", type_error("filters must be an Array of Functions"),
            _jit_thread.call_line, _jit_thread.call_col);
      }
      auto* cb = keep_fn(arr->items[i]);
      analyzer.filters.push_back(
          [cb, called, type_error](std::string& term) -> bool {
            auto ret = called(cb, term);
            auto rv = ret.borrow();
            if (rv.tag == TAG_NIL) {
              return false;  // dropped, and the position gap closes behind it
            }
            if (rv.tag != TAG_STRING && rv.tag != TAG_STRINGVIEW) {
              throw culebra::CulebraError(
                  "TypeError",
                  type_error("a filter must return a String or nil"),
                  _jit_thread.call_line, _jit_thread.call_col);
            }
            term.assign(_culebra_str_view(rv.tag, rv.data));
            return true;
          });
    }
  } else if (tag != TAG_NIL) {
    throw culebra::CulebraError(
        "TypeError", type_error("filters must be an Array of Functions"),
        _jit_thread.call_line, _jit_thread.call_col);
  }

  analyzer.shape = analyzer_shape(splitter_shape, analyzer.normalizer != nullptr,
                                  analyzer.filters.size());
  return analyzer;
}

}  // namespace _search_adapt

// A Search index handle's C++ half: the index's id and what its analyzer's
// hooks reach raw (make_analyzer), each an edge of the handle. The handle
// owns the index: closed by close/drop, or by this destructor when no drop
// ran (program exit), so the index never outlives the values its hooks call.
// close leaves `kept` to the handle, which goes after every call on it.
struct JitSearchIndex final : JitHandle {
  int64_t id = -1;  // none yet while the analyzer is built
  bool open = true;
  std::vector<JitValue> kept;
  JitSearchIndex() : JitHandle(Kind::SearchIndex) {}
  ~JitSearchIndex() override { culebra::search::index_drop(id); }
  std::string show() const override {
    return open ? "[Search.Index]" : "[closed Search.Index]";
  }
  bool same(const JitHandle&) const override { return false; }
  void each_value(Visit visit, void* ctx) override {
    for (auto& v : kept) visit(ctx, v);
  }
};

inline JitSearchIndex* _jit_self_search_index(JitValue self) {
  return _jit_self_handle<JitSearchIndex>(self, JitHandle::Kind::SearchIndex,
                                          "Search index");
}

inline void _jit_search_add(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                            int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t ix = _jit_self_search_index(self)->id;
  // Strings only, deliberately: the key comes back out of `search`, so
  // accepting a Long and answering with "1" would change its type between the
  // two calls (Elasticsearch's `_id` is a string for the same reason).
  auto key = _jit_handle_req_string(n, args, 0, "key");
  auto text = _jit_handle_req_string(n, args, 1, "text");
  culebra::search::index_add(ix, key, text);
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_search_remove(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t ix = _jit_self_search_index(self)->id;
  auto key = _jit_handle_req_string(n, args, 0, "key");
  culebra::search::index_remove(ix, key);
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_search_search(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                               int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t ix = _jit_self_search_index(self)->id;
  auto query = _jit_handle_req_string(n, args, 0, "query");
  int64_t limit = 10;
  if (_jit_file_arg_present(n, args, 1)) {
    if (args[1].tag != TAG_LONG)
      _jit_file_param_type_error("limit", "Long", 1);
    limit = args[1].data;
    if (limit < 0) {
      throw culebra::CulebraError("ValueError", "Search: limit must be >= 0",
                                  _jit_thread.call_line, _jit_thread.call_col);
    }
  }
  // The whole result is materialized inside this call: a searchlib result is a
  // view over the index, so nothing of it may outlive the native frame.
  auto found = culebra::search::index_search(ix, query,
                                             static_cast<size_t>(limit));
  { *__ret = _search_adapt::hits(found); return; }
}

inline void _jit_search_save(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                             int64_t n, JitValue* args) {
  JitValue self{self_tag, self_data};
  int64_t ix = _jit_self_search_index(self)->id;
  auto path = _jit_handle_req_string(n, args, 0, "path");
  culebra::search::index_save(ix, path);
  { *__ret = {TAG_NIL, 0}; return; }
}

// close and drop: the index goes, its handle's `kept` stays until the handle
// does (see JitSearchIndex).
inline void _jit_search_close(JitValue* __ret, JitClosure*, int8_t self_tag, int64_t self_data,
                                              int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  auto* ix = _jit_self_search_index(self);
  if (!culebra::search::index_drop(ix->id)) {
    throw culebra::CulebraError(
        "ValueError", "Search: cannot close an index while one of its calls is running",
        _jit_thread.call_line, _jit_thread.call_col);
  }
  ix->open = false;
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_search_segmenter_close(JitValue* __ret, JitClosure*,
                                        int8_t self_tag, int64_t self_data,
                                        int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::search::segmenter_drop(_search_adapt::id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_search_segmenter_drop(JitValue* __ret, JitClosure*,
                                       int8_t self_tag, int64_t self_data,
                                       int64_t, JitValue*) {
  JitValue self{self_tag, self_data};
  culebra::search::segmenter_drop(_search_adapt::id(self));
  { *__ret = {TAG_NIL, 0}; return; }
}

inline void _jit_search_segmenter_fill(JitObject* meta) {
  _jit_handle_bind_method(meta, "close", _jit_native<_jit_search_segmenter_close>, 0);
  _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_search_segmenter_drop>, 0);
}

// `Search.segmenter(model)`: a loaded segmentation model as a handle the
// analyzer's `splitter` slot accepts. `model` is a catalog name (resolved to
// the cached copy, fetched on consent -- search_model.h) or a file path. An index copies the splitter (which
// shares the model) when it is built, so closing the handle afterwards only
// stops new indexes from being built with it.
inline JitValue _ns_search_segmenter(JitValue* a, int64_t) {
  auto id = culebra::search::segmenter_load(culebra::search::resolve_model(
      _ns_adapt::require_sv(a[0], "model"),
      _search_adapt::default_model_store()));
  return _jit_make_id_handle(kSegmenterHandle, id);
}

// The meta every Search index handle points its `proto` at. Borrowed.
inline JitObject* _jit_search_index_meta() {
  return _jit_pinned_meta(culebra::kSlotSearchIndexMeta, 0, [] {
    auto* meta = culebra_runtime_object_new();
    static const JitParamMeta* add_meta =
        _jit_make_handle_meta({"key", "text"}, {false, false});
    static const JitParamMeta* key_meta =
        _jit_make_handle_meta({"key"}, {false});
    static const JitParamMeta* search_meta =
        _jit_make_handle_meta({"query", "limit"}, {false, true});
    static const JitParamMeta* path_meta =
        _jit_make_handle_meta({"path"}, {false});
    _jit_handle_bind_method(meta, "add", _jit_native<_jit_search_add>, 2, add_meta);
    _jit_handle_bind_method(meta, "remove", _jit_native<_jit_search_remove>, 1, key_meta);
    _jit_handle_bind_method(meta, "search", _jit_native<_jit_search_search>, 1,
                            search_meta);
    _jit_handle_bind_method(meta, "save", _jit_native<_jit_search_save>, 1, path_meta);
    _jit_handle_bind_method(meta, "close", _jit_native<_jit_search_close>, 0);
    _jit_handle_bind_method(meta, culebra::kDropHook, _jit_native<_jit_search_close>, 0);
    return meta;
  });
}

// An index handle with no index yet, owned by the caller: what the analyzer
// keeps is gathered on it as it is built, so a throw on the way gives all of
// it back with the handle.
inline JitOwnedVal _jit_search_index_handle() {
  JitOwnedVal v(_jit_make_handle(new JitSearchIndex(), _jit_search_index_meta()));
  // Through the bind chokepoint so the handle also registers on the owned
  // stack -- a cycle-held index would otherwise miss its scope-exit drop.
  _jit_owned_bind_drop(reinterpret_cast<JitObject*>(v.borrow().data));
  return v;
}

inline JitValue _ns_search_index_new(JitValue* a, int64_t n) {
  // Nested sub-namespaces are slow-path only, so the slab holds exactly the
  // arguments that were passed -- an omitted optional is not a Nil slot to
  // read, it is not there.
  JitValue analyzer = n > 0 ? a[0] : JitValue{TAG_NIL, 0};
  JitOwnedVal h = _jit_search_index_handle();
  auto* ix = _jit_self_search_index(h.borrow());
  ix->id = culebra::search::index_new(
      _search_adapt::make_analyzer(analyzer, ix->kept));
  return h.consume();
}

inline JitValue _ns_search_index_load(JitValue* a, int64_t n) {
  // Loading with an analyzer other than the one the index was built with
  // gives quietly wrong results; the saved form records nothing that could
  // catch it (see docs/stdlib.md).
  JitValue analyzer = n > 1 ? a[1] : JitValue{TAG_NIL, 0};
  bool readonly = n > 2 && a[2].tag == TAG_BOOL && a[2].data != 0;
  JitOwnedVal h = _jit_search_index_handle();
  auto* ix = _jit_self_search_index(h.borrow());
  auto built = _search_adapt::make_analyzer(analyzer, ix->kept);
  ix->id = culebra::search::index_load(_ns_adapt::require_sv(a[0], "path"),
                                       std::move(built), readonly);
  return h.consume();
}

// NsParamMeta — the per-parameter view for stdlib methods that accept
// kwargs / have defaults — is exactly the canonical signature row
// (canon_sigs.h, generated from the interp's own parameter lists while both
// engines existed; alias declared above JitExtension), never hand-authored
// per method, so the JIT binder cannot drift from the canonical spec. The
// resolver checks `n_pos` against [min_arity, max_arity] up front — before
// merging splats/kwargs — as the strict_arity rule requires, and an
// `args_rest_idx >= 0` method collects every positional into an Array at
// that slot (range/iota). A default is converted fresh to a JitValue per
// use (so heap defaults like "" stay per-call owned); see
// _jit_default_from_canon.

struct NsMethod {
  const char* ns;
  const char* name;
  int8_t arity;  // -1 = variadic
  JitValue (*adapter)(JitValue* args, int64_t n);
  // Non-null = method lives in a nested sub-namespace object on the parent
  // (e.g. `Encoding.html.unescape` has ns="Encoding", sub="html"). Nested
  // namespaces are slow-path only — they never reach compile_ns_call. The
  // kwarg/default spec (NsParamMeta) is derived from the canonical interp
  // params by `_ns_meta` — see _ns_method_uses_kwarg_slab — not stored here.
  const char* sub = nullptr;
  // Declared type + interp param name of the (single) leading positional, for
  // methods that don't use a kwarg slab (e.g. FS.read: arg0_name="path",
  // arg0_type="String"; Tensor.from: "arr"/"Array"). Lets the compile side emit
  // an inline check at the argument position, and `_jit_ns_method_dispatch`
  // check the as-value / HOF path (where there is no inline check).
  const char* arg0_type = nullptr;
  const char* arg0_name = nullptr;
};

// One namespace's rows and the canonical signatures behind them — the unit
// of AOT linkage (see CULEBRA_NS_GROUP_LINKAGE below).
struct NsGroup {
  std::span<const NsMethod> rows;
  std::span<const CanonSig> sigs;
};
// An index entry. `group` is null in an AOT binary for a namespace the program
// never named: still known, so reaching one reports which namespace is
// missing rather than an undefined variable.
struct NsGroupRef {
  const char* ns;
  const NsGroup* group;
};
inline std::span<const NsGroupRef> ns_groups();

// --- Single source of truth for the calling convention -----------------------
// The JIT binder's per-parameter view (NsParamMeta) is read, once per
// process, from the canonical signature table (canon_sigs.h) — generated
// from the interp's own FunctionValue::Parameter lists, never hand-authored
// — so the binders cannot drift. Only the choice of *which* methods use a
// kwarg/default slab (a JIT codegen-strategy decision, see
// _ns_method_uses_kwarg_slab) is JIT-side; the param data all flows from
// the canonical spec.

// A fresh JitValue for a canonical stdlib default. Stdlib defaults are
// scalars (nil / bool / long / float / string); heap strings are re-allocated
// per call so each binding owns its own +1.
inline JitValue _jit_default_from_canon(const CanonParam& p) {
  switch (p.default_kind) {
    case CanonDefault::Nil: return {TAG_NIL, 0};
    case CanonDefault::Bool: return {TAG_BOOL, p.default_bits};
    case CanonDefault::Long: return {TAG_LONG, p.default_bits};
    case CanonDefault::Float:
      return jit_float(std::bit_cast<double>(p.default_bits));
    case CanonDefault::Str:
      return {TAG_STRING,
              reinterpret_cast<int64_t>(_culebra_heap_str(p.default_str))};
    default:
      throw culebra::CulebraError("InternalError",
          "unsupported stdlib default value", 0, 0);
  }
}

// Resolve an NsMethod to its canonical signature, or null. One registry,
// built once (lock-free reads after init): the generated rows (the linked
// groups' and the bare globals') seeded first, then the wrap.h-declared
// rows — which register at static-init time so they cannot be in a
// generated file —
// synthesized from the wrap registry (always all-required positionals, see
// WrappedNsRow). Seeding order is the collision policy: a wrap row can
// never shadow a generated one.
inline const CanonSig* _canon_sig(const NsMethod* m) {
  struct Registry {
    std::deque<std::vector<CanonParam>> wrap_params;  // stable addresses
    std::deque<CanonSig> wrap_sigs;
    std::unordered_map<std::string, const CanonSig*> table;
  };
  static const Registry reg = [] {
    Registry r;
    auto seed = [&](std::span<const CanonSig> sigs) {
      for (const auto& s : sigs)
        r.table.emplace(culebra::canon_sig_key(s.ns, s.sub, s.name), &s);
    };
    seed(culebra::kCanonSigs_Bare);
    for (const auto& g : ns_groups())
      if (g.group) seed(g.group->sigs);
    for (const auto& row : culebra::wrapped_ns_rows()) {
      auto& ps = r.wrap_params.emplace_back();
      ps.reserve(row.param_names.size());
      for (size_t i = 0; i < row.param_names.size(); i++) {
        ps.push_back(CanonParam{row.param_names[i], false, false, false,
                                false, false, row.param_types[i],
                                CanonDefault::None, 0, {}});
      }
      r.wrap_sigs.push_back(
          CanonSig{row.ns, row.sub, row.name, ps, row.return_type});
      r.table.emplace(culebra::canon_sig_key(row.ns, row.sub, row.name),
                      &r.wrap_sigs.back());
    }
    return r;
  }();
  auto it = reg.table.find(culebra::canon_sig_key(
      m->ns ? m->ns : "", m->sub ? m->sub : "", m->name));
  return it == reg.table.end() ? nullptr : it->second;
}

// Whether this method's JIT adapter consumes a kwarg/default slab (built by the
// shared resolver) rather than taking raw positional args. This is a JIT-adapter
// contract, NOT derivable from the canonical spec: several raw-adapter methods
// (Channel.fan_in, Isolate.spawn, the File handle's read, …) also carry
// canonical defaults / *args yet must keep their raw argv. So the *membership*
// of this set is listed explicitly; the per-parameter DATA for the members is
// still derived from the canonical params by `_ns_meta` (the single source).
inline bool _ns_method_uses_kwarg_slab(const NsMethod* m) {
  std::string_view ns(m->ns ? m->ns : ""), nm(m->name);
  if (ns == "Proc")     return true;  // env/share/inherit_env bind by name
  if (ns == "FS")       return nm == "remove" || nm == "copy" ||
                               nm == "chown" || nm == "watch";
  if (ns == "File")     return nm == "open" || nm == "with";
  if (ns == "Isolate")  return nm == "spawn_source";  // `name` binds by name
  if (ns == "Parallel") return nm == "map" || nm == "each" ||
                                nm == "map_settled" || nm == "race";
  if (ns == "Http")     return true;  // all Http methods take kwargs
  if (ns == "Net")      return true;  // host/timeout/backlog all bind by name
  if (ns == "Search")   return true;  // `analyzer` binds by name on both
  if (ns == "Llama")    return true;  // n_ctx/gpu/n_batch/n_slots bind by name
  if (ns == "JSON")     return nm == "stringify" || nm == "parse";
  if (ns == "CSV")      return nm == "parse" || nm == "stringify";
  if (ns == "TOML")     return nm == "stringify";  // sort_keys default
  if (ns == "XML")      return true;  // every method has a defaulted param
  if (ns == "Env")      return nm == "load";  // path/override defaults
  if (ns == "Sys")      return nm == "env";  // fallback default
  if (ns == "Compress") return nm == "deflate";  // level default
  if (ns == "String")   return nm == "pack" || nm == "unpack";  // endian/at/...
  if (ns == "Encoding")                          // utf16.encode's bom default
    return m->sub && std::string_view(m->sub) == "utf16" && nm == "encode";
  if (ns == "IO")       return nm == "println";  // arg defaults to ""
  if (ns.empty())       return nm == "range" || nm == "iota" ||
                               nm == "grid" || nm == "Range" ||
                               nm == "println" ||
                               nm == "to_long" ||
                               // the matchers' trailing `label` is optional,
                               // and an optional positional is resolved from
                               // the canonical params, not a fixed arity
                               nm.starts_with("assert_");  // bare globals
  return false;
}

// Derived param spec for a method, or null if it doesn't use a kwarg slab.
// Built once per process; lock-free reads after init (see definition below
// kBuiltinFns, where the method tables it walks are in scope).
inline const NsParamMeta* _ns_meta(const NsMethod* m);

// Per-positional TYPE view for every method (not just kwarg-slab ones). Used by
// the closure trampoline to type-check each positional at the argument's source
// position, matching the interp binder. See definition below kBuiltinFns.
inline const NsParamMeta* _ns_type_meta(const NsMethod* m);
inline const JitParamMeta* _jit_ns_introspect_meta(JitClosure* cls);

// Does this positional count fit the method's shape? An args-rest method
// (range/iota) absorbs any number, one with param metadata takes required
// through full, and one without keeps its fixed arity. The single source
// for the dispatch's own ArityError and for the closure trampoline's gate
// — the interp's binder counts before it binds, so a wrong count outranks
// a per-parameter type error.
inline bool _ns_positional_count_ok(const NsMethod* m, int64_t n) {
  if (const NsParamMeta* pm = _ns_meta(m)) {
    return pm->args_rest_idx >= 0 ||
           (n >= pm->min_arity && n <= pm->max_arity);
  }
  return m->arity < 0 || n == m->arity;
}

// NsMethod rows for wrap.h-declared classes (wrapped_ns_rows), built
// lazily once — after static-init froze the registry, so the c_str
// pointers into its strings are stable — and merged into every table
// consumer below alongside the static kNsRows_* rows. The class name
// rides in `sub` (a nested `Ns.Class.method`, slow-path only, the
// Encoding.html shape), and the param spec is synthesized from the same
// registry rows by _canon_sig (a wrap method is always all-required
// positionals — see WrappedNsRow), so the calling-convention single
// source covers generated bindings unchanged.
inline const std::vector<NsMethod>& _wrapped_ns_methods() {
  static const std::vector<NsMethod> rows = [] {
    std::vector<NsMethod> v;
    v.reserve(culebra::wrapped_ns_rows().size());
    for (const auto& r : culebra::wrapped_ns_rows()) {
      v.push_back(NsMethod{
          r.ns.c_str(), r.name.c_str(), r.arity, r.adapter, r.sub.c_str(),
          r.arg0_type.empty() ? nullptr : r.arg0_type.c_str(),
          r.arg0_name.empty() ? nullptr : r.arg0_name.c_str()});
    }
    return v;
  }();
  return rows;
}

// The stdlib namespaces, one row table each (one group each, below). Rows
// never move between tables — a namespace's slot order is its `keys()` order
// — and a new method is one row in its namespace's table.
inline const NsMethod kNsRows_IO[] = {
  {"IO",     "inspect",   1, &_ns_io_inspect},
  {"IO",     "print",     1, &_ns_io_print},
  {"IO",     "println",   1, &_ns_io_println},
  {"IO",     "input",     0, &_ns_io_input},
  {"IO",     "stdin",     0, &_ns_io_stdin},
  {"IO",     "einspect",  1, &_ns_io_einspect},
  {"IO",     "eprint",    1, &_ns_io_eprint},
  {"IO",     "eprintln",  1, &_ns_io_eprintln},
  {"IO",     "stdin_is_terminal",  0, &_ns_io_stdin_is_terminal},
  {"IO",     "stdout_is_terminal", 0, &_ns_io_stdout_is_terminal},
  {"IO",     "stderr_is_terminal", 0, &_ns_io_stderr_is_terminal},
  {"IO",     "capture",   1, &_ns_io_capture},
};
inline const NsMethod kNsRows_Math[] = {
  {"Math",   "abs",       1, &_ns_math_abs},
  {"Math",   "min",      -1, &_ns_math_min},
  {"Math",   "max",      -1, &_ns_math_max},
  {"Math",   "pow",       2, &_ns_math_pow},
  {"Math",   "sign",      1, &_ns_math_sign},
  {"Math",   "clamp",     3, &_ns_math_clamp},
  {"Math",   "wrap",      2, &_ns_math_wrap},
  {"Math",   "log",       1, &_ns_math_log},
  {"Math",   "log2",      1, &_ns_math_log2},
  {"Math",   "exp",       1, &_ns_math_exp},
  {"Math",   "sqrt",      1, &_ns_math_sqrt},
  {"Math",   "sin",       1, &_ns_math_sin},
  {"Math",   "cos",       1, &_ns_math_cos},
  {"Math",   "tan",       1, &_ns_math_tan},
  {"Math",   "asin",      1, &_ns_math_asin},
  {"Math",   "acos",      1, &_ns_math_acos},
  {"Math",   "atan",      1, &_ns_math_atan},
  {"Math",   "atan2",     2, &_ns_math_atan2},
  {"Math",   "floor",     1, &_ns_math_floor},
  {"Math",   "ceil",      1, &_ns_math_ceil},
  {"Math",   "round",     1, &_ns_math_round},
  {"Math",   "f32",       1, &_ns_math_f32},
};
// --record-io (include/base/io_record.h): an FS row that touches a file by
// its path reports argument `I` as `K` before it runs. The table below is the
// one place that says which FS call reads, looks at or changes what.
template <culebra::IoKind K, int I, JitValue (*F)(JitValue*, int64_t)>
inline JitValue _ns_fs_noted(JitValue* a, int64_t n) {
  if (culebra::io_recording() && I < n)
    culebra::io_record(K, _ns_adapt::take_path(a[I]));
  return F(a, n);
}
// A glob looks at the directory its pattern starts in: the components before
// the first that holds a wildcard.
inline JitValue _ns_fs_glob_noted(JitValue* a, int64_t n) {
  if (culebra::io_recording() && n > 0 &&
      (a[0].tag == TAG_STRING || a[0].tag == TAG_STRINGVIEW)) {
    std::filesystem::path dir;
    for (const auto& seg : std::filesystem::path(
             std::string(_culebra_str_view(a[0].tag, a[0].data)))) {
      if (seg.string().find_first_of("*?[{") != std::string::npos) break;
      dir /= seg;
    }
    culebra::io_record(culebra::IoKind::Probe,
                       dir.empty() ? std::string(".") : dir.string());
  }
  return _ns_fs_glob(a, n);
}
// A temporary directory is made where no path was named: it is reported
// once its name is known.
inline JitValue _ns_fs_mkdtemp_noted(JitValue* a, int64_t n) {
  JitValue dir = _ns_fs_mkdtemp(a, n);
  if (culebra::io_recording())
    culebra::io_record(culebra::IoKind::Write, _culebra_str_view(dir.tag, dir.data));
  return dir;
}

inline const NsMethod kNsRows_FS[] = {
  {"FS",     "join",     -1, &_ns_fs_join},
  {"FS",     "sep",      0, &_ns_fs_sep},
  {"FS",     "basename",  1, &_ns_fs_basename, nullptr, "String|Path", "path"},
  {"FS",     "dirname",   1, &_ns_fs_dirname, nullptr, "String|Path", "path"},
  {"FS",     "extension", 1, &_ns_fs_extension, nullptr, "String|Path", "path"},
  {"FS",     "stem",      1, &_ns_fs_stem, nullptr, "String|Path", "path"},
  {"FS",     "exists",    1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_exists>, nullptr, "String|Path", "path"},
  {"FS",     "is_file",   1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_is_file>, nullptr, "String|Path", "path"},
  {"FS",     "is_dir",    1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_is_dir>, nullptr, "String|Path", "path"},
  {"FS",     "read",      1, &_ns_fs_noted<culebra::IoKind::Read, 0, _ns_fs_read>, nullptr, "String|Path", "path"},
  {"FS",     "write",     2, &_ns_fs_noted<culebra::IoKind::Write, 0, _ns_fs_write>},
  {"FS",     "size",      1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_size>, nullptr, "String|Path", "path"},
  {"FS",     "list_dir",  1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_list_dir>, nullptr, "String|Path", "path"},
  {"FS",     "mkdir",     1, &_ns_fs_noted<culebra::IoKind::Write, 0, _ns_fs_mkdir>},
  {"FS",     "remove",    1, &_ns_fs_noted<culebra::IoKind::Write, 0, _ns_fs_remove>},
  {"FS",     "stat",      1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_stat>},
  {"FS",     "chmod",     2, &_ns_fs_noted<culebra::IoKind::Write, 0, _ns_fs_chmod>},
  {"FS",     "chown",     1, &_ns_fs_noted<culebra::IoKind::Write, 0, _ns_fs_chown>},
  {"FS",     "rename",    2, &_ns_fs_noted<culebra::IoKind::Write, 0, _ns_fs_noted<culebra::IoKind::Write, 1, _ns_fs_rename>>},
  {"FS",     "copy",      2, &_ns_fs_noted<culebra::IoKind::Read, 0, _ns_fs_noted<culebra::IoKind::Write, 1, _ns_fs_copy>>},
  {"FS",     "normpath",  1, &_ns_fs_normpath},
  {"FS",     "is_abs",    1, &_ns_fs_is_abs},
  {"FS",     "abspath",   1, &_ns_fs_abspath},
  {"FS",     "realpath",  1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_realpath>},
  {"FS",     "temp_dir",  0, &_ns_fs_temp_dir},
  {"FS",     "mkdtemp",   1, &_ns_fs_mkdtemp_noted, nullptr, "String", "prefix"},
  {"FS",     "is_symlink",1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_is_symlink>},
  {"FS",     "symlink",   2, &_ns_fs_noted<culebra::IoKind::Write, 1, _ns_fs_symlink>},
  {"FS",     "readlink",  1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_readlink>},
  {"FS",     "walk",      1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_walk>},
  {"FS",     "glob",      1, &_ns_fs_glob_noted},
  {"FS",     "watch",     1, &_ns_fs_noted<culebra::IoKind::Probe, 0, _ns_fs_watch>},
};
inline const NsMethod kNsRows_File[] = {
  {"File",   "open",      1, &_ns_file_open},
  {"File",   "with",      2, &_ns_file_with},
};
inline const NsMethod kNsRows_Random[] = {
  {"Random", "seed",            1, &_ns_random_seed},
  {"Random", "int",             2, &_ns_random_int},
  {"Random", "uniform",         2, &_ns_random_uniform},
  {"Random", "gauss",           2, &_ns_random_gauss},
  {"Random", "shuffle",         1, &_ns_random_shuffle, nullptr, "Array", "a"},
  {"Random", "weighted_choice", 2, &_ns_random_weighted_choice},
  {"Random", "choice",          1, &_ns_random_choice},
};
inline const NsMethod kNsRows_Sys[] = {
  {"Sys",    "exit",    1, &_ns_sys_exit},
  {"Sys",    "env",     1, &_ns_sys_env, nullptr, "String", "name"},
  {"Sys",    "getcwd",  0, &_ns_sys_getcwd},
  {"Sys",    "chdir",   1, &_ns_sys_chdir, nullptr, "String", "path"},
  {"Sys",    "set_env", 2, &_ns_sys_set_env, nullptr, "String", "name"},
  {"Sys",    "data_dir", 1, &_ns_sys_data_dir, nullptr, "String", "app"},
  {"Sys",    "time",    0, &_ns_sys_time},
  {"Sys",    "memory_footprint", 0, &_ns_sys_memory_footprint},
  {"Sys",    "recursion_limit", 0, &_ns_sys_recursion_limit},
  {"Sys",    "set_recursion_limit", 1, &_ns_sys_set_recursion_limit, nullptr, "Long", "limit"},
  {"Sys",    "on_uncaught", 1, &_ns_sys_on_uncaught, nullptr, "Function", "f"},
  {"Sys",    "os",      0, &_ns_sys_os},
};
inline const NsMethod kNsRows_GC[] = {
  {"GC",     "stat", 0, &_ns_gc_stat},
  {"GC",     "refcount", 1, &_ns_gc_refcount, nullptr, "Any", "value"},
};
inline const NsMethod kNsRows_Regex_native[] = {
  {"_Regex", "check",       1, &_ns_regex_check},
  {"_Regex", "test",        2, &_ns_regex_test},
  {"_Regex", "find",        2, &_ns_regex_find},
  {"_Regex", "match",       2, &_ns_regex_match},
  {"_Regex", "find_from",   3, &_ns_regex_find_from},
  {"_Regex", "find_all",    2, &_ns_regex_find_all},
  {"_Regex", "find_all_str",2, &_ns_regex_find_all_str},
  {"_Regex", "find_all_index",2, &_ns_regex_find_all_index},
  {"_Regex", "count",       2, &_ns_regex_count},
  {"_Regex", "replace_all", 3, &_ns_regex_replace_all},
  {"_Regex", "replace_first",3, &_ns_regex_replace_first},
  {"_Regex", "split",       2, &_ns_regex_split},
};
inline const NsMethod kNsRows_PEG_native[] = {
  {"_PEG",   "load",  2, &_ns_peg_load},
  {"_PEG",   "parse", 7, &_ns_peg_parse},
  {"_PEG",   "run",   6, &_ns_peg_run},
};
// Every query takes the byte code String first; the three class prefixes pick
// the matcher's output type. Defaults (`sorted`, the edit costs) live in the
// preamble, so every row here is required-arity.
inline const NsMethod kNsRows_FST_native[] = {
  {"_FST",   "compile_set",        2, &_ns_fst_compile_set},
  {"_FST",   "compile_auto_index", 2, &_ns_fst_compile_auto_index},
  {"_FST",   "compile_map",        2, &_ns_fst_compile_map<std::string>},
  {"_FST",   "compile_index_map",  2, &_ns_fst_compile_map<culebra::fstdict::index_t>},
  {"_FST",   "set_check",                        1, &_ns_fst_set_check},
  {"_FST",   "set_contains",                     2, &_ns_fst_set_contains},
  {"_FST",   "set_common_prefix_search",         2, &_ns_fst_set_common_prefix_search},
  {"_FST",   "set_longest_common_prefix_search", 2, &_ns_fst_set_longest_common_prefix_search},
  {"_FST",   "set_predictive_search",            2, &_ns_fst_set_predictive_search},
  {"_FST",   "set_edit_distance_search",         6, &_ns_fst_set_edit_distance_search},
  {"_FST",   "set_suggest",                      2, &_ns_fst_set_suggest},
  {"_FST",   "map_check",                        1, &_ns_fst_map_check<std::string>},
  {"_FST",   "map_get",                          2, &_ns_fst_map_get<std::string>},
  {"_FST",   "map_common_prefix_search",         2, &_ns_fst_map_common_prefix_search<std::string>},
  {"_FST",   "map_longest_common_prefix_search", 2, &_ns_fst_map_longest_common_prefix_search<std::string>},
  {"_FST",   "map_predictive_search",            2, &_ns_fst_map_predictive_search<std::string>},
  {"_FST",   "map_edit_distance_search",         6, &_ns_fst_map_edit_distance_search<std::string>},
  {"_FST",   "map_suggest",                      2, &_ns_fst_map_suggest<std::string>},
  {"_FST",   "index_check",                        1, &_ns_fst_map_check<culebra::fstdict::index_t>},
  {"_FST",   "index_get",                          2, &_ns_fst_map_get<culebra::fstdict::index_t>},
  {"_FST",   "index_common_prefix_search",         2, &_ns_fst_map_common_prefix_search<culebra::fstdict::index_t>},
  {"_FST",   "index_longest_common_prefix_search", 2, &_ns_fst_map_longest_common_prefix_search<culebra::fstdict::index_t>},
  {"_FST",   "index_predictive_search",            2, &_ns_fst_map_predictive_search<culebra::fstdict::index_t>},
  {"_FST",   "index_edit_distance_search",         6, &_ns_fst_map_edit_distance_search<culebra::fstdict::index_t>},
  {"_FST",   "index_suggest",                      2, &_ns_fst_map_suggest<culebra::fstdict::index_t>},
};
// `Search.Index.new()` is the nested-sub-namespace shape (like
// `Encoding.html.escape`), so the namespace needs no preamble module to spell
// the extra level: `sub` puts both rows on an `Index` object.
inline const NsMethod kNsRows_Search[] = {
  {"Search", "new",  1, &_ns_search_index_new,  "Index"},
  {"Search", "load", 3, &_ns_search_index_load, "Index", "String", "path"},
  {"Search", "segmenter", 1, &_ns_search_segmenter, nullptr, "String", "model"},
};
inline const NsMethod kNsRows_Net[] = {
  {"Net",    "connect", 2, &_ns_net_connect},
  {"Net",    "listen",  1, &_ns_net_listen},
  {"Net",    "udp",     0, &_ns_net_udp},
  {"Net",    "resolve", 1, &_ns_net_resolve},
};
inline const NsMethod kNsRows_Proc[] = {
  {"Proc",   "run",   1, &_ns_proc_run},
  {"Proc",   "all",   1, &_ns_proc_all},
  {"Proc",   "race",  1, &_ns_proc_race},
  {"Proc",   "spawn", 1, &_ns_proc_spawn},
  {"Proc",   "exec",  1, &_ns_proc_exec},
};
#if defined(CULEBRA_HTTP_ENABLED)
inline const NsMethod kNsRows_Http[] = {
  {"Http",   "get",     1, &_ns_http_get},
  {"Http",   "delete",  1, &_ns_http_delete},
  {"Http",   "head",    1, &_ns_http_head},
  {"Http",   "post",    1, &_ns_http_post},
  {"Http",   "put",     1, &_ns_http_put},
  {"Http",   "request", 2, &_ns_http_request},
  {"Http",   "sse",     2, &_ns_http_sse},
  {"Http",   "client",  1, &_ns_http_client},
  {"Http",   "server",  0, &_ns_http_server},
  {"Http",   "ws",      1, &_ns_http_ws},
};
#endif
inline const NsMethod kNsRows_Isolate[] = {
  {"Isolate", "spawn", -1, &_ns_isolate_spawn},
  {"Isolate", "spawn_source", -1, &_ns_isolate_spawn_source},
};
inline const NsMethod kNsRows_Channel[] = {
  {"Channel", "new",    -1, &_ns_channel_new},
  {"Channel", "fan_in", -1, &_ns_channel_fan_in},
};
inline const NsMethod kNsRows_Signal[] = {
  {"Signal",  "notify", 1, &_ns_signal_notify},
  {"Signal",  "reset",  0, &_ns_signal_reset},
};
inline const NsMethod kNsRows_SharedBuffer[] = {
  {"SharedBuffer", "new", 2, &_ns_sharedbuffer_new},
  {"SharedBuffer", "file", 3, &_ns_sharedbuffer_file},
  {"SharedBuffer", "shared", 2, &_ns_sharedbuffer_shared},
  {"SharedBuffer", "receive", 2, &_ns_sharedbuffer_receive},
};
inline const NsMethod kNsRows_Shared[] = {
  {"Shared", "new", 1, &_ns_shared_new},
};
inline const NsMethod kNsRows_Parallel[] = {
  {"Parallel", "map",         2, &_ns_parallel_map},
  {"Parallel", "each",        2, &_ns_parallel_each},
  {"Parallel", "map_settled", 2, &_ns_parallel_map_settled},
  {"Parallel", "race",        2, &_ns_parallel_race},
};
inline const NsMethod kNsRows_JSON[] = {
  {"JSON",   "stringify", 1, &_ns_json_stringify},
  {"JSON",   "parse",     1, &_ns_json_parse, nullptr, "String", "s"},
};
inline const NsMethod kNsRows_Encoding[] = {
  // Nested sub-namespace (sub="html"): reached only via bare-resolve +
  // member access, e.g. `Encoding.html.unescape(s)`.
  {"Encoding", "escape",   1, &_ns_encoding_html_escape, "html",   "String", "s"},
  {"Encoding", "unescape", 1, &_ns_encoding_html_unescape, "html",   "String", "s"},
  {"Encoding", "encode",   1, &_ns_encoding_base64_encode, "base64", "String", "s"},
  {"Encoding", "decode",   1, &_ns_encoding_base64_decode, "base64", "String", "s"},
  {"Encoding", "encode",   1, &_ns_encoding_hex_encode, "hex",    "String", "s"},
  {"Encoding", "decode",   1, &_ns_encoding_hex_decode, "hex",    "String", "s"},
  {"Encoding", "encode",   1, &_ns_encoding_url_encode, "url",    "String", "s"},
  {"Encoding", "decode",   1, &_ns_encoding_url_decode, "url",    "String", "s"},
  {"Encoding", "encode",   1, &_ns_encoding_utf16_encode, "utf16"},
  {"Encoding", "decode",   1, &_ns_encoding_utf16_decode, "utf16", "String", "bytes"},
};
inline const NsMethod kNsRows_Compress[] = {
  {"Compress", "gzip",     1, &_ns_compress_gzip,   nullptr, "String", "data"},
  {"Compress", "gunzip",   1, &_ns_compress_gunzip, nullptr, "String", "data"},
  {"Compress", "deflate",  1, &_ns_compress_deflate, nullptr, "String", "data"},
  {"Compress", "zip",      1, &_ns_compress_zip},
};
inline const NsMethod kNsRows_Hash[] = {
  {"Hash", "sha256",      1, &_ns_hash_sha256, nullptr, "String", "data"},
  {"Hash", "sha1",        1, &_ns_hash_sha1,   nullptr, "String", "data"},
  {"Hash", "sha512",      1, &_ns_hash_sha512, nullptr, "String", "data"},
  {"Hash", "md5",         1, &_ns_hash_md5,    nullptr, "String", "data"},
  {"Hash", "hmac_sha256", 2, &_ns_hash_hmac_sha256, nullptr, "String", "key"},
  {"Hash", "hmac_sha1",   2, &_ns_hash_hmac_sha1,   nullptr, "String", "key"},
  {"Hash", "hmac_sha512", 2, &_ns_hash_hmac_sha512, nullptr, "String", "key"},
};
inline const NsMethod kNsRows_CSV[] = {
  {"CSV", "parse",     1, &_ns_csv_parse,     nullptr, "String", "text"},
  {"CSV", "stringify", 1, &_ns_csv_stringify, nullptr, "Array",  "rows"},
};
#if defined(CULEBRA_SQLITE_ENABLED)
inline const NsMethod kNsRows_SQLite[] = {
  {"SQLite", "open",    1, &_ns_sqlite_open,    nullptr, "String", "path"},
  {"SQLite", "version", 0, &_ns_sqlite_version},
};
#endif
#if defined(CULEBRA_LLAMA_ENABLED)
inline const NsMethod kNsRows_Llama[] = {
  {"Llama", "load", 1, &_ns_llama_load, nullptr, "String", "path"},
};
#endif
inline const NsMethod kNsRows_TOML[] = {
  {"TOML", "parse",     1, &_ns_toml_parse,     nullptr, "String", "text"},
  {"TOML", "stringify", 1, &_ns_toml_stringify, nullptr, "Object", "v"},
};
inline const NsMethod kNsRows_XML[] = {
  {"XML", "parse",     1, &_ns_xml_parse,     nullptr, "String", "text"},
  {"XML", "events",    1, &_ns_xml_events,    nullptr, "String", "text"},
  {"XML", "find",      2, &_ns_xml_find,      nullptr, "Object", "el"},
  {"XML", "find_all",  2, &_ns_xml_find_all,  nullptr, "Object", "el"},
  {"XML", "find_iter", 2, &_ns_xml_find_iter, nullptr, "Object", "el"},
  {"XML", "text",      1, &_ns_xml_text,      nullptr, "Object", "el"},
  {"XML", "stringify", 1, &_ns_xml_stringify, nullptr, "Object", "el"},
};
inline const NsMethod kNsRows_Env[] = {
  {"Env", "parse", 1, &_ns_env_parse, nullptr, "String", "text"},
  {"Env", "load",  0, &_ns_env_load,  nullptr, "String", "path"},
};
inline const NsMethod kNsRows_Set[] = {
  {"Set", "new", -1, &_ns_set_new},
};
inline const NsMethod kNsRows_Page[] = {
  {"Page", "socket", 0, &_ns_page_socket},
};
inline const NsMethod kNsRows_UUID[] = {
  {"UUID", "v4", 0, &_ns_uuid_v4},
  {"UUID", "v7", 0, &_ns_uuid_v7},
};
inline const NsMethod kNsRows_String[] = {
  {"String", "from_code_point", 1, &_ns_string_from_code_point, nullptr, "Long", "cp"},
  {"String", "from_bytes", 1, &_ns_string_from_bytes, nullptr, "Array", "bytes"},
  {"String", "from_code_points", 1, &_ns_string_from_code_points, nullptr, "Array", "cps"},
  {"String", "pack", 2, &_ns_string_pack},
  {"String", "unpack", 2, &_ns_string_unpack},
  {"String", "pack_size", 1, &_ns_string_pack_size},
};
inline const NsMethod kNsRows_Tensor[] = {
  {"Tensor", "zeros",    -1, &_ns_tensor_zeros},
  {"Tensor", "ones",     -1, &_ns_tensor_ones},
  {"Tensor", "randn",    -1, &_ns_tensor_randn},
  {"Tensor", "eval",     -1, &_ns_tensor_eval},
  {"Tensor", "from_csv",  1, &_ns_tensor_from_csv, nullptr, "String", "path"},
  {"Tensor", "from",      1, &_ns_tensor_from, nullptr, "Array",  "arr"},
  {"Tensor", "concat",   -1, &_ns_tensor_concat, nullptr, "Array", "parts"},
  {"Tensor", "where",     3, &_ns_tensor_where},
  {"Tensor", "index_add", 3, &_ns_tensor_index_add},
  {"Tensor", "scatter_to_axis", 3, &_ns_tensor_scatter_to_axis},
  {"Tensor", "adam_step", 9, &_ns_tensor_adam_step},
  {"Tensor", "no_grad",   1, &_ns_tensor_no_grad, nullptr, "Function", "fn"},
  {"Tensor", "profile",   1, &_ns_tensor_profile, nullptr, "Function", "fn"},
  {"Tensor", "profile_scope", 2, &_ns_tensor_profile_scope, nullptr, "String", "label"},
  {"Tensor", "use_cpu",       0, &_ns_tensor_use_cpu},
  {"Tensor", "use_gpu",       0, &_ns_tensor_use_gpu},
  {"Tensor", "use_auto",      0, &_ns_tensor_use_auto},
  {"Tensor", "gpu_available", 0, &_ns_tensor_gpu_available},
  {"Tensor", "device",        0, &_ns_tensor_device},
};
inline const NsMethod kNsRows_Time_native[] = {
  {"_Time",  "now_nanos",        0, &_ns_time_now_nanos},
  {"_Time",  "monotonic",        0, &_ns_time_monotonic},
  {"_Time",  "sleep",            1, &_ns_time_sleep},
  {"_Time",  "from_iso_nanos",   1, &_ns_time_from_iso_nanos},
  {"_Time",  "parse_nanos",      2, &_ns_time_parse_nanos},
  {"_Time",  "iso_nanos",        2, &_ns_time_iso_nanos},
  {"_Time",  "format_nanos",     3, &_ns_time_format_nanos},
  {"_Time",  "parts_nanos",      2, &_ns_time_parts_nanos},
  {"_Time",  "from_parts_nanos", 2, &_ns_time_from_parts_nanos},
  {"_Time",  "weekday_nanos",    2, &_ns_time_weekday_nanos},
  {"_Time",  "add_nanos",        8, &_ns_time_add_nanos},
  {"_Time",  "start_of_nanos",   3, &_ns_time_start_of_nanos},
};
inline const NsMethod kNsRows_Term_native[] = {
  {"_Term",  "cols",        0, &_ns_term_cols},
  {"_Term",  "rows",        0, &_ns_term_rows},
  {"_Term",  "raw_on",      0, &_ns_term_raw_on},
  {"_Term",  "raw_off",     0, &_ns_term_raw_off},
  {"_Term",  "flush",       0, &_ns_term_flush},
  {"_Term",  "color_level", 0, &_ns_term_color_level},
  {"_Term",  "width",       1, &_ns_term_width},
  {"_Term",  "resized",     0, &_ns_term_resized},
  {"_Term",  "read_key",    1, &_ns_term_read_key},
  {"_Term",  "attach_tty",  0, &_ns_term_attach_tty},
};
inline const NsMethod kNsRows_Dir_native[] = {
  {"_Dir", "normalize",         1, &_ns_dir_normalize},
  {"_Dir", "mark",              2, &_ns_dir_mark},
  {"_Dir", "embedded_read",     2, &_ns_dir_embedded<_dir_read>},
  {"_Dir", "embedded_list_dir", 2, &_ns_dir_embedded<_dir_list_dir>},
  {"_Dir", "embedded_is_file",  2, &_ns_dir_embedded<_dir_is_file>},
  {"_Dir", "embedded_is_dir",   2, &_ns_dir_embedded<_dir_is_dir>},
  {"_Dir", "embedded_size",     2, &_ns_dir_embedded<_dir_size>},
  {"_Dir", "embedded_read_at",  4, &_ns_dir_embedded_read_at},
  {"_Dir", "disk_read",         2, &_ns_dir_disk<_dir_read>},
  {"_Dir", "disk_list_dir",     2, &_ns_dir_disk<_dir_list_dir>},
  {"_Dir", "disk_is_file",      2, &_ns_dir_disk<_dir_is_file>},
  {"_Dir", "disk_is_dir",       2, &_ns_dir_disk<_dir_is_dir>},
  {"_Dir", "disk_size",         2, &_ns_dir_disk<_dir_size>},
  {"_Dir", "disk_read_at",      4, &_ns_dir_disk_read_at},
  {"_Dir", "disk_files",        1, &_ns_dir_disk_files},
  {"_Dir", "zip_open",          1, &_ns_dir_zip_open},
  {"_Dir", "zip_open_bytes",    1, &_ns_dir_zip_open_bytes},
  {"_Dir", "zip_read",          2, &_ns_dir_zip_read},
  {"_Dir", "zip_is_file",       2, &_ns_dir_zip_is_file},
  {"_Dir", "zip_is_dir",        2, &_ns_dir_zip_is_dir},
  {"_Dir", "zip_list_dir",      2, &_ns_dir_zip_list_dir},
  {"_Dir", "zip_size",          2, &_ns_dir_zip_size},
  {"_Dir", "zip_files",         1, &_ns_dir_zip_files},
  {"_Dir", "zip_close",         1, &_ns_dir_zip_close},
};
inline const NsMethod kNsRows_Audio_native[] = {
  {"_Audio", "available",      0, &_ns_audio_query<culebra::_audio_detail::available>},
  {"_Audio", "latency_ask",    1, &_ns_audio_latency_ask},
  {"_Audio", "latency",        0, &_ns_audio_latency},
  {"_Audio", "tone",          10, &_ns_audio_tone},
  {"_Audio", "sound_load",     1, &_ns_audio_sound_load},
  {"_Audio", "sound_free",     1, &_ns_audio_sound_free},
  {"_Audio", "sound_play",     1, &_ns_audio_on<culebra::_audio_detail::sound_play>},
  {"_Audio", "sound_stop",     1, &_ns_audio_on<culebra::_audio_detail::sound_stop>},
  {"_Audio", "sound_playing",  1, &_ns_audio_ask<culebra::_audio_detail::sound_playing>},
  {"_Audio", "sound_volume",   2, &_ns_audio_set<culebra::_audio_detail::sound_volume>},
  {"_Audio", "sound_pitch",    2, &_ns_audio_set<culebra::_audio_detail::sound_pitch>},
  {"_Audio", "sound_pan",      2, &_ns_audio_set<culebra::_audio_detail::sound_pan>},
  {"_Audio", "music_load",     2, &_ns_audio_music_load},
  {"_Audio", "music_free",     1, &_ns_audio_on<culebra::_audio_detail::music_free>},
  {"_Audio", "music_play",     1, &_ns_audio_on<culebra::_audio_detail::music_play>},
  {"_Audio", "music_stop",     1, &_ns_audio_on<culebra::_audio_detail::music_stop>},
  {"_Audio", "music_pause",    1, &_ns_audio_on<culebra::_audio_detail::music_pause>},
  {"_Audio", "music_resume",   1, &_ns_audio_on<culebra::_audio_detail::music_resume>},
  {"_Audio", "music_playing",  1, &_ns_audio_ask<culebra::_audio_detail::music_playing>},
  {"_Audio", "music_seek",     2, &_ns_audio_set<culebra::_audio_detail::music_seek>},
  {"_Audio", "music_volume",   2, &_ns_audio_set<culebra::_audio_detail::music_volume>},
  {"_Audio", "music_pitch",    2, &_ns_audio_set<culebra::_audio_detail::music_pitch>},
  {"_Audio", "music_pan",      2, &_ns_audio_set<culebra::_audio_detail::music_pan>},
  {"_Audio", "pcm_new",        3, &_ns_audio_pcm_new},
  {"_Audio", "pcm_free",       1, &_ns_audio_on<culebra::_audio_detail::pcm_free>},
  {"_Audio", "pcm_ready",      1, &_ns_audio_ask<culebra::_audio_detail::pcm_ready>},
  {"_Audio", "pcm_needed",     1, &_ns_audio_count<culebra::_audio_detail::pcm_needed>},
  {"_Audio", "pcm_push",       2, &_ns_audio_pcm_push},
  {"_Audio", "pcm_submit",     1, &_ns_audio_count<culebra::_audio_detail::pcm_submit>},
  {"_Audio", "pcm_latency",    1, &_ns_audio_pcm_latency},
  {"_Audio", "pcm_play",       1, &_ns_audio_on<culebra::_audio_detail::pcm_play>},
  {"_Audio", "pcm_stop",       1, &_ns_audio_on<culebra::_audio_detail::pcm_stop>},
  {"_Audio", "pcm_pause",      1, &_ns_audio_on<culebra::_audio_detail::pcm_pause>},
  {"_Audio", "pcm_resume",     1, &_ns_audio_on<culebra::_audio_detail::pcm_resume>},
  {"_Audio", "pcm_playing",    1, &_ns_audio_ask<culebra::_audio_detail::pcm_playing>},
  {"_Audio", "pcm_volume",     2, &_ns_audio_set<culebra::_audio_detail::pcm_volume>},
  {"_Audio", "pcm_pitch",      2, &_ns_audio_set<culebra::_audio_detail::pcm_pitch>},
  {"_Audio", "pcm_pan",        2, &_ns_audio_set<culebra::_audio_detail::pcm_pan>},
  {"_Audio", "capture_present", 0, &_ns_audio_query<culebra::_audio_detail::capture_present>},
  {"_Audio", "capture_new",    2, &_ns_audio_capture_new},
  {"_Audio", "capture_free",   1, &_ns_audio_on<culebra::_audio_detail::capture_free>},
  {"_Audio", "capture_ready",  1, &_ns_audio_ask<culebra::_audio_detail::capture_ready>},
  {"_Audio", "capture_start",  1, &_ns_audio_on<culebra::_audio_detail::capture_start>},
  {"_Audio", "capture_stop",   1, &_ns_audio_on<culebra::_audio_detail::capture_stop>},
  {"_Audio", "capture_running", 1, &_ns_audio_ask<culebra::_audio_detail::capture_running>},
  {"_Audio", "capture_waiting", 1, &_ns_audio_count<culebra::_audio_detail::capture_waiting>},
  {"_Audio", "capture_read",   2, &_ns_audio_capture_read},
  {"_Audio", "midi_ports",     1, &_ns_audio_midi_ports},
  {"_Audio", "midi_open",      2, &_ns_audio_midi_open},
  {"_Audio", "midi_out_open",  1, &_ns_audio_midi_out_open},
  {"_Audio", "midi_send",      2, &_ns_audio_midi_send},
  {"_Audio", "midi_free",      1, &_ns_audio_on<culebra::_audio_detail::midi_free>},
  {"_Audio", "midi_read",      1, &_ns_audio_midi_read},
  {"_Audio", "midi_wait",      2, &_ns_audio_midi_wait},
  {"_Audio", "midi_control",   3, &_ns_audio_midi_control},
  {"_Audio", "midi_dropped",   1, &_ns_audio_count<culebra::_audio_detail::midi_dropped>},
  {"_Audio", "schedule_stride",   0, &_ns_audio_schedule_stride},
  {"_Audio", "schedule_new",      3, &_ns_audio_schedule_new},
  {"_Audio", "schedule_free",     1, &_ns_audio_on<culebra::_audio_detail::schedule_free>},
  {"_Audio", "schedule_play",     1, &_ns_audio_on<culebra::_audio_detail::schedule_play>},
  {"_Audio", "schedule_stop",     1, &_ns_audio_on<culebra::_audio_detail::schedule_stop>},
  {"_Audio", "schedule_volume",   2, &_ns_audio_set<culebra::_audio_detail::schedule_volume>},
  {"_Audio", "schedule_room",     2, &_ns_audio_set<culebra::_audio_detail::schedule_room>},
  {"_Audio", "schedule_open",     4, &_ns_audio_schedule_open},
  {"_Audio", "schedule_fill",     3, &_ns_audio_schedule_fill},
  {"_Audio", "schedule_held",     1, &_ns_audio_schedule_held},
  {"_Audio", "schedule_render",   7, &_ns_audio_schedule_render},
  {"_Audio", "resonate",       4, &_ns_audio_resonate},
  {"_Audio", "pluck",          5, &_ns_audio_pluck},
  {"_Audio", "partials",       9, &_ns_audio_partials},
  {"_Audio", "filter",         5, &_ns_audio_filter},
  {"_Audio", "envelope",       3, &_ns_audio_envelope},
  {"_Audio", "mix",            3, &_ns_audio_mix},
  {"_Audio", "sound_samples",  2, &_ns_audio_sound_samples},
  {"_Audio", "sound_loudness", 1, &_ns_audio_sound_loudness},
  {"_Audio", "loudness",       2, &_ns_audio_loudness},
  {"_Audio", "integrated_loudness", 2, &_ns_audio_integrated_loudness},
  {"_Audio", "decode",         1, &_ns_audio_decode},
  {"_Audio", "spectrum",       3, &_ns_audio_spectrum},
  {"_Audio", "stft",           3, &_ns_audio_stft},
  {"_Audio", "istft",          4, &_ns_audio_istft},
  {"_Audio", "resample",       3, &_ns_audio_resample},
  {"_Audio", "pitch",          4, &_ns_audio_pitch},
  {"_Audio", "harmonics",      4, &_ns_audio_harmonics},
  {"_Audio", "tone_loudness",  1, &_ns_audio_tone_loudness},
  {"_Audio", "graph_new",      1, &_ns_audio_graph_new},
  {"_Audio", "graph_part",     5, &_ns_audio_graph_part},
  {"_Audio", "graph_connect",  4, &_ns_audio_graph_connect},
  {"_Audio", "graph_output",   3, &_ns_audio_graph_output},
  {"_Audio", "graph_schedule", 2, &_ns_audio_graph_schedule},
  {"_Audio", "graph_render",   3, &_ns_audio_graph_render},
  {"_Audio", "graph_play",     2, &_ns_audio_graph_play},
  {"_Audio", "graph_let_go",   1, &_ns_audio_on<_ns_audio_graph_let_go>},
  {"_Audio", "bus_new",        1, &_ns_audio_bus_new},
  {"_Audio", "bus_free",       1, &_ns_audio_on<_ns_audio_bus_free>},
  {"_Audio", "graph_stop",     1, &_ns_audio_on<_ns_audio_graph_stop_id>},
  {"_Audio", "graph_free",     1, &_ns_audio_on<_ns_audio_graph_free>},
  {"_Audio", "graph_now",      1, &_ns_audio_graph_now},
};
inline const NsMethod kNsRows_Canvas_native[] = {
  {"_Canvas", "init",            2,  &_ns_canvas_init},
  {"_Canvas", "ttf_load",        1,  &_ns_canvas_ttf_load},
  {"_Canvas", "ttf_free",        1,  &_ns_canvas_ttf_free},
  {"_Canvas", "ttf_glyph",       6,  &_ns_canvas_ttf_glyph},
  {"_Canvas", "ttf_glyph_screen", 6, &_ns_canvas_ttf_glyph_screen},
  {"_Canvas", "ttf_advance",     3,  &_ns_canvas_ttf_advance},
  {"_Canvas", "ttf_ascent",      2,  &_ns_canvas_ttf_ascent},
  {"_Canvas", "screen_width",    0,  &_ns_canvas_screen_width},
  {"_Canvas", "screen_height",   0,  &_ns_canvas_screen_height},
  {"_Canvas", "get_screen_pixel", 2, &_ns_canvas_get_screen_pixel},
  {"_Canvas", "screen_scale",    0,  &_ns_canvas_screen_scale},
  {"_Canvas", "clear",           1,  &_ns_canvas_clear},
  {"_Canvas", "set_pixel",       3,  &_ns_canvas_set_pixel},
  {"_Canvas", "get_pixel",       2,  &_ns_canvas_get_pixel},
  {"_Canvas", "rect",            6,  &_ns_canvas_rect},
  {"_Canvas", "line",            5,  &_ns_canvas_line},
  {"_Canvas", "ellipse",         6,  &_ns_canvas_ellipse},
  {"_Canvas", "triangle",        8,  &_ns_canvas_triangle},
  {"_Canvas", "polygon",         3,  &_ns_canvas_polygon},
  {"_Canvas", "font_load",       1,  &_ns_canvas_font_load},
  {"_Canvas", "glyph",           6,  &_ns_canvas_glyph},
  {"_Canvas", "sprite_load",     3,  &_ns_canvas_sprite_load},
  {"_Canvas", "sprite_from_png", 1,  &_ns_canvas_sprite_from_png},
  {"_Canvas", "sprite_to_png",   1,  &_ns_canvas_sprite_to_png},
  {"_Canvas", "sprite_width",    1,  &_ns_canvas_sprite_width},
  {"_Canvas", "sprite_height",   1,  &_ns_canvas_sprite_height},
  {"_Canvas", "sprite_blank",    3,  &_ns_canvas_sprite_blank},
  {"_Canvas", "sprite_free",     1,  &_ns_canvas_sprite_free},
  {"_Canvas", "target",          1,  &_ns_canvas_target},
  {"_Canvas", "blit",            8,  &_ns_canvas_blit},
  {"_Canvas", "blit_scaled",     11, &_ns_canvas_blit_scaled},
  {"_Canvas", "present",         0,  &_ns_canvas_present},
  {"_Canvas", "buttons",         0,  &_ns_canvas_buttons},
  {"_Canvas", "mouse_x",         0,  &_ns_canvas_mouse_x},
  {"_Canvas", "mouse_y",         0,  &_ns_canvas_mouse_y},
  {"_Canvas", "mouse_buttons",   0,  &_ns_canvas_mouse_buttons},
  {"_Canvas", "key",             1,  &_ns_canvas_key},
  {"_Canvas", "key_pop",         0,  &_ns_canvas_key_pop},
  {"_Canvas", "char_pop",        0,  &_ns_canvas_char_pop},
  {"_Canvas", "closing",         0,  &_ns_canvas_closing},
  {"_Canvas", "windowed",        0,  &_ns_canvas_windowed},
  {"_Canvas", "title",           1,  &_ns_canvas_title},
  {"_Canvas", "width",           0,  &_ns_canvas_width},
  {"_Canvas", "height",          0,  &_ns_canvas_height},
  {"_Canvas", "toggle_fullscreen", 0, &_ns_canvas_toggle_fullscreen},
  {"_Canvas", "is_fullscreen",   0,  &_ns_canvas_is_fullscreen},
  {"_Canvas", "show_cursor",     0,  &_ns_canvas_show_cursor},
  {"_Canvas", "hide_cursor",     0,  &_ns_canvas_hide_cursor},
  {"_Canvas", "cursor_hidden",   0,  &_ns_canvas_cursor_hidden},
  {"_Canvas", "clipboard_get",   0,  &_ns_canvas_clipboard_get},
  {"_Canvas", "clipboard_set",   1,  &_ns_canvas_clipboard_set},
  {"_Canvas", "set_resizable",   1,  &_ns_canvas_set_resizable},
  {"_Canvas", "window_resized",  0,  &_ns_canvas_window_resized},
  {"_Canvas", "dt",              0,  &_ns_canvas_dt},
  {"_Canvas", "set_target_fps",  1,  &_ns_canvas_set_target_fps},
  {"_Canvas", "fps",             0,  &_ns_canvas_fps},
  {"_Canvas", "mouse_wheel",     0,  &_ns_canvas_mouse_wheel},
  {"_Canvas", "pad_available",   1,  &_ns_canvas_pad_available},
  {"_Canvas", "pad_axis",        2,  &_ns_canvas_pad_axis},
  {"_Canvas", "pad_button",      2,  &_ns_canvas_pad_button},
  {"_Canvas", "pad_pressed",     2,  &_ns_canvas_pad_pressed},
  {"_Canvas", "pad_name",        1,  &_ns_canvas_pad_name},
  {"_Canvas", "pad_rumble",      4,  &_ns_canvas_pad_rumble},
  {"_Canvas", "pad_mappings",    1,  &_ns_canvas_pad_mappings},
  {"_Canvas", "joy_count",       0,  &_ns_canvas_joy_count},
  {"_Canvas", "joy_name",        1,  &_ns_canvas_joy_name},
  {"_Canvas", "joy_guid",        1,  &_ns_canvas_joy_guid},
  {"_Canvas", "joy_axes",        1,  &_ns_canvas_joy_axes},
  {"_Canvas", "joy_buttons",     1,  &_ns_canvas_joy_buttons},
  {"_Canvas", "joy_hats",        1,  &_ns_canvas_joy_hats},
  {"_Canvas", "joy_axis",        2,  &_ns_canvas_joy_axis},
  {"_Canvas", "joy_button",      2,  &_ns_canvas_joy_button},
  {"_Canvas", "joy_hat",         2,  &_ns_canvas_joy_hat},
  {"_Canvas", "quit",            0,  &_ns_canvas_quit},
  {"_Canvas", "can_quit",        0,  &_ns_canvas_can_quit},
};

// One group per table, under the C symbol ns_group_symbol names. A group is
// the unit of AOT linkage: `culebra build` emits a reference to each group the
// program names and nothing else does, so the link keeps exactly those, each
// with the rows, signatures and adapters only it reaches. In the core archive
// the groups are therefore plain definitions — nothing in the archive refers
// to them, and an `inline` one, emitted only where referenced, would vanish.
// Everywhere else `inline` folds the per-TU copies.
//
// The symbol rule: `culebra_ns_group_<Ns>`, a native `_X` spelled `X_native`
// (no identifier may hold `__`). The definitions below follow it by hand; one
// that doesn't is an undefined symbol at the AOT link, never a silent miss.
inline std::string ns_group_symbol(std::string_view ns) {
  std::string s = "culebra_ns_group_";
  if (ns.starts_with('_')) {
    s += ns.substr(1);
    s += "_native";
  } else {
    s += ns;
  }
  return s;
}
#if defined(CULEBRA_RT_DEFINE_RUNTIME)
#define CULEBRA_NS_GROUP_LINKAGE extern "C"
#else
#define CULEBRA_NS_GROUP_LINKAGE extern "C" inline
#endif
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_IO{
    kNsRows_IO, kCanonSigs_IO};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Math{
    kNsRows_Math, kCanonSigs_Math};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_FS{
    kNsRows_FS, kCanonSigs_FS};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_File{
    kNsRows_File, kCanonSigs_File};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Random{
    kNsRows_Random, kCanonSigs_Random};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Sys{
    kNsRows_Sys, kCanonSigs_Sys};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_GC{
    kNsRows_GC, kCanonSigs_GC};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Regex_native{
    kNsRows_Regex_native, kCanonSigs_Regex_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_PEG_native{
    kNsRows_PEG_native, kCanonSigs_PEG_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_FST_native{
    kNsRows_FST_native, kCanonSigs_FST_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Search{
    kNsRows_Search, kCanonSigs_Search};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Net{
    kNsRows_Net, kCanonSigs_Net};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Proc{
    kNsRows_Proc, kCanonSigs_Proc};
#if defined(CULEBRA_HTTP_ENABLED)
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Http{
    kNsRows_Http, kCanonSigs_Http};
#endif
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Isolate{
    kNsRows_Isolate, kCanonSigs_Isolate};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Channel{
    kNsRows_Channel, kCanonSigs_Channel};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Signal{
    kNsRows_Signal, kCanonSigs_Signal};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_SharedBuffer{
    kNsRows_SharedBuffer, kCanonSigs_SharedBuffer};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Shared{
    kNsRows_Shared, kCanonSigs_Shared};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Parallel{
    kNsRows_Parallel, kCanonSigs_Parallel};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_JSON{
    kNsRows_JSON, kCanonSigs_JSON};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Encoding{
    kNsRows_Encoding, kCanonSigs_Encoding};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Compress{
    kNsRows_Compress, kCanonSigs_Compress};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Hash{
    kNsRows_Hash, kCanonSigs_Hash};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_CSV{
    kNsRows_CSV, kCanonSigs_CSV};
#if defined(CULEBRA_SQLITE_ENABLED)
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_SQLite{
    kNsRows_SQLite, kCanonSigs_SQLite};
#endif
#if defined(CULEBRA_LLAMA_ENABLED)
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Llama{
    kNsRows_Llama, kCanonSigs_Llama};
#endif
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_TOML{
    kNsRows_TOML, kCanonSigs_TOML};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_XML{
    kNsRows_XML, kCanonSigs_XML};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Env{
    kNsRows_Env, kCanonSigs_Env};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Set{
    kNsRows_Set, kCanonSigs_Set};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_UUID{
    kNsRows_UUID, kCanonSigs_UUID};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Page{
    kNsRows_Page, kCanonSigs_Page};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_String{
    kNsRows_String, kCanonSigs_String};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Tensor{
    kNsRows_Tensor, kCanonSigs_Tensor};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Time_native{
    kNsRows_Time_native, kCanonSigs_Time_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Term_native{
    kNsRows_Term_native, kCanonSigs_Term_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Canvas_native{
    kNsRows_Canvas_native, kCanonSigs_Canvas_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Audio_native{
    kNsRows_Audio_native, kCanonSigs_Audio_native};
CULEBRA_NS_GROUP_LINKAGE const NsGroup culebra_ns_group_Dir_native{
    kNsRows_Dir_native, kCanonSigs_Dir_native};

// Every group, for the lanes that run in this process (the JIT, the VM) and
// for `culebra build`'s emitter. An AOT binary reads the list its program
// object emitted instead (ns_groups()): the archive must not name the groups,
// or none could ever be dropped — and it doesn't, because this index is
// inline and nothing the archive emits reads it (check_aot_feature_axes.sh
// keeps that so).
inline const NsGroupRef kNsGroups[] = {
  {"IO", &culebra_ns_group_IO},
  {"Math", &culebra_ns_group_Math},
  {"FS", &culebra_ns_group_FS},
  {"File", &culebra_ns_group_File},
  {"Random", &culebra_ns_group_Random},
  {"Sys", &culebra_ns_group_Sys},
  {"GC", &culebra_ns_group_GC},
  {"_Regex", &culebra_ns_group_Regex_native},
  {"_PEG", &culebra_ns_group_PEG_native},
  {"_FST", &culebra_ns_group_FST_native},
  {"Search", &culebra_ns_group_Search},
  {"Net", &culebra_ns_group_Net},
  {"Proc", &culebra_ns_group_Proc},
#if defined(CULEBRA_HTTP_ENABLED)
  {"Http", &culebra_ns_group_Http},
#endif
  {"Isolate", &culebra_ns_group_Isolate},
  {"Channel", &culebra_ns_group_Channel},
  {"Signal", &culebra_ns_group_Signal},
  {"SharedBuffer", &culebra_ns_group_SharedBuffer},
  {"Shared", &culebra_ns_group_Shared},
  {"Parallel", &culebra_ns_group_Parallel},
  {"JSON", &culebra_ns_group_JSON},
  {"Encoding", &culebra_ns_group_Encoding},
  {"Compress", &culebra_ns_group_Compress},
  {"Hash", &culebra_ns_group_Hash},
  {"CSV", &culebra_ns_group_CSV},
#if defined(CULEBRA_SQLITE_ENABLED)
  {"SQLite", &culebra_ns_group_SQLite},
#endif
#if defined(CULEBRA_LLAMA_ENABLED)
  {"Llama", &culebra_ns_group_Llama},
#endif
  {"TOML", &culebra_ns_group_TOML},
  {"XML", &culebra_ns_group_XML},
  {"Env", &culebra_ns_group_Env},
  {"Set", &culebra_ns_group_Set},
  {"UUID", &culebra_ns_group_UUID},
  {"Page", &culebra_ns_group_Page},
  {"String", &culebra_ns_group_String},
  {"Tensor", &culebra_ns_group_Tensor},
  {"_Time", &culebra_ns_group_Time_native},
  {"_Term", &culebra_ns_group_Term_native},
  {"_Canvas", &culebra_ns_group_Canvas_native},
  {"_Audio", &culebra_ns_group_Audio_native},
  {"_Dir", &culebra_ns_group_Dir_native},
};

#if defined(CULEBRA_RT_DEFINE_RUNTIME) || defined(CULEBRA_RT_FEATURE_ARCHIVE)
// The AOT binary's list, emitted into the program object by `culebra build`
// (Lowering::build_object, vm_lowering.h): one entry per stdlib namespace,
// with a null group for every namespace the program never named.
extern "C" const NsGroupRef culebra_aot_ns_groups[];
extern "C" const int64_t culebra_aot_ns_group_count;
inline std::span<const NsGroupRef> ns_groups() {
  return {culebra_aot_ns_groups,
          static_cast<size_t>(culebra_aot_ns_group_count)};
}
#else
inline std::span<const NsGroupRef> ns_groups() { return kNsGroups; }
#endif

// The index entry for `ns`, or null for a name that is no stdlib namespace.
inline const NsGroupRef* _ns_group_ref(std::string_view ns) {
  for (const auto& g : ns_groups())
    if (ns == g.ns) return &g;
  return nullptr;
}
// Every row this binary links, across the groups it has.
template <class F>
inline void _each_linked_ns_row(F f) {
  for (const auto& g : ns_groups())
    if (g.group)
      for (const auto& m : g.group->rows) f(m);
}

// Namespace-level constants (Math.pi, etc). Slot values are immutable
// at the language level; we register them once when building the
// namespace object. Sys.argv is built dynamically (process arg list)
// — see kNsLeadingMembers below.
struct NsConstant {
  const char* ns;
  const char* name;
  JitValue (*build)();  // late-bound so M_PI etc. evaluate at build time
};

inline JitValue _ns_const_pi()  { return _ns_adapt::v_float(std::numbers::pi); }
inline JitValue _ns_const_e()   { return _ns_adapt::v_float(std::numbers::e); }
inline JitValue _ns_const_inf() {
  return _ns_adapt::v_float(std::numeric_limits<double>::infinity());
}
inline JitValue _ns_const_nan() {
  return _ns_adapt::v_float(std::numeric_limits<double>::quiet_NaN());
}

inline const NsConstant kNsConstants[] = {
  {"Math", "pi",  &_ns_const_pi},
  {"Math", "e",   &_ns_const_e},
  {"Math", "inf", &_ns_const_inf},
  {"Math", "nan", &_ns_const_nan},
};

inline JitValue _ns_sys_argv() {
  return {TAG_ARRAY, reinterpret_cast<int64_t>(culebra_runtime_sys_argv())};
}
inline JitValue _ns_sys_executable() {
  return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(
                          culebra::current_executable_path()))};
}
// `Sys.script` — the entry script's absolute path, or nil when there is no
// source file at runtime (an AOT binary never sets the holder, and the source
// Isolate.spawn_source runs is no file).
inline JitValue _ns_sys_script() {
  const auto& sp = culebra::main_script_path();
  if (sp.empty() || culebra::current_source_origin()) return {TAG_NIL, 0};
  return {TAG_STRING, reinterpret_cast<int64_t>(_culebra_heap_str(sp))};
}

// The members a namespace holds ahead of its table-driven ones: Sys's, which
// are read off the process when the namespace is built. `keys()` is insertion
// order, so they come first.
inline const NsConstant kNsLeadingMembers[] = {
  {"Sys", "argv",       &_ns_sys_argv},
  {"Sys", "executable", &_ns_sys_executable},
  {"Sys", "script",     &_ns_sys_script},
};

// --- Trampoline + factory + lazy table ---

// Build the canonical slab for an args-rest method (range/iota,
// Isolate.spawn_source): the positionals bind the params ahead of
// `args_rest_idx` in order, the rest collect into a fresh Array there, and
// each remaining slot fills from `merged` kwargs (moved out) or its default.
// Mirrors the binder of a user `fn (a, *args, k: 1)`, so the bare-positional
// trampoline and the kwarg/splat resolver hand the adapter an identical slab.
// The caller owns +1
// on every positional and every value in `merged`; ownership transfers into
// the returned slab (released by the caller after the adapter runs). On a
// missing-required / unknown-keyword error the slab and `merged` are released
// here before throwing. Called only under _jit_ns_dispatch_args_rest's pause.
inline std::vector<JitValue> _jit_ns_build_args_rest_slab(
    const NsParamMeta* pm, int64_t n_pos, JitValue* positional,
    culebra::MergedKwargs<JitValue>& merged, int64_t line, int64_t col) {
  std::vector<JitValue> slab(pm->n_params, JitValue{TAG_NIL, 0});
  const int64_t n_lead = std::min<int64_t>(n_pos, pm->args_rest_idx);
  for (int64_t i = 0; i < n_lead; i++) slab[i] = positional[i];
  auto* arr = culebra_runtime_array_new();
  for (int64_t i = n_lead; i < n_pos; i++)
    culebra_runtime_array_push(arr, positional[i].tag, positional[i].data);
  slab[pm->args_rest_idx] = {TAG_ARRAY, reinterpret_cast<int64_t>(arr)};
  auto cleanup = [&]() {
    for (auto& sv : slab) _culebra_value_release_impl(sv.tag, sv.data);
    for (auto& [_, v] : merged) _culebra_value_release_impl(v.tag, v.data);
  };
  for (int i = static_cast<int>(n_lead); i < pm->n_params; i++) {
    if (i == pm->args_rest_idx) continue;
    auto it = merged.find(pm->params[i].name);
    if (it != merged.end()) {
      slab[i] = it->second;
      merged.erase(it);
    } else if (pm->params[i].has_default) {
      slab[i] = _jit_default_from_canon(pm->params[i]);
    } else {
      cleanup();
      throw culebra::CulebraError("ArityError",
          culebra::missing_required_arg_message(pm->params[i].name),
          line, col);
    }
  }
  if (!merged.empty()) {
    auto bad = std::string(culebra::canonical_unknown_kwarg(merged));
    cleanup();
    throw culebra::CulebraError("TypeError",
        culebra::unknown_kwarg_message(bad), line, col);
  }
  return slab;
}

// Run an args-rest method's adapter over its canonical (caller-owned) slab,
// always releasing the slab afterward — including if the adapter throws.
// Shared by the bare-positional trampoline and the kwarg/splat resolver.
inline JitValue _jit_ns_dispatch_owned_slab(const NsMethod* m,
                                            std::vector<JitValue>& slab) {
  // The slab lives in a std::vector's heap buffer, which the conservative
  // collector does not scan (it walks the machine stack + registered globals
  // only). So its GC values — e.g. range/iota's positionals Array — are
  // unreachable from any root across the adapter's own allocations; a
  // GC_STRESS collect would sweep them, and the release() below would then
  // touch freed memory. Pause collection for the dispatch.
  culebra::gc::Heap::CollectPause _pause(_gc_heap());
  auto release = [&]() {
    for (auto& sv : slab) _culebra_value_release_impl(sv.tag, sv.data);
  };
  try {
    auto r = m->adapter(slab.data(), _ns_meta(m)->n_params);
    release();
    return r;
  } catch (...) {
    release();
    throw;
  }
}

// Build an args-rest method's slab and run its adapter over it. Collection
// stays paused from the rest Array's creation to the slab's release: the
// slab is heap the collector does not scan, and filling it allocates (a
// String default, Isolate.spawn_source's `name`), which would otherwise
// sweep the Array before the adapter reads it.
inline JitValue _jit_ns_dispatch_args_rest(
    const NsMethod* m, const NsParamMeta* pm, int64_t n_pos,
    JitValue* positional, culebra::MergedKwargs<JitValue>& merged,
    int64_t line, int64_t col) {
  culebra::gc::Heap::CollectPause _pause(_gc_heap());
  auto slab =
      _jit_ns_build_args_rest_slab(pm, n_pos, positional, merged, line, col);
  return _jit_ns_dispatch_owned_slab(m, slab);
}

// Core ns-method dispatch: arity-check `n_args` against `m`, run the adapter
// (consuming/releasing `args`), and backfill a positionless error to
// (line,col). Shared by the closure trampoline (which snapshots the call site
// from the thread-local) and the `NsMethod*`-driven entry used by
// compile_ns_call for Http / the nested Encoding codecs (which pass the
// argument/call position explicitly).
// `bline/bcol` is the call's boundary position (_jit_thread.boundary_*,
// snapshotted by the trampoline at entry so a nested call inside the body
// can't clobber it): where the interp's eval() would stamp a positionless
// error escaping this call. It equals the call site everywhere except a
// UFCS site, whose explicit errors (arity, param types) report at the
// argument list while its boundary is the postfix chain's head.
inline JitValue _jit_ns_method_dispatch(const NsMethod* m, int64_t n_args,
                                        JitValue* args, int64_t line,
                                        int64_t col, int64_t arg0_line,
                                        int64_t arg0_col, int64_t bline,
                                        int64_t bcol,
                                        const NsParamMeta* pm_hint = nullptr) {
  // The trampoline (the only caller with `pm` already in hand, needed for its
  // own arity gate) passes it through to skip a second _ns_meta lookup keyed
  // on the same `m`; the other callers leave this null and get it here.
  const NsParamMeta* pm = pm_hint ? pm_hint : _ns_meta(m);
  try {
    // Args-rest method (range/iota): build the same canonical
    // [rest-Array, kw-only...] slab the kwarg resolver produces, so a single
    // adapter shape serves both. The positionals are absorbed into the Array,
    // so the slab (not `args`) is what gets released afterward.
    if (pm && pm->args_rest_idx >= 0) {
      culebra::MergedKwargs<JitValue> none;
      return _jit_ns_dispatch_args_rest(m, pm, n_args, args, none, line, col);
    }
    auto release_args = [&]() {
      for (int64_t i = 0; i < n_args; i++) {
        _culebra_value_release_impl(args[i].tag, args[i].data);
      }
    };
    // Methods with NsParamMeta accept a variable arity (required params up to
    // the full param count); the kwarg resolver fills a full-arity slab and
    // bare positional calls pass a prefix. Methods without params keep the
    // strict fixed-arity check.
    if (pm) {
      if (!_ns_positional_count_ok(m, n_args)) {
        release_args();
        // Too few → required count; too many → the cap (interp parity), and
        // the keyword-only parameter the surplus one was written for.
        if (n_args > pm->max_arity)
          _ns_adapt::arity_error(m->ns, m->name, pm->max_arity, n_args, line,
                                 col, culebra::canon_kw_only_name(*pm));
        _ns_adapt::arity_error(m->ns, m->name, pm->min_arity, n_args, line,
                               col);
      }
    } else if (!_ns_positional_count_ok(m, n_args)) {
      release_args();
      _ns_adapt::arity_error(m->ns, m->name, m->arity, n_args, line, col);
    }
    // As-value / HOF path: a param-less method's lenient adapter would coerce a
    // wrong-typed leading positional (FS.read(5) → IOError, Tensor.from(5) →
    // empty), so reject it first. interp doesn't run a declared-type binder for
    // a callback — the method body's coercion fails with `Value::_throw_type_error`
    // ("expected <T>, got <actual>"); mirror that exact wording here
    // (not the binder's "parameter '<name>' expects <T>", which the syntactic
    // direct-call form emits inline in compile_ns_call). Reported at the
    // argument's position (arg0_line/col, threaded from the indirect call site).
    if (!pm && m->arg0_type != nullptr && n_args >= 1 &&
        !_culebra_value_matches_type(args[0].tag, args[0].data,
                                     m->arg0_type)) {
      const char* got = culebra_runtime_type_of(args[0].tag);
      release_args();
      culebra::throw_runtime_error_at(
          "TypeError", culebra::type_mismatch_message(m->arg0_type, got),
          arg0_line, arg0_col);
    }
    try {
      auto r = m->adapter(args, n_args);
      release_args();
      return r;
    } catch (...) {
      release_args();
      throw;
    }
  } catch (culebra::CulebraError& e) {
    _jit_backfill_error_pos(e, bline, bcol);
    throw;
  }
}

inline void _jit_ns_method_trampoline(
    JitValue* __ret, JitClosure* cls, int8_t self_tag, int64_t self_data,
    int64_t n_args, JitValue* args) {
  // The method ABI passes the receiver at +1 and the callee consumes it
  // (as _jit_native_entry does, fixed.inc.h). An ns method takes its receiver as args[0]
  // when it has one, so `self` is unused here — but it still has to be
  // released, on every exit including a throw below. Reaching this with a
  // receiver at all is the two-step member call (`Ns.Class.new(...)`, a
  // wrapped static): the `Ns.fn(...)` peephole passes none, and a nil is a
  // no-op release.
  JitOwnedVal _s{JitValue{self_tag, self_data}};
  // A dunder the native calls enters at this call (JitBorrowedCallSite).
  culebra_runtime_set_op_pos(_jit_thread.call_line, _jit_thread.call_col);
  const auto* m = reinterpret_cast<const NsMethod*>(
      cls->captures[0]->value.data);
  // As-value call (`let g = ns.method; g(...)`): the indirect-call codegen
  // threaded each argument's source position into _jit_thread.argpos_*. Type-check the
  // positionals against the method's declared param types with the interp
  // binder's wording ("parameter '<name>' expects <T>") at the argument's
  // position — exactly like a direct call. A HOF callback leaves the count 0,
  // so this is skipped and the dispatch's body-coercion arg0 check runs below
  // (matching the interp's callback wording). Args-rest methods (range/iota)
  // bind positionals into the rest Array, so they keep the dispatch path.
  // A wrong positional count is the interp's first answer (its binder
  // counts before it binds), so leave the report to the dispatch's arity
  // check below rather than type-checking arguments the call cannot fill.
  // `pm` is resolved once here and handed to the dispatch below, which would
  // otherwise look it up again under the same key.
  const NsParamMeta* pm = _ns_meta(m);
  if (_jit_thread.argpos_n > 0 && _ns_positional_count_ok(m, n_args)) {
    // `_ns_type_meta` carries every method's per-positional type (derived from
    // the canonical params), so all positionals — not just arg0 — are checked
    // here, matching the interp binder. An args-rest method binds the
    // positionals past its fixed params into the rest Array, so only those
    // ahead of it are checked here (the dispatch validates the rest).
    const NsParamMeta* tm = _ns_type_meta(m);
    for (int64_t i = 0; i < n_args && i < _jit_thread.argpos_n; i++) {
      std::string_view ty, pname;
      if (tm) {
        if (i < tm->n_params &&
            (tm->args_rest_idx < 0 || i < tm->args_rest_idx)) {
          ty = tm->params[i].type;
          pname = tm->params[i].name;
        }
      } else if (i == 0 && m->arg0_type) {  // canonical lookup failed: arg0 only
        ty = m->arg0_type;
        pname = m->arg0_name ? m->arg0_name : "";
      }
      if (!ty.empty() &&
          !_culebra_value_matches_type(args[i].tag, args[i].data, ty)) {
        for (int64_t k = 0; k < n_args; k++)
          _culebra_value_release_impl(args[k].tag, args[k].data);
        culebra::throw_runtime_error_at(
            "TypeError",
            culebra::param_type_error_message(pname, ty),
            _jit_thread.argpos_line[i], _jit_thread.argpos_col[i]);
      }
    }
  }
  // The closure ABI carries no line/col, so snapshot the positions recorded
  // just before this indirect call. Pass the call site for arity errors and
  // arg0's position for the (callback) body-coercion arg0 type check.
  { *__ret = _jit_ns_method_dispatch(m, n_args, args, _jit_thread.call_line,
                                 _jit_thread.call_col, _jit_thread.arg0_line,
                                 _jit_thread.arg0_col, _jit_thread.boundary_line,
                                 _jit_thread.boundary_col, pm); return; }
}

inline void _jit_ns_install_hooks();
inline JitClosure* _jit_make_ns_method_closure(const NsMethod* m) {
  // Every closure those hooks answer for is made here, so this is where they
  // are installed (see _jit_ns_install_hooks for why not at static-init time).
  _jit_ns_install_hooks();
  // Atomic w.r.t. collection: the closure is registered with the collector
  // by its constructor, before the capture cell exists, so a GC_STRESS
  // collect mid-build would find the cell unreachable (its only ref is the
  // slot being filled) and sweep it.
  culebra::gc::Heap::CollectPause _pause(_gc_heap());
  auto* cls = culebra_runtime_closure_new(
      reinterpret_cast<void*>(_jit_ns_method_trampoline), 1,
      m->arity < 0 ? JIT_VARIADIC_ARITY : static_cast<uint32_t>(m->arity),
      JIT_CLOSURE_NATIVE, /*meta=*/nullptr);
  cls->captures[0] = culebra_runtime_cell_new(
      TAG_LONG, reinterpret_cast<int64_t>(m));
  return cls;
}

// A keyword call's arguments, each +1 held from the moment the resolver takes
// them, so a throw anywhere releases what no binding took. The splat Objects
// stay held for the call: `named` views their property names.
struct _JitNsKwargs {
  std::vector<JitOwnedVal> pos;
  std::vector<JitOwnedVal> splats;
  culebra::MergedKwargs<JitOwnedVal> named;  // splat entries, then keywords
};

// Take a keyword call's arguments against `pm`. The positional count comes
// first: too many always fails, too few only when no keyword could fill the
// gap (a named required param binds later, as for a user fn). Args-rest
// methods carry no positional cap.
inline _JitNsKwargs _jit_ns_take_kwargs(
    const NsParamMeta* pm, int64_t n_pos, JitValue* positional, int64_t n_kw,
    const char* const* kw_keys, JitValue* kw_vals, int64_t n_splat,
    JitValue* splat_objs, int64_t line, int64_t col) {
  auto own = [](JitValue* vs, int64_t count) {
    std::vector<JitOwnedVal> owned;
    owned.reserve(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; i++) owned.emplace_back(vs[i]);
    return owned;
  };
  _JitNsKwargs call{own(positional, n_pos), own(splat_objs, n_splat), {}};
  auto kws = own(kw_vals, n_kw);
  const bool has_kw = n_kw > 0 || n_splat > 0;
  if (pm->args_rest_idx < 0 &&
      (n_pos > pm->max_arity || (!has_kw && n_pos < pm->min_arity)))
    throw culebra::CulebraError("ArityError",
        n_pos < pm->min_arity
            ? culebra::ns_fn_arity_error_message(pm->min_arity, n_pos)
            : culebra::ns_fn_arity_error_message(
                  pm->max_arity, n_pos, culebra::canon_kw_only_name(*pm)),
        line, col);
  for (auto& s : call.splats) {
    JitValue sv = s.borrow();
    if (auto err = _jit_splat_operand_error(sv); !err.empty())
      throw culebra::CulebraError("TypeError", err, line, col);
    auto* obj = reinterpret_cast<JitObject*>(sv.data);
    if (!obj->shape) continue;
    for (size_t k = 0; k < obj->prop_size(); k++)
      call.named.set(obj->prop_name(k),
                     JitOwnedVal::from_borrowed(obj->slots[k].value));
  }
  for (int64_t i = 0; i < n_kw; i++)
    call.named.set(kw_keys[i], std::move(kws[i]));
  return call;
}

// Bind taken arguments to `pm`'s leading params in order — positionals, then
// names, then defaults — and hand back the argv at +1. `target` is how many
// params the adapter takes: all of them for a slab, the arity for a fixed raw
// one, and for a variadic one (< 0) the prefix through the last param named.
inline std::vector<JitValue> _jit_ns_bind_params(
    const NsParamMeta* pm, int target, bool has_kw, _JitNsKwargs& call,
    int64_t line, int64_t col) {
  const int n = pm->n_params;
  const int n_pos = static_cast<int>(call.pos.size());
  if (target < 0) {
    target = std::max(n_pos, pm->min_arity);
    for (int i = n_pos; i < n; i++)
      if (call.named.contains(pm->params[i].name))
        target = std::max(target, i + 1);
  }
  target = std::min(target, n);
  auto check_type = [&](int i, const JitOwnedVal& v, int64_t l, int64_t c) {
    std::string_view ty = pm->params[i].type;
    if (!ty.empty() &&
        !_culebra_value_matches_type(v.borrow().tag, v.borrow().data, ty))
      throw culebra::CulebraError("TypeError",
          culebra::param_type_error_message(pm->params[i].name, ty), l, c);
  };
  std::vector<JitOwnedVal> argv;
  argv.reserve(static_cast<size_t>(std::max(target, n_pos)));
  for (int i = 0; i < n_pos; i++) {
    if (call.named.contains(pm->params[i].name))
      throw culebra::CulebraError("TypeError",
          culebra::positional_kw_conflict_message(pm->params[i].name),
          line, col);
    // At the argument's own position when the caller published one.
    bool at_arg = i < _jit_thread.argpos_n;
    check_type(i, call.pos[i], at_arg ? _jit_thread.argpos_line[i] : line,
               at_arg ? _jit_thread.argpos_col[i] : col);
    argv.push_back(std::move(call.pos[i]));
  }
  for (int i = n_pos; i < target; i++) {
    const CanonParam& p = pm->params[i];
    if (auto it = call.named.find(p.name); it != call.named.end()) {
      argv.push_back(std::move(it->second));
      call.named.erase(it);
      // A keyword's slot is known only here, so this is its one type check.
      check_type(i, argv.back(), line, col);
    } else if (!p.has_default) {
      // A call that named arguments reports the param it missed, as a user fn
      // does; a positional-only one keeps the count form (`Http.get()`).
      throw culebra::CulebraError("ArityError",
          has_kw ? culebra::missing_required_arg_message(p.name)
                 : culebra::ns_fn_arity_error_message(pm->min_arity, n_pos),
          line, col);
    } else if (p.default_kind != CanonDefault::None) {
      argv.emplace_back(_jit_default_from_canon(p));
    } else {
      throw culebra::CulebraError("TypeError", culebra::format(
          "argument '{}' cannot be skipped", p.name), line, col);
    }
  }
  if (!call.named.empty())
    throw culebra::CulebraError("TypeError", culebra::unknown_kwarg_message(
        culebra::canonical_unknown_kwarg(call.named)), line, col);
  std::vector<JitValue> out;
  out.reserve(argv.size());
  for (auto& a : argv) out.push_back(a.consume());
  return out;
}

// Resolve a keyword/splat call against the ns method `m`, consuming its
// positional/kwarg/splat values. A slab adapter (`_ns_meta`) takes every param
// with its defaults filled, having no callee prologue to expand an unfilled
// sentinel; any other takes raw positional argv, which the names bind into as
// the positional call would pass it. Returns false, consuming nothing, for a
// raw adapter when the call names nothing or `m` has no nameable params (no
// canonical signature, or `Math.max(*args)`).
inline bool _jit_ns_kwarg_resolve_core(
    const NsMethod* m, int64_t n_pos, JitValue* positional,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs, int64_t line, int64_t col,
    JitValue* out) {
  const bool has_kw = n_kw > 0 || n_splat > 0;
  const NsParamMeta* pm = _ns_meta(m);
  const bool slab = pm != nullptr;
  if (!slab) {
    pm = _ns_type_meta(m);
    if (!has_kw || !pm || pm->args_rest_idx >= 0 || pm->kwargs_rest_idx >= 0)
      return false;
  }
  // The argument vectors are heap the conservative collector does not scan, so
  // a traced-only String in them (a default-valued string param) would be swept
  // under GC_STRESS before the adapter reads it.
  culebra::gc::Heap::CollectPause _pause(_gc_heap());
  auto call = _jit_ns_take_kwargs(pm, n_pos, positional, n_kw, kw_keys,
                                  kw_vals, n_splat, splat_objs, line, col);

  // Args-rest method (range/iota): positionals collect into the rest Array
  // instead of binding fixed slots, so the variadic start/end args coexist
  // with the keyword-only `step` — the same slab the bare positional call gets.
  if (pm->args_rest_idx >= 0) {
    std::vector<JitValue> pos;
    culebra::MergedKwargs<JitValue> named;
    for (auto& v : call.pos) pos.push_back(v.consume());
    for (auto& [k, v] : call.named) named.items.emplace_back(k, v.consume());
    *out = _jit_at_pos(line, col, [&] {
      return _jit_ns_dispatch_args_rest(m, pm, n_pos, pos.data(), named, line,
                                        col);
    });
    return true;
  }

  auto argv = _jit_ns_bind_params(pm, slab ? pm->n_params : m->arity, has_kw,
                                  call, line, col);
  if (slab) {
    // Not through _jit_ns_method_dispatch: its positional arity gate would
    // wrongly count a keyword-only param's slot. `_jit_at_pos` anchors a
    // positionless adapter error (`Http.get(params: 5)`) at the call boundary.
    *out = _jit_at_pos(_jit_thread.boundary_line, _jit_thread.boundary_col,
                       [&] { return _jit_ns_dispatch_owned_slab(m, argv); });
  } else {
    *out = _jit_ns_method_dispatch(m, static_cast<int64_t>(argv.size()),
                                   argv.data(), line, col, line, col,
                                   _jit_thread.boundary_line,
                                   _jit_thread.boundary_col);
  }
  return true;
}

// Closure-ABI wrapper: extract the NsMethod from the closure and resolve.
// Returns false (the hook's "not mine" signal) for non-ns closures.
inline bool _jit_ns_kwarg_resolve(
    JitClosure* cls, int64_t n_pos, JitValue* positional, int64_t n_kw,
    const char* const* kw_keys, JitValue* kw_vals, int64_t n_splat,
    JitValue* splat_objs, int64_t line, int64_t col, JitValue* out) {
  if (cls->fn_ptr != reinterpret_cast<void*>(_jit_ns_method_trampoline)) {
    return false;
  }
  const auto* m = reinterpret_cast<const NsMethod*>(
      cls->captures[0]->value.data);
  return _jit_ns_kwarg_resolve_core(m, n_pos, positional, n_kw, kw_keys,
                                    kw_vals, n_splat, splat_objs, line, col,
                                    out);
}

// Callback-arity bounds for an ns-method closure handed to a HOF. Reads the
// sig's min_arity/max_arity/variadic (derived by CanonSig's constructor), so
// both backends gate an ns-method callback identically. Returns false for
// non-ns closures.
// Goes through _ns_type_meta (pointer-keyed, covers every method) rather
// than _canon_sig — this runs once per HOF call, and the string-keyed
// registry lookup would allocate on that path.
inline bool _jit_ns_callback_arity(JitClosure* cls, int64_t* cb_min,
                                   int64_t* cb_max) {
  if (cls->fn_ptr != reinterpret_cast<void*>(_jit_ns_method_trampoline)) {
    return false;
  }
  const auto* m = reinterpret_cast<const NsMethod*>(
      cls->captures[0]->value.data);
  const NsParamMeta* s = _ns_type_meta(m);
  if (!s) return false;  // no canonical sig → fall back to closure arity
  *cb_min = s->min_arity;
  *cb_max = s->variadic ? -1 : s->max_arity;
  return true;
}

// The dispatch layer's hooks into this one: what a kwarg call, an
// introspection and a HOF's arity check do with an ns-method closure.
// Installed from _jit_make_ns_method_closure, the one place such a closure
// comes from, because a header cannot root a registration any other way: an
// `inline const bool = []{...}()` is a COMDAT nothing odr-uses, and lld drops
// it — measured, `Http.get(url, headers: h)` answering "function does not
// accept keyword arguments". [[gnu::used]] does NOT rescue it: what runs the
// initializer is a separate static-init entry, associative to that COMDAT and
// collected with it. wrap.h states the rule.
inline void _jit_ns_install_hooks() {
  _jit_ns_kwarg_hook = &_jit_ns_kwarg_resolve;
  _jit_native_meta_hook = &_jit_ns_introspect_meta;  // defined below
  _jit_ns_callback_arity_hook = &_jit_ns_callback_arity;
}

// `rows` are the namespace's native rows (empty for a wrap-only namespace).
inline JitObject* _jit_build_namespace_object(std::string_view ns_name,
                                              std::span<const NsMethod> rows) {
  // Build with collection paused: the method closures and sub-namespace
  // objects are registered but not reachable from any root until they are
  // slotted, so a GC_STRESS collect mid-build would sweep them.
  culebra::gc::Heap::CollectPause _pause(_gc_heap());
  auto* obj = culebra_runtime_object_new();
  for (auto& c : kNsLeadingMembers) {
    if (ns_name != c.ns) continue;
    obj->append_slot(JitKeyName::source(c.name), c.build(), /*mut=*/false);
  }
  // Sub-namespace objects, created lazily and keyed by `sub` (e.g. "html").
  // Reachable from `obj` (a pinned root), so the marker keeps them + their
  // method closures alive for the program's lifetime. Kept in first-appearance
  // order: `keys()` reports insertion order, so a hash map's bucket order would
  // make the sub-namespace names come out differently from the interpreter
  // (and differently across runs).
  std::vector<std::pair<std::string_view, JitObject*>> subs;
  auto sub_object = [&](std::string_view name) {
    for (auto& [n, o] : subs)
      if (n == name) return o;
    return subs.emplace_back(name, culebra_runtime_object_new()).second;
  };
  auto add_method = [&](const NsMethod& m) {
    if (ns_name != m.ns) return;
    auto* fn = _jit_make_ns_method_closure(&m);
    JitValue fv{TAG_FUNC, reinterpret_cast<int64_t>(fn)};
    if (m.sub) {
      sub_object(m.sub)->append_slot(JitKeyName::source(m.name), fv,
                                     /*mut=*/false);
    } else {
      obj->append_slot(JitKeyName::source(m.name), fv, /*mut=*/false);
    }
  };
  for (const auto& m : rows) add_method(m);
  for (auto& m : _wrapped_ns_methods()) add_method(m);
  // Wrapped classes with no ctor/static rows still get their (empty)
  // class sub-object, mirroring the interp's registry walk. A `new` among
  // the rows just added makes one constructible — `Scene.Image(4, 4)` is the
  // same call as `Scene.Image.new(4, 4)`, as it is for a `class` decl. One
  // with no ctor (Scene.Texture, a handle you get from a factory) stays
  // unmarked: a `class` with no `new` hands back an empty instance, and
  // there is no empty native handle to answer with. Which subs are classes
  // is the registry's answer, not a member name's, so `Encoding.base64` and
  // its siblings stay namespaces however they grow.
  for (auto& wc : culebra::wrapped_class_names()) {
    if (ns_name != wc.ns) continue;
    auto* so = sub_object(wc.name);
    if (_find_property(so, "new")) so->is_class = true;
  }
  // Search.Index is the one class declared as a static row (kNsRows_Search)
  // rather than through wrap.h, so the registry above does not name it.
  if (ns_name == "Search") sub_object("Index")->is_class = true;
  for (auto& [name, sub] : subs) {
    obj->append_slot(name, JitValue{TAG_OBJECT, reinterpret_cast<int64_t>(sub)},
                     /*mut=*/false);
  }
  for (auto& c : kNsConstants) {
    if (ns_name != c.ns) continue;
    obj->append_slot(JitKeyName::source(c.name), c.build(), /*mut=*/false);
  }
  // Tag as a builtin namespace so an unknown-member read raises AttributeError
  // (see culebra_runtime_object_get_ic), matching the interpreter.
  obj->is_namespace = true;
  obj->ns_name = _intern_str(ns_name);  // process-lifetime, NUL-terminated
  return obj;
}

// The names the object above holds at its top level for the native
// namespace `ns`, read from the same tables without building it: `culebra
// lint` checks a member against them (tests/lint_members_test.sh holds the
// two together against every namespace's keys()).
inline std::vector<std::string_view> ns_top_level_names(std::string_view ns) {
  std::vector<std::string_view> out;
  for (auto& c : kNsLeadingMembers)
    if (ns == c.ns) out.push_back(c.name);
  auto add_method = [&](const NsMethod& m) {
    if (ns == m.ns) out.push_back(m.sub ? m.sub : m.name);
  };
  if (const NsGroupRef* ref = _ns_group_ref(ns); ref && ref->group)
    for (const auto& m : ref->group->rows) add_method(m);
  for (const auto& m : _wrapped_ns_methods()) add_method(m);
  for (const auto& wc : culebra::wrapped_class_names())
    if (ns == wc.ns) out.push_back(wc.name);
  for (auto& c : kNsConstants)
    if (ns == c.ns) out.push_back(c.name);
  return out;
}

// Keyed heterogeneously so a resolve can look up the `const char*` the codegen
// passes without building a std::string per read.
template <class V>
using _NameMap =
    std::unordered_map<std::string, V, culebra::sv_hash, culebra::sv_equal>;

struct _JitNamespaceTable {
  _NameMap<JitObject*> entries;
  // Bare builtin function globals (`inspect`, `type_of`, `range`, ...) used
  // as first-class values, materialized lazily as ns-method closures. Same
  // lifetime/teardown order as `entries` — both hold heap values that must
  // be released before the GC heap substate (a lower slot) is destroyed.
  _NameMap<JitClosure*> builtin_fns;
  // Memo for the bare function globals written in culebra (the matcher
  // family, the String helpers). Each is a member slot of its group Object in
  // `entries`, which holds the reference and is pinned for the Runtime's
  // lifetime — so this map borrows and needs no teardown of its own.
  _NameMap<JitClosure*> lazy_fns;
  ~_JitNamespaceTable() {
    for (auto& [_, obj] : entries) {
      _culebra_value_release_impl(TAG_OBJECT,
                                  reinterpret_cast<int64_t>(obj));
    }
    for (auto& [_, cls] : builtin_fns) {
      _culebra_value_release_impl(TAG_FUNC,
                                  reinterpret_cast<int64_t>(cls));
    }
  }
};

// Bare builtin function globals, exposed as first-class values by reusing
// the ns-method closure machinery (shared trampoline + arity check). A
// compiled program reaches every one of them by name, through
// culebra_runtime_namespace_get, whether it calls it or passes it around.
// `ns` is empty — these are not namespaced; the trampoline uses it only for
// arity-error text, which `_ns_adapt::arity_error` renders name-only when
// blank.
//
// Each is a symbol of its own, the unit of AOT linkage that a namespace's
// group is (ns_group_symbol): `culebra build` emits a reference to each one
// the program names, so a binary carries those adapters and not the rest
// (`__eff_recapture`'s effects machinery, `grid`, the matchers...). The rule:
// `culebra_builtin_fn_<name>`, an internal `__x` spelled `x_internal`; the
// definitions follow it by hand, and one that doesn't is an undefined symbol
// at the AOT link.
inline std::string builtin_fn_symbol(std::string_view name) {
  std::string s = "culebra_builtin_fn_";
  if (name.starts_with("__")) {
    s += name.substr(2);
    s += "_internal";
  } else {
    s += name;
  }
  return s;
}
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_inspect{
    "", "inspect", 1, &_ns_io_inspect};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_print{
    "", "print", 1, &_ns_io_print};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_println{
    "", "println", 1, &_ns_io_println};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_type_of{
    "", "type_of", 1, &_ns_global_type_of};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_class_of{
    "", "class_of", 1, &_ns_global_class_of};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_same{
    "", "same", 2, &_ns_global_same};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_desc{
    "", "desc", 1, &_ns_global_desc};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_to_long{
    "", "to_long", 2, &_ns_global_to_long};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_to_float{
    "", "to_float", 1, &_ns_global_to_float};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_to_string{
    "", "to_string", 1, &_ns_global_to_string};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_hash{
    "", "hash", 1, &_ns_global_hash};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_eff_copy_internal{
    "", "__eff_copy", 1, &_ns_global_eff_copy};
CULEBRA_NS_GROUP_LINKAGE const NsMethod
    culebra_builtin_fn_eff_recapture_internal{
        "", "__eff_recapture", 2, &_ns_global_eff_recapture};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_eff_abort_internal{
    "", "__eff_abort", 1, &_ns_global_eff_abort};
CULEBRA_NS_GROUP_LINKAGE const NsMethod
    culebra_builtin_fn_eff_catch_abort_internal{
        "", "__eff_catch_abort", 1, &_ns_global_eff_catch_abort};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_for_iter_internal{
    "", "__for_iter", 1, &_ns_global_for_iter};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_raise_internal{
    "", "__raise", 2, &_ns_global_raise};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_raise_at_internal{
    "", "__raise_at", 3, &_ns_global_raise_at};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_range{
    "", "range", -1, &_ns_global_range};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_iota{
    "", "iota", -1, &_ns_global_iota};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_repeat{
    "", "repeat", 2, &_ns_global_repeat};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_grid{
    "", "grid", -1, &_ns_global_grid};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_Range{
    "", "Range", -1, &_ns_global_range_ctor};
// Matchers, native so a failure carries the call site's position.
// `assert_throws` is not here — it stays in the __Matchers preamble.
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_true{
    "", "assert_true", 2, &_ns_assert_true};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_false{
    "", "assert_false", 2, &_ns_assert_false};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_eq{
    "", "assert_eq", 3, &_ns_assert_eq};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_ne{
    "", "assert_ne", 3, &_ns_assert_ne};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_lt{
    "", "assert_lt", 3, &_ns_assert_lt};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_le{
    "", "assert_le", 3, &_ns_assert_le};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_gt{
    "", "assert_gt", 3, &_ns_assert_gt};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_ge{
    "", "assert_ge", 3, &_ns_assert_ge};
CULEBRA_NS_GROUP_LINKAGE const NsMethod culebra_builtin_fn_assert_close{
    "", "assert_close", 4, &_ns_assert_close};

// Every one, for the lanes that run in this process and for the compilers'
// name sets (is_stdlib_global, the lint); an AOT binary resolves through the
// list its program object emitted instead (builtin_fns()), and nothing the
// archive emits may read this one, or every row would link
// (check_aot_feature_axes.sh keeps that so).
inline const NsMethod* const kBuiltinFns[] = {
    &culebra_builtin_fn_inspect,
    &culebra_builtin_fn_print,
    &culebra_builtin_fn_println,
    &culebra_builtin_fn_type_of,
    &culebra_builtin_fn_class_of,
    &culebra_builtin_fn_same,
    &culebra_builtin_fn_desc,
    &culebra_builtin_fn_to_long,
    &culebra_builtin_fn_to_float,
    &culebra_builtin_fn_to_string,
    &culebra_builtin_fn_hash,
    &culebra_builtin_fn_eff_copy_internal,
    &culebra_builtin_fn_eff_recapture_internal,
    &culebra_builtin_fn_eff_abort_internal,
    &culebra_builtin_fn_eff_catch_abort_internal,
    &culebra_builtin_fn_for_iter_internal,
    &culebra_builtin_fn_raise_internal,
    &culebra_builtin_fn_raise_at_internal,
    &culebra_builtin_fn_range,
    &culebra_builtin_fn_iota,
    &culebra_builtin_fn_repeat,
    &culebra_builtin_fn_grid,
    &culebra_builtin_fn_Range,
    &culebra_builtin_fn_assert_true,
    &culebra_builtin_fn_assert_false,
    &culebra_builtin_fn_assert_eq,
    &culebra_builtin_fn_assert_ne,
    &culebra_builtin_fn_assert_lt,
    &culebra_builtin_fn_assert_le,
    &culebra_builtin_fn_assert_gt,
    &culebra_builtin_fn_assert_ge,
    &culebra_builtin_fn_assert_close,
};

#if defined(CULEBRA_RT_DEFINE_RUNTIME) || defined(CULEBRA_RT_FEATURE_ARCHIVE)
// The AOT binary's list, emitted into the program object by `culebra build`
// (Lowering::build_object): the builtins the program names, nothing else.
extern "C" const NsMethod* const culebra_aot_builtin_fns[];
extern "C" const int64_t culebra_aot_builtin_fn_count;
inline std::span<const NsMethod* const> builtin_fns() {
  return {culebra_aot_builtin_fns,
          static_cast<size_t>(culebra_aot_builtin_fn_count)};
}
#else
inline std::span<const NsMethod* const> builtin_fns() { return kBuiltinFns; }
#endif

namespace _ns_spec_detail {
// The NsMethod* → canonical-sig table for the rows `pred` admits (null pred
// = every row). Pointer-keyed so the per-call lookups below never build a
// string key — `_canon_sig` (string-keyed, allocates) runs only here, once
// per row at build time.
inline std::unordered_map<const NsMethod*, const NsParamMeta*> sig_table(
    bool (*pred)(const NsMethod*)) {
  std::unordered_map<const NsMethod*, const NsParamMeta*> t;
  auto add = [&](const NsMethod& nm) {
    if (pred && !pred(&nm)) return;
    if (const CanonSig* s = _canon_sig(&nm)) t.emplace(&nm, s);
    // else: canonical lookup failed — skip, callers fall back
  };
  _each_linked_ns_row(add);
  for (const auto* nm : builtin_fns()) add(*nm);
  for (const auto& nm : _wrapped_ns_methods()) add(nm);
  return t;
}
}  // namespace _ns_spec_detail

// The canonical spec for every method whose adapter consumes a kwarg/default
// slab (drives kwarg/arity dispatch), or null for the rest.
inline const NsParamMeta* _ns_meta(const NsMethod* m) {
  static const auto table = _ns_spec_detail::sig_table(
      [](const NsMethod* nm) { return _ns_method_uses_kwarg_slab(nm); });
  auto it = table.find(m);
  return it == table.end() ? nullptr : it->second;
}

// Per-positional type view for EVERY method (not gated by _ns_method_uses_
// kwarg_slab). The closure trampoline consults this to type-check each
// positional at the argument's source position — exactly like the interp binder
// — instead of letting a pure-positional adapter coerce a wrong-typed arg (e.g.
// `FS.rename(a, 5)` silently running rename on ""). Distinct from `_ns_meta`,
// which gates kwarg/arity DISPATCH; widening this type-only view to all methods
// cannot change dispatch. Same canonical source (_canon_sig) → no drift.
inline const NsParamMeta* _ns_type_meta(const NsMethod* m) {
  static const auto table = _ns_spec_detail::sig_table(nullptr);
  auto it = table.find(m);
  return it == table.end() ? nullptr : it->second;
}

// Introspection view of a native stdlib closure. `fn.params` /
// `.return_type` read the JitParamMeta a closure carries, and every native
// stdlib closure shares one trampoline over a NsMethod its capture names —
// so rather than build one per closure, derive it from that same canonical
// source, which is where the interpreter reads it too. The two cannot
// drift.
namespace _ns_introspect_detail {
struct NativeMeta {
  std::vector<std::string> names;      // stable storage for the cstrings
  std::vector<std::string> types;
  std::vector<const char*> name_ptrs;
  std::vector<const char*> type_ptrs;
  std::vector<uint8_t> has_default_bits;
  std::vector<uint8_t> mut_bits;
  std::string return_type;
  JitParamMeta meta{};
};

inline std::unique_ptr<NativeMeta> build(const NsMethod* m) {
  const CanonSig* sig = _canon_sig(m);
  if (!sig) return nullptr;
  auto nm = std::make_unique<NativeMeta>();
  size_t n = static_cast<size_t>(sig->n_params);
  nm->names.reserve(n);
  nm->types.reserve(n);
  nm->has_default_bits.assign((n + 7) / 8, 0);
  nm->mut_bits.assign((n + 7) / 8, 0);
  int64_t kwargs_rest_idx = -1, first_kw_only_idx = -1;
  for (size_t i = 0; i < n; i++) {
    const auto& cp = sig->params[i];
    // `*args` is a synthetic overflow slot, not a positional parameter — the
    // interp's own params view omitted it, so this one does too.
    if (cp.args_rest) continue;
    size_t k = nm->names.size();
    nm->names.emplace_back(cp.name);
    nm->types.emplace_back(cp.type);
    if (cp.has_default)
      nm->has_default_bits[k / 8] |= static_cast<uint8_t>(1u << (k % 8));
    if (cp.mut) nm->mut_bits[k / 8] |= static_cast<uint8_t>(1u << (k % 8));
    if (cp.kwargs_rest && kwargs_rest_idx < 0)
      kwargs_rest_idx = static_cast<int64_t>(k);
    if (cp.kw_only && first_kw_only_idx < 0)
      first_kw_only_idx = static_cast<int64_t>(k);
  }
  for (auto& s : nm->names) nm->name_ptrs.push_back(s.c_str());
  for (auto& s : nm->types) nm->type_ptrs.push_back(s.c_str());
  nm->return_type = std::string(sig->return_type);
  nm->meta = JitParamMeta{nm->name_ptrs.data(),
                          nm->has_default_bits.data(),
                          nm->name_ptrs.size(),
                          kwargs_rest_idx,
                          first_kw_only_idx,
                          // A native FunctionValue carries no name of its own;
                          // the interp adopts the name a member read looked
                          // up, so a namespace's method reports it and a bare
                          // global (`println`, read through no member) does
                          // not.
                          (m->ns && m->ns[0] != '\0') ? m->name : "",
                          nm->return_type.c_str(),
                          nm->mut_bits.data(),
                          nm->type_ptrs.data(),
                          // Nothing neutralizes a native's annotations, so the
                          // declared and effective views are the same one.
                          nm->type_ptrs.data(),
                          sig->min_arity,
                          sig->variadic ? -1 : sig->max_arity,
                          // A native body closes over nothing.
                          /*mut_capture_names=*/nullptr,
                          /*n_mut_captures=*/0};
  return nm;
}
}  // namespace _ns_introspect_detail

inline const JitParamMeta* _jit_ns_introspect_meta(JitClosure* cls) {
  if (!cls || cls->fn_ptr != reinterpret_cast<void*>(_jit_ns_method_trampoline))
    return nullptr;
  const auto* m = reinterpret_cast<const NsMethod*>(
      cls->captures[0]->value.data);
  static std::vector<std::unique_ptr<_ns_introspect_detail::NativeMeta>> storage;
  static const std::unordered_map<const NsMethod*, const JitParamMeta*> table =
      [&] {
        std::unordered_map<const NsMethod*, const JitParamMeta*> t;
        auto add = [&](const NsMethod& nm) {
          auto built = _ns_introspect_detail::build(&nm);
          if (!built) return;
          t.emplace(&nm, &built->meta);
          storage.push_back(std::move(built));
        };
        _each_linked_ns_row(add);
        for (const auto* nm : builtin_fns()) add(*nm);
        for (const auto& nm : _wrapped_ns_methods()) add(nm);
        return t;
      }();
  auto it = table.find(m);
  return it == table.end() ? nullptr : it->second;
}


// Materialize (once, cached + pinned for the isolate's lifetime) the closure
// for a bare builtin function name, or null if `name` is not one. Mirrors
// `_jit_namespace_get_or_build`'s caching/pinning so the value can be passed
// around like any user closure without the GC reclaiming it between uses.
inline JitClosure* _jit_builtin_fn_closure(_JitNamespaceTable& t,
                                           std::string_view name) {
  auto& cache = t.builtin_fns;
  auto it = cache.find(name);
  if (it != cache.end()) return it->second;
  for (const auto* m : builtin_fns()) {
    if (name != m->name) continue;
    auto* cls = _jit_make_ns_method_closure(m);
    _gc_heap().pin(cls);
    cache.emplace(name, cls);
    return cls;
  }
  return nullptr;
}

// Namespace names this dispatcher knows how to build. Every group in the
// index counts, linked or not (see _jit_namespace_get_or_build).
inline bool _is_known_ns(std::string_view name) {
  if (_ns_group_ref(name)) return true;
  for (auto& m : _wrapped_ns_methods()) if (name == m.ns) return true;
  // A wrapped class with no ctor/static still binds its (empty) class
  // object on the interp side — keep the ns known here so the drift
  // check and bare resolve stay symmetric.
  for (auto& wc : culebra::wrapped_class_names())
    if (name == wc.ns) return true;
  for (auto& c : kNsConstants) if (name == c.ns) return true;
  // Sys has only these in some configs.
  for (auto& c : kNsLeadingMembers) if (name == c.ns) return true;
  return false;
}

// Resolve `Ns[.sub].method` to its NsMethod, or null. `sub` is nullptr for a
// top-level method (e.g. Http.get) and the sub-namespace name for a nested one
// (e.g. Encoding.base64.encode → sub="base64"). Resolution is by name (not a
// baked pointer) so the same call works under AOT, where the row table
// address differs from JIT-compile time.
inline const NsMethod* _lookup_ns_method(std::string_view ns,
                                         std::string_view method,
                                         const char* sub = nullptr) {
  auto match = [&](const NsMethod& m) {
    bool sub_match = sub == nullptr
                         ? m.sub == nullptr
                         : (m.sub != nullptr && std::string_view(sub) == m.sub);
    return sub_match && ns == m.ns && method == m.name;
  };
  if (const NsGroupRef* g = _ns_group_ref(ns); g && g->group)
    for (const auto& m : g->group->rows) if (match(m)) return &m;
  for (auto& m : _wrapped_ns_methods()) if (match(m)) return &m;
  return nullptr;
}

// --- Lazy source-module (Time/Regex/Term/Args/Log) builder registry ---------
//
// The interp binds these culebra-source modules lazily (initialize_lazy) and
// re-resolves them per environment, so a closure shipped to another isolate is
// rebuilt there from the same source — it never carries the native members
// that make the module Object non-Sendable. The JIT mirrors this without a
// per-runtime source eval: each module's builder is the captureless
// `fn(){ <module body>; <Module Object> }` already present in the preamble
// (e.g. `_time_module`). The JIT splice runs `_lazy_ns_register(name, builder)`
// once at entry-module top level, which records the builder's machine-code
// fn_ptr here. fn_ptrs are process-global (the same JIT-compiled body runs on
// any Runtime, like a deserialized closure's shared fn_ptr), so a child isolate
// resolves the module by rebuilding a captureless closure on its own heap and
// invoking it — exactly how run_isolate_child_jit rebuilds user closures.
inline std::mutex& _lazy_ns_builder_mutex() {
  static std::mutex m;
  return m;
}
// A Runtime a source started (Isolate.spawn_source) registers and finds its
// builders in that source's own table instead, since its code goes when the
// source's last Runtime does (culebra::SourceOrigin).
using _LazyNsBuilder = culebra::LazyNsBuilder;
inline _NameMap<_LazyNsBuilder>& _lazy_ns_builders() {
  static _NameMap<_LazyNsBuilder> r;
  return r;
}
inline void _lazy_ns_register_builder(const std::string& name, void* fn_ptr,
                                      uint64_t flags,
                                      const JitParamMeta* meta) {
  if (const auto& origin = culebra::current_source_origin()) {
    std::lock_guard<std::mutex> lk(origin->builders_m);
    origin->builders.insert_or_assign(name,
                                      _LazyNsBuilder{fn_ptr, flags, meta});
    return;
  }
  std::lock_guard<std::mutex> lk(_lazy_ns_builder_mutex());
  _lazy_ns_builders().insert_or_assign(name,
                                       _LazyNsBuilder{fn_ptr, flags, meta});
}
inline _LazyNsBuilder _lazy_ns_builder(std::string_view name) {
  if (const auto& origin = culebra::current_source_origin()) {
    std::lock_guard<std::mutex> lk(origin->builders_m);
    if (auto it = origin->builders.find(std::string(name));
        it != origin->builders.end())
      return it->second;
  }
  std::lock_guard<std::mutex> lk(_lazy_ns_builder_mutex());
  auto it = _lazy_ns_builders().find(name);
  return it == _lazy_ns_builders().end() ? _LazyNsBuilder{} : it->second;
}

// Every bare name the stdlib answers without a binding: a kBuiltinFns row, or
// a bare function one of the culebra-source groups exports. Single source for
// the compilers' is_stdlib_global and for the disjointness the namespace memo
// below relies on — culebra_runtime_namespace_get consults that memo first, so
// a name in both sets would silently change which one a bare read resolves to.
inline bool _is_bare_stdlib_fn(std::string_view name) {
  for (const auto* m : kBuiltinFns)
    if (name == m->name) return true;
  return !culebra::lazy_fn_group_of(name).empty();
}

inline JitObject* _jit_namespace_get_or_build(std::string_view name) {
  auto& table = culebra::runtime_substate<_JitNamespaceTable>(
                    culebra::kSlotJitNamespaceTable).entries;
  auto it = table.find(name);
  if (it != table.end()) return it->second;
  // Past the memo: this Runtime is about to build `name`, so every namespace
  // that exists anywhere passes here exactly once. Release drops the check;
  // `just test-assert` is the lane that runs it.
  assert(!_is_bare_stdlib_fn(name) &&
         "namespace name collides with a bare stdlib function name");
  // A lazy source module: build it on the current Runtime by invoking the
  // registered captureless builder closure (arity 0, no captures). The result
  // is the module Object (refcount 1); the table + pin hold that single ref for
  // the Runtime's lifetime, same discipline as the native path below.
  if (auto bd = _lazy_ns_builder(name); bd.fn_ptr) {
    auto* cls = culebra_runtime_closure_new(bd.fn_ptr, /*n_captures=*/0,
                                            /*arity=*/0, bd.flags, bd.meta);
    // Owned across the call: a builder that throws (one frame past the
    // depth limit, say) still releases it.
    JitOwnedVal builder(TAG_FUNC, reinterpret_cast<int64_t>(cls));
    // No call entered it, so it takes no site: the reference that built it
    // places what it raises (the executor's NsGet).
    JitBorrowedCallSite site{0, 0};
    JitOwnedVal r(_culebra_invoke0(cls));
    // a builder must return its namespace Object
    if (r.borrow().tag != TAG_OBJECT) return nullptr;
    auto* obj = reinterpret_cast<JitObject*>(r.consume().data);
    // Tag it as a closed namespace like the native path below does. Every
    // reference (entry module, closure, child isolate) resolves through here,
    // so one write per Runtime covers them all.
    if (const char* ns = culebra::lazy_namespace_static_name(name)) {
      assert(!obj->class_meta_of());  // ns_name shares the meta's slot
      obj->is_namespace = true;
      obj->ns_name = ns;  // static storage, outlives every Runtime
    }
    table.emplace(name, obj);
    _gc_heap().pin(obj);
    return obj;
  }
  if (!_is_known_ns(name)) return nullptr;
  // An AOT binary links only the groups `culebra build` saw the program name,
  // so an index entry with no group is a scan miss — say so, rather than hand
  // back an empty object whose members all read as nil.
  const NsGroupRef* ref = _ns_group_ref(name);
  if (ref && !ref->group) {
    culebra::throw_runtime_error_at(
        "InternalError",
        culebra::format("namespace '{}' is not linked into this binary "
                        "(culebra build links the namespaces the program "
                        "names; a source it runs with Isolate.spawn_source "
                        "can name more with `--with {}`)",
                        name, culebra::public_ns_name(name)),
        0, 0);
  }
  auto* obj = _jit_build_namespace_object(
      name, ref ? ref->group->rows : std::span<const NsMethod>{});
  table.emplace(name, obj);
  // Cached for the program's lifetime and reached only through this table
  // (off any scanned stack between uses), so pin it as a permanent root; the
  // marker traces its method closures as children.
  _gc_heap().pin(obj);
  return obj;
}

// Resolve a bare stdlib function global (matcher family, String helpers) to the one
// closure its group module built on this Runtime, or null if `name` is not
// one. The group Object is built + pinned by _jit_namespace_get_or_build, so
// reading the member out of its slot — rather than through property access,
// which hands back a fresh bound view each time — gives every module the same
// function value. That is the JIT's counterpart to the interp's single global
// binding, and what makes `assert_eq` captured in one module compare equal to
// `assert_eq` read in another. The result is borrowed: the group Object owns
// it and outlives every caller (see _JitNamespaceTable::lazy_fns).
inline JitClosure* _jit_lazy_fn_closure(_JitNamespaceTable& t,
                                        std::string_view name) {
  // Memo first: a name outside every group is never in it, so the group scan
  // only runs before the first resolve of a name that is.
  auto it = t.lazy_fns.find(name);
  if (it != t.lazy_fns.end()) return it->second;
  auto group = culebra::lazy_fn_group_of(name);
  if (group.empty()) return nullptr;
  auto* obj = _jit_namespace_get_or_build(group);
  if (!obj) return nullptr;
  auto slot = obj->find_slot(name);
  if (slot == static_cast<size_t>(-1)) return nullptr;
  auto member = obj->slots[slot].value;
  if (member.tag != TAG_FUNC) return nullptr;
  auto* cls = reinterpret_cast<JitClosure*>(member.data);
  t.lazy_fns.emplace(name, cls);
  return cls;
}

extern "C" {
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_namespace_get(const char* name,
                               int8_t* out_tag, int64_t* out_data) {
  std::string_view nm(name ? name : "");
  auto& table = culebra::runtime_substate<_JitNamespaceTable>(
      culebra::kSlotJitNamespaceTable);
  // A namespace already built on this Runtime, which is what a hot loop's
  // every read of `Math` / `Vector2` / ... is. The three tables are disjoint
  // by construction — `entries` is keyed by namespace names, kBuiltinFns and
  // lazy_fn_groups by bare function names — so which one is consulted first
  // is a cost question, not a semantic one. Behind the two function lookups
  // this read also paid a certain-miss 15-entry scan of kBuiltinFns and the
  // nested lazy_fn_groups scan, every time.
  if (auto it = table.entries.find(nm); it != table.entries.end()) {
    culebra_runtime_value_retain(TAG_OBJECT,
                                 reinterpret_cast<int64_t>(it->second));
    *out_tag = TAG_OBJECT;
    *out_data = reinterpret_cast<int64_t>(it->second);
    return;
  }
  // Bare builtin function used as a value (`let f = inspect`, `map(type_of)`,
  // `assert_eq`); the culebra-source ones (matcher family, String helpers)
  // resolve the same way, through their group module.
  JitClosure* cls = _jit_builtin_fn_closure(table, nm);
  if (!cls) cls = _jit_lazy_fn_closure(table, nm);
  if (cls) {
    culebra_runtime_value_retain(TAG_FUNC, reinterpret_cast<int64_t>(cls));
    *out_tag = TAG_FUNC;
    *out_data = reinterpret_cast<int64_t>(cls);
    return;
  }
  auto* obj = _jit_namespace_get_or_build(nm);
  if (!obj) {
    culebra::throw_runtime_error_at(
        "NameError",
        culebra::format("undefined variable '{}'", name ? name : ""),
        0, 0);
  }
  culebra_runtime_value_retain(TAG_OBJECT,
                                reinterpret_cast<int64_t>(obj));
  *out_tag = TAG_OBJECT;
  *out_data = reinterpret_cast<int64_t>(obj);
}

// Record a lazy source module's builder fn_ptr under `name`. Emitted by the JIT
// splice as `_lazy_ns_register("Time", _time_module)` at entry-module top level;
// `builder` is the captureless `fn(){ <module body>; <Object> }` closure. Only
// its machine-code fn_ptr is kept (process-global, valid on any Runtime); the
// closure object itself is not retained. namespace_get rebuilds + invokes it
// per Runtime. See _jit_namespace_get_or_build.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void
culebra_runtime_lazy_ns_register(const char* name, int8_t builder_tag,
                                  int64_t builder_data) {
  if (builder_tag != TAG_FUNC) return;  // splice only ever passes a closure
  auto* c = reinterpret_cast<JitClosure*>(builder_data);
  // A module builder closes over nothing (it references only builtins +
  // its own locals), so the per-Runtime rebuild uses 0 captures. A non-zero
  // count means the builder body accidentally referenced an entry-module
  // global (the free-var analysis's UFCS-candidate check can pull one in via
  // a call-form `x.name(...)` where `name` collides with a user global fn —
  // see the dynamic-perform cycle notes); the rebuilt closure would then read
  // a capture cell that was never populated, a release-silent null deref.
  // Fail loudly here instead, at the point the mistake was made.
  if (c->n_captures != 0) {
    throw culebra::CulebraError(
        "InternalError",
        culebra::format("lazy-ns builder '{}' must be captureless (has {} "
                        "capture(s)) — a call-form method name in its body "
                        "likely collides with a user global fn",
                        name ? name : "?", c->n_captures),
        0, 0);
  }
  _lazy_ns_register_builder(name ? name : "", c->fn_ptr, c->flags, c->meta);
}

// Cold arm of jit.h's emit_reject_bare_builtin_method. The codegen filter
// (builtin method name + Nil read + no own slot) is receiver-blind, but a
// bare `x.map` is rejected only when the receiver's own builtin table would
// have dispatched it (the retired tree-walker's reject_if_bare rule);
// any other miss — class object, class instance, plain dict, range — reads
// as nil. Decide with the canonical tables so the lanes can never drift:
// throw the shared TypeError when the binder would dispatch, else return and
// the Nil read stands.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE void culebra_runtime_bare_builtin_reject(
    int8_t tag, int64_t data, const char* key, int64_t line, int64_t col) {
  std::string_view name(key);
  bool would_dispatch = false;
  switch (tag) {
    case TAG_STRING:
    case TAG_STRINGVIEW:
      would_dispatch = culebra::canon_string_sigs().contains(name);
      break;
    case TAG_SET:
      would_dispatch = culebra::canon_set_sigs().contains(name);
      break;
    case TAG_TUPLE:
      would_dispatch = culebra::canon_tuple_sigs().contains(name);
      break;
    case TAG_ARRAY:
      would_dispatch = culebra::canon_array_sigs().contains(name);
      break;
    case TAG_TENSOR:
      would_dispatch = culebra::canon_tensor_sigs().contains(name);
      break;
    case TAG_OBJECT: {
      auto* obj = reinterpret_cast<JitObject*>(data);
      // Shared.new views bypass every reject site in the interp (misses read
      // the frozen tree, nil on absence) — mirror that.
      if (obj->is_shared_val) return;
      // A user property — own or proto, e.g. a getter that returned nil —
      // is first-class on both backends; never reject it.
      if (_find_property(obj, JitKeyName::source(key))) return;
      // interp's ObjectValue::has(): own props ∪ the dict builtins. This arm
      // deliberately stays on the hand-written shared.h set rather than
      // canon_object_sigs(): the interp's own TAG_OBJECT reject site reads
      // is_object_builtin_method_name — not the builtins table — so lockstep
      // with it is what keeps the lanes symmetric. Unified in B7-f.
      auto has = [&](JitKeyName k) {
        return _find_property(obj, k) != nullptr ||
               culebra::is_object_builtin_method_name(k);
      };
      // A sequence — an iterator, or a Range — dispatches the iterator table.
      would_dispatch =
          culebra::is_object_builtin_method_name(name) ||
          ((_jit_is_range_shaped(obj) ||
            (has("next") && (has("has_next") || has("iter")))) &&
           culebra::canon_iterator_sigs().contains(name));
      break;
    }
    default:
      return;  // scalar receivers dispatch no builtin table
  }
  if (would_dispatch) {
    throw culebra::CulebraError(
        "TypeError",
        culebra::format("built-in method '{}' cannot be used as a value "
                        "(call it, or wrap it in a lambda)",
                        name),
        line, col);
  }
}

// Direct ns-method call entry used by compile_ns_call's typed-positional fast
// path (Http + the nested Encoding codecs). The method is identified by
// ns/method/sub *names* (not a baked NsMethod* — that would be invalid under
// AOT, where the table lives at a different address) and resolved here. Routes
// through the same resolver/dispatch the closure trampoline uses, so
// kwargs/splats/defaults/arity all behave identically — only the
// typed-positional type errors have already been emitted at the argument
// position by the caller. Consumes the positional/kwarg/splat values.
CULEBRA_RT_KEEP CULEBRA_RT_INLINE JitValue culebra_runtime_ns_method_call_kw(
    const char* ns, const char* method, const char* sub,
    int64_t n_pos, JitValue* positional,
    int64_t n_kw, const char* const* kw_keys, JitValue* kw_vals,
    int64_t n_splat, JitValue* splat_objs, int64_t line, int64_t col) {
  const NsMethod* m = _lookup_ns_method(ns, method, sub);
  JitValue out;
  if (_jit_ns_kwarg_resolve_core(m, n_pos, positional, n_kw, kw_keys, kw_vals,
                                 n_splat, splat_objs, line, col, &out)) {
    return out;
  }
  // Param-less method (no NsParamMeta, e.g. the Encoding codecs): the resolver
  // bailed without consuming. The caller passes no kwargs/splats for these, so
  // dispatch the positionals directly (dispatch consumes them). The typed arg0
  // was already checked inline at its position by the caller, so the dispatch's
  // arg0 check is inert here; pass the call site for it. This entry is a
  // direct-call peephole (never a UFCS site), so the boundary is the call
  // site too.
  return _jit_ns_method_dispatch(m, n_pos, positional, line, col, line, col,
                                 line, col);
}
}  // extern "C"

#ifdef CULEBRA_JIT_ENABLED
inline void JitExtension::declare_runtime(JIT& jit) {
  auto ptrTy = llvm::PointerType::get(jit.ctx_, 0);

  jit.module_->getOrInsertFunction(rt::print, jit.builder_.getVoidTy(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::println, jit.builder_.getVoidTy(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::to_long,
                               jit.builder_.getInt64Ty(), ptrTy,
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::to_long_any, jit.valueType_,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  // `hash(v)` builtin: (tag, data, line, col) -> int64. The Object
  // path inside the runtime invokes a user `hash()` method; primitives
  // share the hash the Object and Set keys are stored with.
  jit.module_->getOrInsertFunction(rt::hash_any, jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::to_float_any, jit.valueType_,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::ns_call, jit.valueType_,
                               jit.builder_.getInt32Ty(), ptrTy,
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::type_of, ptrTy,
                               jit.builder_.getInt8Ty());
  jit.module_->getOrInsertFunction(rt::input, ptrTy);
  jit.module_->getOrInsertFunction(rt::read_file, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::write_file,
                               jit.builder_.getVoidTy(), ptrTy,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::math_pow,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::math_wrap,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  // Float-domain Math: (tag, data, line, col) -> JitValue. Register
  // the full family in one pass since they share the same signature.
  for (auto name : {rt::math_log, rt::math_log2, rt::math_exp, rt::math_sqrt,
                    rt::math_sin, rt::math_cos, rt::math_tan,
                    rt::math_asin, rt::math_acos, rt::math_atan,
                    rt::math_floor, rt::math_ceil, rt::math_round,
                    rt::math_f32, rt::math_abs}) {
    jit.module_->getOrInsertFunction(name, jit.valueType_,
                                 jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty());
  }
  // atan2(y, x): two (tag, data) pairs + line + col -> JitValue.
  jit.module_->getOrInsertFunction(rt::math_atan2, jit.valueType_,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  // clamp(x, lo, hi): three (tag, data) pairs + line + col -> JitValue.
  jit.module_->getOrInsertFunction(rt::math_clamp, jit.valueType_,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  // Variadic min/max: (args_ptr, n, line, col) -> JitValue.
  for (auto name : {rt::math_min, rt::math_max}) {
    jit.module_->getOrInsertFunction(name, jit.valueType_, ptrTy,
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty());
  }
  jit.module_->getOrInsertFunction(rt::sys_exit, jit.builder_.getVoidTy(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::sys_env, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::sys_argv, ptrTy);
  jit.module_->getOrInsertFunction(rt::sys_time, jit.builder_.getDoubleTy());
  jit.module_->getOrInsertFunction(rt::sys_getcwd, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::sys_chdir, jit.builder_.getVoidTy(),
                               ptrTy, jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::sys_data_dir, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::sys_set_env, jit.builder_.getVoidTy(),
                               ptrTy, ptrTy, jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  // Random
  jit.module_->getOrInsertFunction(rt::random_seed, jit.builder_.getVoidTy(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::random_int, jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::random_uniform, jit.valueType_,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::random_gauss, jit.valueType_,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::random_shuffle, jit.builder_.getVoidTy(),
                               ptrTy);
  jit.module_->getOrInsertFunction(rt::random_weighted_choice, jit.valueType_,
                               ptrTy, ptrTy, jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::io_exists, jit.builder_.getInt64Ty(), ptrTy);
  // FS: (path) -> string for path manipulators, (path) -> i64 for queries,
  // (path, line, col) -> i64/void/ptr for ops that throw on error.
  jit.module_->getOrInsertFunction(rt::fs_join, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  for (auto name : {rt::fs_basename, rt::fs_dirname, rt::fs_extension,
                    rt::fs_stem}) {
    jit.module_->getOrInsertFunction(name, ptrTy, ptrTy);
  }
  for (auto name : {rt::fs_is_file, rt::fs_is_dir}) {
    jit.module_->getOrInsertFunction(name, jit.builder_.getInt64Ty(), ptrTy);
  }
  jit.module_->getOrInsertFunction(rt::fs_size,
                               jit.builder_.getInt64Ty(), ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::fs_list_dir, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  for (auto name : {rt::fs_mkdir, rt::fs_remove, rt::fs_remove_all}) {
    jit.module_->getOrInsertFunction(name, jit.builder_.getVoidTy(), ptrTy,
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty());
  }
  // FS extensions. (ptr)->i64 / (ptr)->ptr query+pure helpers.
  for (auto name : {rt::fs_is_abs, rt::fs_is_symlink}) {
    jit.module_->getOrInsertFunction(name, jit.builder_.getInt64Ty(), ptrTy);
  }
  jit.module_->getOrInsertFunction(rt::fs_normpath, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::fs_glob, ptrTy, ptrTy);
  // (path, line, col) -> ptr (string or Object* or Array*), throws on error.
  for (auto name : {rt::fs_abspath, rt::fs_realpath, rt::fs_readlink,
                    rt::fs_stat, rt::fs_walk}) {
    jit.module_->getOrInsertFunction(name, ptrTy, ptrTy,
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty());
  }
  // (src, dst, line, col) -> void.
  for (auto name : {rt::fs_rename, rt::fs_symlink}) {
    jit.module_->getOrInsertFunction(name, jit.builder_.getVoidTy(), ptrTy,
                                 ptrTy, jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty());
  }
  // FS.copy(src, dst, recursive, line, col) -> void.
  jit.module_->getOrInsertFunction(rt::fs_copy, jit.builder_.getVoidTy(),
                               ptrTy, ptrTy, jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  // _Time (Long-nanos primitives + Float monotonic / sleep).
  {
  auto i64 = jit.builder_.getInt64Ty();
  jit.module_->getOrInsertFunction(rt::time_monotonic, jit.builder_.getDoubleTy());
  jit.module_->getOrInsertFunction(rt::time_sleep, jit.builder_.getVoidTy(),
                                   jit.builder_.getDoubleTy());
  jit.module_->getOrInsertFunction(rt::time_now_nanos, i64);
  jit.module_->getOrInsertFunction(rt::time_from_iso_nanos, i64,
                                   ptrTy, i64, i64);
  jit.module_->getOrInsertFunction(rt::time_parse_nanos, i64,
                                   ptrTy, ptrTy, i64, i64);
  jit.module_->getOrInsertFunction(rt::time_iso_nanos, ptrTy, i64, i64);
  jit.module_->getOrInsertFunction(rt::time_format_nanos, ptrTy,
                                   i64, ptrTy, i64);
  jit.module_->getOrInsertFunction(rt::time_weekday_nanos, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::time_parts_nanos, ptrTy, i64, i64);
  jit.module_->getOrInsertFunction(rt::time_from_parts_nanos, i64,
                                   ptrTy, i64);
  jit.module_->getOrInsertFunction(rt::time_add_nanos, i64,
                                   i64, i64, i64, i64, i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::time_start_of_nanos, i64,
                                   i64, ptrTy, i64, i64, i64);
  // _Term (terminal-control primitives).
  jit.module_->getOrInsertFunction(rt::term_cols, i64);
  jit.module_->getOrInsertFunction(rt::term_rows, i64);
  jit.module_->getOrInsertFunction(rt::term_raw_on, jit.builder_.getVoidTy());
  jit.module_->getOrInsertFunction(rt::term_raw_off, jit.builder_.getVoidTy());
  jit.module_->getOrInsertFunction(rt::term_flush, jit.builder_.getVoidTy());
  jit.module_->getOrInsertFunction(rt::term_resized, jit.builder_.getInt1Ty());
  jit.module_->getOrInsertFunction(rt::term_width, i64, ptrTy);
  jit.module_->getOrInsertFunction(rt::term_color_level, i64);
  jit.module_->getOrInsertFunction(rt::term_read_key, ptrTy,
                                   jit.builder_.getDoubleTy());
  jit.module_->getOrInsertFunction(rt::term_attach_tty, jit.builder_.getInt1Ty());
  // _Canvas (immediate-mode 2D framebuffer primitives).
  auto vt = jit.builder_.getVoidTy();
  jit.module_->getOrInsertFunction(rt::canvas_coord, i64,
                                   jit.builder_.getDoubleTy());
  jit.module_->getOrInsertFunction(rt::canvas_init, vt, i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_clear, vt, i64);
  jit.module_->getOrInsertFunction(rt::canvas_set_pixel, vt, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_get_pixel, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_rect, vt, i64, i64, i64, i64, i64,
                                   i64);
  jit.module_->getOrInsertFunction(rt::canvas_line, vt, i64, i64, i64, i64,
                                   i64);
  jit.module_->getOrInsertFunction(rt::canvas_ellipse, vt, i64, i64, i64, i64,
                                   i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_triangle, vt, i64, i64, i64, i64,
                                   i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_polygon, vt, ptrTy, i64, i64,
                                   i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_font_load, i64, ptrTy);
  jit.module_->getOrInsertFunction(rt::canvas_glyph, vt, i64, i64, i64, i64,
                                   i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_load, i64, ptrTy, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_from_png, i64,
                                   jit.builder_.getInt8Ty(), i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_to_png, ptrTy, i64, i64,
                                   i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_width, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_height, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_blank, i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_sprite_free, vt, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_ttf_load, i64,
                                   jit.builder_.getInt8Ty(), i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_ttf_free, vt, i64);
  jit.module_->getOrInsertFunction(rt::canvas_ttf_glyph, i64, i64, i64, i64,
                                   i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_ttf_glyph_screen, i64, i64, i64,
                                   i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_screen_width, i64);
  jit.module_->getOrInsertFunction(rt::canvas_screen_height, i64);
  jit.module_->getOrInsertFunction(rt::canvas_get_screen_pixel, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_screen_scale,
                                   jit.builder_.getDoubleTy());
  jit.module_->getOrInsertFunction(rt::canvas_ttf_advance, i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_ttf_ascent, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_target, i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_blit, vt, i64, i64, i64, i64, i64,
                                   i64, i64, i64, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_blit_scaled, vt, i64, i64, i64,
                                   i64, i64, i64, i64, i64, i64, i64, i64, i64,
                                   i64);
  jit.module_->getOrInsertFunction(rt::canvas_present, vt, i64, i64);
  jit.module_->getOrInsertFunction(rt::canvas_buttons, i64);
  jit.module_->getOrInsertFunction(rt::canvas_mouse_x, i64);
  jit.module_->getOrInsertFunction(rt::canvas_mouse_y, i64);
  jit.module_->getOrInsertFunction(rt::canvas_mouse_buttons, i64);
  jit.module_->getOrInsertFunction(rt::canvas_key, jit.builder_.getInt1Ty(),
                                   jit.builder_.getInt8Ty(), i64);
  jit.module_->getOrInsertFunction(rt::canvas_title, jit.builder_.getVoidTy(),
                                   jit.builder_.getInt8Ty(), i64);
  jit.module_->getOrInsertFunction(rt::canvas_key_pop, ptrTy);
  jit.module_->getOrInsertFunction(rt::canvas_char_pop, ptrTy);
  jit.module_->getOrInsertFunction(rt::canvas_closing, jit.builder_.getInt1Ty());
  jit.module_->getOrInsertFunction(rt::canvas_windowed,
                                   jit.builder_.getInt1Ty());
  jit.module_->getOrInsertFunction(rt::canvas_width, i64);
  jit.module_->getOrInsertFunction(rt::canvas_height, i64);
  }

  // Tensor: zeros/ones/randn use the variadic (args_ptr, n, line, col)
  // -> ptr signature; from takes a single Array (ptr, line, col); concat
  // takes an Array plus the (already-defaulted) axis (ptr, axis, line, col);
  // shape is just (Tensor*) -> Array*.
  for (auto name : {rt::tensor_zeros, rt::tensor_ones, rt::tensor_randn}) {
    jit.module_->getOrInsertFunction(name, ptrTy, ptrTy,
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty(),
                                 jit.builder_.getInt64Ty());
  }
  jit.module_->getOrInsertFunction(rt::tensor_from, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_concat, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_shape, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_eval_one,
                               jit.builder_.getVoidTy(), ptrTy);
  // tensor_binop is declared in jit.h's declare_runtime_functions() instead
  // of here: the built-in Eq trait's `neq` default calls it too, and that
  // trait is compiled into a program that calls `neq` whether or not this
  // extension installs.
  jit.module_->getOrInsertFunction(rt::tensor_transpose, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_permute, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_narrow, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_clamp, ptrTy, ptrTy,
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_rope, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt8Ty(), jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_causal_attention, ptrTy, ptrTy,
                               ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_layer_norm, ptrTy, ptrTy, ptrTy,
                               ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_clone, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_slice, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_reshape, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_unfold, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_pad, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_fold, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_reduce_axis, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt64Ty(),
                               jit.builder_.getInt1Ty());
  jit.module_->getOrInsertFunction(rt::tensor_reduce_all, jit.valueType_,
                               ptrTy, jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_to_array, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_item, jit.valueType_, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_no_grad, jit.valueType_, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_dot, ptrTy, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_index_select, ptrTy, ptrTy,
                                   ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_softmax_cross_entropy, ptrTy,
                                   ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_from_csv, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_unary, ptrTy, ptrTy,
                               jit.builder_.getInt64Ty());
  jit.module_->getOrInsertFunction(rt::tensor_linear_sigmoid, ptrTy,
                               ptrTy, ptrTy, ptrTy);
  // Autograd: all take a JitTensor* and return a JitTensor*.
  jit.module_->getOrInsertFunction(rt::tensor_requires_grad, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_grad, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_backward, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_zero_grad, ptrTy, ptrTy);
  jit.module_->getOrInsertFunction(rt::tensor_detach, ptrTy, ptrTy);


  // JSON: stringify takes (tag, data, indent, sort_keys, lines) ->
  // String; parse takes (bytes, length, number_mode_cstr, lines, jsonc) ->
  // Value.
  jit.module_->getOrInsertFunction(rt::json_stringify, ptrTy,
                                jit.builder_.getInt8Ty(),
                                jit.builder_.getInt64Ty(),
                                jit.builder_.getInt64Ty(),
                                jit.builder_.getInt8Ty(),
                                jit.builder_.getInt8Ty());
  jit.module_->getOrInsertFunction(rt::json_parse, jit.valueType_, ptrTy,
                                jit.builder_.getInt64Ty(), ptrTy,
                                jit.builder_.getInt8Ty(),
                                jit.builder_.getInt8Ty());
}
#endif  // CULEBRA_JIT_ENABLED

// The namespaces and bare native globals the compiled lanes resolve without
// a binding. Named so the undefined-variable lint (main.cc) can materialize
// the same universe is_builtin_var answers for.
inline const std::unordered_set<std::string_view>& builtin_var_names() {
  static const std::unordered_set<std::string_view> names = {
      "inspect", "print",   "println",   "repeat",
      "to_long", "to_float",  "to_string", "type_of", "hash", "__eff_copy",
      "__eff_recapture",
      "Range",   "class_of",  "same",      "desc",
      "__eff_abort", "__eff_catch_abort", "__for_iter",
      "__raise", "__raise_at",
      "Math",    "IO",        "FS",        "File",     "_Time",
      "Random",  "Sys",       "JSON",      "Tensor",   "GC",
      "_Regex",  "_PEG",      "_FST",      "Search",    "Proc",     "Net",
      "Isolate",
      "Channel",
      "Parallel",
      "Signal",  "Encoding", "Compress",  "SharedBuffer", "Shared",
      "Hash",    "CSV",       "TOML",      "XML",       "Env",        "UUID",
      "String",  "Set",       "Page",
      "_Term",   "_Canvas",   "_Audio",    "_Dir",
#if defined(CULEBRA_SQLITE_ENABLED)
      "SQLite",
#endif
#if defined(CULEBRA_LLAMA_ENABLED)
      "Llama",
#endif
      // Lazy source modules (preamble builders, resolved via namespace_get +
      // the lazy-ns builder registry). Listed here so closures capture-skip
      // them and bare references compile to namespace_get — mirroring the
      // interp's builtin_names skip. See _jit_namespace_get_or_build.
      "Time",    "Args",      "Regex",     "PEG",       "FST",      "Term",
      "Log",
      "Path",    "Canvas",    "Audio",     "Kauai",     "Synth",     "MIDI",      "__Eff",     "Vector2",   "Vector3",
      "Deque",
      "PriorityQueue", "StateMachine", "Dir",
      // The bare function globals from those same source modules (assert_*,
      // `replace`) are listed by lazy_fn_group_of below, not here.
#if defined(CULEBRA_HTTP_ENABLED)
      "Http",    "LLM",
#endif
#if defined(CULEBRA_ENABLE_WEBVIEW)
      "Desktop",
#endif
  };
  return names;
}

inline bool JitExtension::is_builtin_var(const std::string& name) {
  if (builtin_var_names().contains(name)) return true;
  if (!culebra::lazy_fn_group_of(name).empty()) return true;
  // wrap.h-declared namespaces (e.g. __Foreign) — registry-driven.
  for (const auto& m : _wrapped_ns_methods()) {
    if (name == m.ns) return true;
  }
  return false;
}

// Every bare name the engines resolve without a binding, materialized as a
// set for the load-stage undefined-variable lint (lint.h's
// builtin_names_hook; main.cc installs it). Built here, from the same tables
// is_builtin_var and the compilers' is_stdlib_global read, so the lint and
// the engines cannot disagree about what a bare name means: a clause added
// to either predicate is a table this composition already walks.
inline const std::set<std::string, std::less<>>& builtin_global_names() {
  static const std::set<std::string, std::less<>> names = [] {
    std::set<std::string, std::less<>> s;
    for (auto n : builtin_var_names()) s.emplace(n);
    for (const auto* m : kBuiltinFns) s.emplace(m->name);
    for (const auto& g : lazy_fn_groups())
      for (auto m : g.members) s.emplace(m);
    // wrapped_class_names, not _wrapped_ns_methods: a rowless wrapped class
    // still binds its (empty) class object, so its ns is a resolvable name.
    for (const auto& m : wrapped_class_names()) s.emplace(m.ns);
    return s;
  }();
  return names;
}

}  // namespace culebra
