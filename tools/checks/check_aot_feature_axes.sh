#!/usr/bin/env bash
# AOT feature-axis gate. Two different mechanisms keep an unused feature's
# code out of a binary, and this script verifies both. What decides which
# one applies is whether the feature has a compile-time side effect the link
# cannot undo — a global constructor pins its whole translation unit, so
# only a separate archive keeps it out; plain code does not, so the
# namespace group is enough.
#
#   - Regex is a weak/strong archive axis (regex.h / kFeatureAxes): the base
#     archive's choke is a throwing stub, force-loading the real body only
#     when the AST names Regex. Losing this axis is silent either way (no
#     link error, no ldd hit) — regexlib.h's __builtin_cpu_supports() call
#     makes GCC emit a start-up CPUID constructor for whatever translation
#     unit compiles it, and that constructor is NOT function-level dead code
#     (see the comment in include/stdlib/regex.h), so if regexlib.h ever gets
#     included from a translation unit that is unconditionally linked (not
#     this axis's own archive), an unrelated hello-world binary picks up the
#     constructor even though nothing calls it.
#   - __Foreign is an axis for the same reason one step removed: the fixture
#     registers itself with a static `wrap<T>` initializer, which .init_array
#     pins, dragging the wrap metadata and template instantiations behind it
#     (~64 KB) into every binary if it lives in the core archive.
#   - libstdc++'s formatter is neither: it is kept out by nothing being able
#     to name it. Its argument visitor names the integer, float and string
#     formatters from one function, so one reachable std::format call links
#     all of it — 15% of a hello — and a header the runtime archive compiles
#     therefore formats messages with culebra::format (include/base/format.h).
#     Losing that is silent too: the build links, the binary grows. Every
#     probe below is checked for it, since the leak follows whatever the
#     program touches (a @packable class, Proc, a wrapped class), and the
#     `spec` probe is the control that proves the check still bites.
#   - Proc, the Canvas PNG/TTF decoders, and PEG are NOT an axis: they compile
#     as plain `inline` code, reached only through their `_ns_*` adapters. Once
#     a namespace's dispatch group (stdlib_rt.h ns_groups()) is unreferenced,
#     `--gc-sections` drops the group, its adapters, and everything only they
#     reached — the same mechanism §4 of docs/deployment.md describes for
#     Math/IO. This script checks that these choke functions are present when
#     the namespace is used and gone (not merely stubbed) when it is not.
#     For PEG that holds for every peglib symbol, which only GCC's SLP
#     constant pool used to keep (one .data.rel.ro.local pool per
#     translation unit, unsplit by -fdata-sections, kept whole by any one
#     reachable reference): the core archive compiles without SLP
#     (CMakeLists.txt), and `none` carrying no `peg::` symbol is what keeps
#     it so.
#
# The choke names below are this script's own copy of what the source
# actually reaches; renaming one means updating it.
#
# Usage: tools/checks/check_aot_feature_axes.sh <build dir>
set -euo pipefail
cd "$(dirname "$0")/../.."

BUILD_DIR="${1:-build}"
bin="$BUILD_DIR/culebra"
[[ -x "$bin" ]] || { echo "check_aot_feature_axes: no $bin" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/culebra-axes.XXXXXX")
trap 'rm -rf "$work"' EXIT

fail=0
checks=0  # counted by every expect_*, and reported on the closing line
build() {  # build <name> <source> [extra build flags...]: binary + nm listing
  # (--keep-symbols: the default post-link strip would leave nm nothing to
  # read; which bodies got linked is the question here, not the symbol table)
  printf '%s\n' "$2" > "$work/$1.cul"
  # `+`: bash 3.2 (macOS /bin/bash) calls an empty array unbound under set -u
  local extra=("${@:3}")
  if ! "$bin" build --keep-symbols ${extra[@]+"${extra[@]}"} "$work/$1.cul" -o "$work/$1" > "$work/$1.err" 2>&1; then
    echo "check_aot_feature_axes FAIL: $1 did not build:" >&2
    cat "$work/$1.err" >&2
    exit 1
  fi
  nm -C --defined-only "$work/$1" > "$work/$1.nm"
  # Mach-O only: `-m` is the one nm mode that reports the weak-external bit
  # (see sym_class) -- GNU nm doesn't take this flag, so it's skipped there.
  # An `if`, not `[[ ]] &&`: as the last statement of the function, a false
  # test would be build()'s return status, and `set -e` would end the run
  # right here -- silently, and only off Mach-O.
  if [[ "$(uname)" == "Darwin" ]]; then
    nm -m "$work/$1" > "$work/$1.nm-m"
  fi
}
# nm class letter of the defined symbol whose demangled name starts with `$2`
# (int64_t demangles as `long` on LP64 and `long long` on Mach-O, so the
# patterns stop before the argument list).
sym_class() {
  local match addr class
  match=$(awk -v n="$2" '$3 ~ n { print; exit }' "$work/$1.nm")
  [[ -z "$match" ]] && return
  addr=$(awk '{print $1}' <<<"$match")
  class=$(awk '{print toupper($2)}' <<<"$match")
  # GNU/ELF nm folds the weak-external bit into the class letter itself
  # ('W'), but Mach-O's default nm reports every __TEXT symbol 'T' whether
  # or not it carries that bit -- a weak Culebra choke (segmenter_open, say)
  # reads as strong on macOS even though the link is correctly weak. Cross-
  # check the same address in the `-m` dump, which does show the bit, rather
  # than trusting the class letter alone on this platform.
  if [[ "$class" == "T" && -f "$work/$1.nm-m" ]] &&
     grep -q "^${addr} .*weak external" "$work/$1.nm-m"; then
    class="W"
  fi
  echo "$class"
}
# Checks the nm class of the ONE symbol whose demangled name starts with
# <symbol-start ERE> (sym_class's field-3 anchor) against <allowed-class ERE>
# -- "T" for strong-linked, "W|" for weak-or-absent, ".+" for defined
# (any class), "" for absent. This is the anchored idiom for "does this one
# fully-qualified symbol exist, and in what form" -- use it for any new choke
# shaped that way. It is NOT a substitute for expect_absent/expect_present
# below, which stay in whole-line grep -E form on purpose for the checks
# further down that are deliberately broad (an alternation of several
# patterns, or "no symbol anywhere under this namespace prefix" rather than
# one exact function) -- anchoring those would narrow what they catch.
expect_class() {  # expect_class <binary> <symbol-start ERE> <allowed-class ERE> <expected-desc> <why>
  checks=$((checks + 1))
  local got
  got=$(sym_class "$1" "$2")
  if ! [[ "$got" =~ ^($3)$ ]]; then
    echo "check_aot_feature_axes FAIL: $1: $2 is '$got', $4 ($5)" >&2
    fail=1
  fi
}
# Whole-line grep -E, unanchored: matches a choke's demangled name wherever it
# appears as a substring, including nested inside an unrelated symbol (a
# lambda's mangled enclosing-scope name, say) -- fine for the deliberately
# broad checks below (fmt_machinery's alternation, a bare namespace prefix
# like ' reg::'), wrong for "does this one function exist" (use expect_class).
expect_absent() {  # expect_absent <binary> <ERE> <why>
  checks=$((checks + 1))
  local hits
  hits=$(grep -m 3 -E "$2" "$work/$1.nm" || true)
  if [[ -n "$hits" ]]; then
    echo "check_aot_feature_axes FAIL: $1 carries the engine it never names ($3):" >&2
    printf '%s\n' "$hits" | sed 's/^/  /' >&2
    fail=1
  fi
}
expect_present() {  # expect_present <binary> <ERE> <why>
  checks=$((checks + 1))
  if ! grep -qE "$2" "$work/$1.nm"; then
    echo "check_aot_feature_axes FAIL: $1 lacks $2 ($3)" >&2
    fail=1
  fi
}
expect_output() {  # expect_output <binary> <expected stdout>
  checks=$((checks + 1))
  local got
  got=$("$work/$1")
  if [[ "$got" != "$2" ]]; then
    echo "check_aot_feature_axes FAIL: $1 printed '$got', expected '$2'" >&2
    fail=1
  fi
}

expect_report() {  # expect_report <binary> <expected stdout+stderr> <why>
  checks=$((checks + 1))
  local got
  got=$("$work/$1" 2>&1 || true)
  if [[ "$got" != "$2" ]]; then
    echo "check_aot_feature_axes FAIL: $1 reports ($3):" >&2
    diff <(echo "$2") <(echo "$got") >&2 || true
    fail=1
  fi
}
# What a probe's sections hold (text + data), which leaves the symbol table
# out. Not the file's length: that moves a page at a time.
held_bytes() {  # held_bytes <binary>
  size "$work/$1" | awk 'NR == 2 { print $1 + $2 }'
}
expect_size() {  # expect_size <what> <bytes> <ceiling>
  checks=$((checks + 1))
  echo "aot-feature-axes: $1 is $2 bytes (ceiling $3)"
  if (( $2 > $3 )); then
    echo "check_aot_feature_axes FAIL: $1 is $2 bytes, over the ceiling $3" >&2
    fail=1
  fi
}

# The standard library's formatter, by its entry points: the visitor and
# vformat rather than `__format` alone, since <charconv> — which
# culebra::format uses too — shares that namespace on some libraries.
#
# Both libraries are named, because the alternation has to match wherever the
# gate runs and neither library's names appear under the other. The libstdc++
# half alone made every expect_absent below vacuously true on macOS, and the
# `spec` control is what reported it: libc++ puts its formatters in a
# `__formatter` namespace under the `__1` inline namespace, so not one of the
# three libstdc++ alternatives can match there. libc++'s own `vformat` is not
# a third alternative — it inlines away under -O3 + LTO, so only the two
# per-type formatters are reliable.
fmt_machinery='std::__format::__do_vformat_to|std::vformat|__format::__formatter_(fp|int)|__formatter::__format_(integer|floating_point)'

# Regex: the weak/strong choke (kFeatureAxes still force-loads this one).
regex_choke='^culebra::regex::compile[(]'
# Search: the same shape over cpp-searchlib. Losing this axis is silent too —
# the binary still runs, it just carries the whole engine (postings, the
# succinct structures, the FST term dictionary and a PEG query grammar).
search_choke='^culebra::search::index_new[(]'
# The loader returns a std::function over std::string, so libstdc++ tags
# it [abi:cxx11]; libc++ does not. Bracket expressions, because awk -v
# unescapes the pattern before it is a regex.
segmenter_choke='^culebra::search::segmenter_open([[]abi:cxx11[]])?[(]'
# PEG / Proc / Canvas assets: no weak stub — plain inline code reached only
# through the namespace's dispatch group, so these are either linked (as
# ordinary — usually weak/COMDAT — symbols) or gone entirely. The first three
# are each one fully-qualified function, checked with expect_class (sym_class's
# field-3-start anchor): a whole-line grep -E would also match a nested
# lambda's mangled enclosing-scope name containing the same text as a
# substring (see the PEG note above, which is where this was first caught) --
# any future choke of this exact shape (one function, `name[(]`) should use
# expect_class too, not expect_absent/expect_present.
peg_choke='^culebra::pegparser::load[(]'
proc_choke='^culebra::proc::run_command[(]'
png_choke='^culebra::image::decode_png[(]'
ttf_choke='^culebra::_canvas_detail::ttf_load[(]'
# One name for both sides: `shared` has to find it for `none` lacking it to
# mean anything.
shared_reader='culebra::_jit_shared_val_find_impl[(]'
# The __Foreign fixture is its own archive: a `wrap<T>` registrar its TU pins
# through static init, so it can't ride namespace-group dead-stripping either.
# The class metadata wrap<T> instantiates is the tell — the registrar variable
# itself is the archive TU's, with a name this has no business knowing. Unlike
# the three above, this isn't one top-level function under a stable qualified
# name: it's a template instantiation reached under `culebra::wrap_detail::`
# through several related symbols (a static member, its guard variable,
# emplace_back thunks, …), so it stays on the broader expect_absent/present.
foreign_choke='jit_class_info<culebra::foreign_fixture::Counter>::methods'

# CodeGen.Module is wrap<T>'d the same way, for the same reason: its
# registrar is a static initializer (src/runtime/culebra_rt_codegen.cc), not
# namespace-group-strippable, so it gets its own force-load axis.
codegen_choke='jit_class_info<culebra::codegen::Module>::methods'

# Tensor's elementwise kernels. The backend choke (tensor_eval_node) gates
# BLAS/Metal, but cpp-tensorlib's map_binary instantiations are pure C++ and
# so were never behind it -- and the generic arithmetic helper reaches them
# whenever either operand could be a Tensor, which is every binary. They are
# choked at culebra::tensor_binop / tensor_inplace_binop (tensor.h) instead.
# Checked by the kernels rather than by the choke's nm class: ld64 reports the
# core archive's weak definition as 'T' once it is the only one linked, so the
# class letter cannot tell the stub from the real body. Losing this axis is
# silent -- the binary still runs, it just carries ~115 KB it never enters.
tensor_kernels='tl::detail::map_binary'

# tl::array::clone()'s device arm. lowering.h maps the method names `clone` /
# `backward` / `detach` to the tensor runtime helpers, so a user class with a
# method so named used to drag this into a binary that never evaluates a
# tensor, and the macOS link failed on _MTLCreateSystemDefaultDevice. It is
# behind a runtime hook now (tensorlib install_runtime_hooks), so it links
# where the tensor archive does and nowhere else. `[(]` anchors this to the
# function: the hook POINTER is a data symbol every clone path reads, null or
# not, so it survives anywhere clone() does -- the arm behind it is the thing
# that must not.
tensor_device_clone='tl::detail::device_clone_[(]'

# OpenSSL, by two symbols that cannot both survive an accident: an entry point
# the TLS client calls and the largest table it drags along (512 KB of SM2
# curve, for an algorithm no HTTPS client on the public web negotiates — it is
# live because OpenSSL 3's default provider names every MAC, which reaches
# every PKEY method, which reaches every curve). Http has two archives rather
# than one, and `--no-tls` force-loads the httplib built without TLS: that is
# 5.07 MB against 1.22 MB, so losing the axis is a 4x regression that nothing
# else would report.
openssl_syms='SSL_CTX_new|ecp_sm2p256_precomputed'

# Audio: a weak/strong axis like Regex, whose strong archive carries raylib's
# audio module built on its own (raudio + miniaudio, without raylib's core), so
# naming Audio brings the device code and nothing of the window's.
audio_syms=' _?InitAudioDevice$| _?ma_device_init$'
window_syms=' _?InitWindow$| _?SDL_Init$'

# 1. Names none of them: Regex stubbed, Proc/Canvas/PEG engines entirely absent.
build none 'IO.print("none")'
expect_class none "$regex_choke" "W?" "expected 'W' or absent" "no Regex use"
expect_class none "$search_choke" "W?" "expected 'W' or absent" "no Search use"
expect_class none "$peg_choke" "" "expected absent" "no PEG use"
expect_class none "$proc_choke" "" "expected absent" "no Proc use"
expect_class none "$png_choke" "" "expected absent" "no Canvas use"
expect_class none "$ttf_choke" "" "expected absent" "no Canvas use"
expect_absent none "$foreign_choke" "no __Foreign use"
expect_absent none "$codegen_choke" "no CodeGen use"
expect_absent none ' reg::' "regexlib"
expect_absent none 'searchlib::InMemoryInvertedIndexBase' "cpp-searchlib"
expect_absent none 'segmentlib::' "cpp-segmentlib"
expect_absent none 'peg::' "peglib (see the PEG note above)"
expect_absent none 'culebra::proc::_detail::' "the fork/exec layer"
expect_absent none 'culebra::_canvas_detail::ttf_rasterize' "stb_truetype"
expect_absent none 'culebra::foreign_fixture::' "the fixture's own C++ class"
# The isolate transfer graph (serialize / SharedVal readers / channel
# endpoints) is reached only through the hooks _jit_make_shared_val_view
# installs (rt_runtime.inc.h), never by symbol from the generic property paths.
expect_absent none 'culebra::jit_serialize[(]' "the isolate transfer graph"
expect_absent none "$shared_reader" "the SharedVal reader"
expect_absent none 'culebra::join_started_isolates' "the isolate teardown join"
expect_absent none "$fmt_machinery" "libstdc++'s formatter, a program that formats nothing"
expect_absent none "$tensor_kernels" "cpp-tensorlib's elementwise kernels"
expect_absent none "$tensor_device_clone" "clone()'s device arm"
expect_absent none "$openssl_syms" "OpenSSL"
expect_absent none "$audio_syms" "raylib's audio module"
expect_absent none ' _?culebra_preamble___DirTrait$' "the Dir trait's defaults, which no value of it can reach"
expect_output none "none"
# ...and its size, which every binary carries: growth past the ceiling is a
# decision made here, not drift. Linux x86-64 only, the CI lane the ceiling was
# measured on.
if [[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]]; then
  none_size=$(held_bytes none)
  expect_size none "$none_size" 502890
fi
# The table an error's trace is read from (rt/runtime.inc.h, TraceTable) and
# its reader link only under --error-trace, whose report is then `culebra`'s
# own but for the line of code: a binary carries no source. Without it an error
# is its message and position, and its `e.trace` is nil.
trace_syms='culebra_runtime_register_trace_table|TraceTableCode'
# Enough code for the table's size to show: 20 functions of a dozen calls.
trace_prog=$(for i in {1..20}; do
  printf 'fn f%d(x) {\n' "$i"
  printf '  let a%d = "{x}".size() + "{x + 1}".size()\n' 1 2 3 4 5 6
  printf '  a1 + a2 + a3 + a4 + a5 + a6 + (x > 2 ? x.none() : f%d(x + 1))\n}\n' \
    $(( i > 1 ? i - 1 : 1 ))
done
printf 'let e = try { f20(0) } catch e { e }\n'
printf 'IO.eprintln(e.trace == nil)\nIO.eprintln("{e.message}")\nthrow e\n')
build untraced "$trace_prog"
build traced "$trace_prog" --error-trace
expect_absent none "$trace_syms" "the trace table's reader, no --error-trace"
expect_absent untraced "$trace_syms" "the trace table's reader, no --error-trace"
expect_present traced 'culebra_runtime_register_trace_table' "--error-trace"
trace_want=$("$bin" --vm "$work/traced.cul" 2>&1 || true)
[[ "$trace_want" == *"  at "*" in f20"* && "$trace_want" == *" | "*"x.none()"* ]] || {
  echo "check_aot_feature_axes FAIL: the trace probe has no trace to compare" >&2
  fail=1
}
trace_want=$(sed -E '/^ +[0-9]* \| /d' <<<"$trace_want")
expect_report traced "$trace_want" "--error-trace: what culebra reports"
expect_report untraced "$(sed -E 's/^false$/true/' <<<"$trace_want" | awk '
  !/^  (at |\[)/ { print; next }
  !seen++ { sub(/ in .*/, ""); sub(/  at .*cul:/, "  at "); print }')" \
  "no --error-trace: the message and position, and e.trace nil"
if grep -qF 'x.none()' "$work/traced"; then
  echo "check_aot_feature_axes FAIL: the binary carries its source" >&2
  fail=1
fi
# What the table costs, for code of a fixed size: written out at every row
# instead of once, its calls take four times this.
if [[ "$(uname -s)" == Linux && "$(uname -m)" == x86_64 ]]; then
  traced_size=$(held_bytes traced)
  untraced_size=$(held_bytes untraced)
  expect_size "the table --error-trace adds" $(( traced_size - untraced_size )) 45000
fi
# The namespace groups (stdlib_rt.h ns_groups()): a namespace's dispatch rows
# and adapters link only when the program names it. No axis, no choke — the
# program object's culebra_aot_ns_groups[] is the one reference that keeps a
# group, so an unnamed one is dead-stripped with everything only it reached.
# `_?`: these are C symbols, and Mach-O spells them with a leading underscore.
expect_present none ' _?culebra_ns_group_IO$' "IO named, its group must be linked"
expect_absent none ' _?culebra_ns_group_Math$' "the Math group"
expect_absent none ' [A-Za-z] culebra::_ns_isolate_spawn[(]' "the Isolate adapter"
expect_absent none ' [A-Za-z] culebra::_ns_http_[a-z_]*[(]' "the Http adapters"
# The bare builtins link the same way, each its own row (builtin_fn_symbol)
# that only the program object's culebra_aot_builtin_fns[] refers to. (The
# scan reads `IO.print`'s member name as a name, so print's row is here.)
expect_absent none ' _?culebra_builtin_fn_(grid|range|assert_eq|eff_recapture_internal|for_iter_internal)$' "bare builtins it never names"
build builtins 'print(type_of(1))'
expect_present builtins ' _?culebra_builtin_fn_print$' "print named, its row must be linked"
expect_present builtins ' _?culebra_builtin_fn_type_of$' "type_of named, its row must be linked"
expect_absent builtins ' _?culebra_builtin_fn_(grid|eff_recapture_internal)$' "builtins it never names"
expect_output builtins "Long"

# 2. Each on its own: the engine is what runs, and no other feature's code
#    came along with it.
build regex 'IO.print(re"(\d+)-(\d+)".find("a 12-34 b").groups[2].value)'
expect_class regex "$regex_choke" "T" "expected 'T'" "Regex named, the strong body must override"
expect_class regex "$proc_choke" "" "expected absent" "Regex only"
expect_class regex "$peg_choke" "" "expected absent" "Regex only"
expect_absent regex "$fmt_machinery" "libstdc++'s formatter, Regex"
expect_output regex "34"

# Search: the strong body has to override, and the printed key is what proves
# the engine actually ran — the core archive's stub throws.
build search 'let idx = Search.Index.new()
idx.add("a", "the quick brown fox")
idx.add("b", "a lazy dog")
IO.print(idx.search("quick")[0].key)'
expect_class search "$search_choke" "T" "expected 'T'" "Search named, the strong body must override"
expect_class search "$regex_choke" "W?" "expected 'W' or absent" "Search only"
# The engine parses queries with peglib, so `peg_choke` is the check that
# reaching peglib does not drag culebra's own PEG namespace in with it.
expect_class search "$peg_choke" "" "expected absent" "Search only"
expect_class search "$proc_choke" "" "expected absent" "Search only"
# The model loader is the Search archive's own weak stub: Search's dispatch
# rows reach it, so without this second axis every Search binary carried
# cpp-segmentlib (~140 KB) whether or not it loaded a model.
expect_class search "$segmenter_choke" "W" "expected 'W'" "Search without segmenter, the stub"
expect_absent search 'segmentlib::' "cpp-segmentlib, no model loaded"
expect_absent search "$fmt_machinery" "libstdc++'s formatter, Search"
expect_output search "a"

# Search.segmenter: naming the method force-loads the loader's archive over
# the Search one, and the printed hit count is what proves the model ran.
build segmenter "let seg = Search.segmenter(\"$PWD/vendor/cpp-searchlib/test/models/ja-ud-gsd.mod\")
let idx = Search.Index.new(analyzer: { splitter: seg })
idx.add(\"a\", \"私は東京タワーに行った\")
IO.print(idx.search(\"東京タワー\").size())"
expect_class segmenter "$search_choke" "T" "expected 'T'" "segmenter named, Search's strong body too"
expect_class segmenter "$segmenter_choke" "T" "expected 'T'" "segmenter named, the strong loader must override"
expect_present segmenter 'segmentlib::' "cpp-segmentlib, a model loaded"
expect_absent segmenter "$fmt_machinery" "libstdc++'s formatter, segmenter"
expect_output segmenter "1"

build peg 'let p = PEG.parser(`N <- < [0-9]+ >`)
p.enable_ast()
IO.print(p.parse("42")[1].token)'
expect_class peg "$peg_choke" ".+" "expected defined" "PEG named"
expect_class peg "$regex_choke" "W?" "expected 'W' or absent" "PEG only"
expect_class peg "$search_choke" "W?" "expected 'W' or absent" "PEG only"
expect_absent peg "$fmt_machinery" "libstdc++'s formatter, PEG"
expect_output peg "42"

build math 'let m = Math
IO.print(m.abs(-3) + Math.floor(1.5))'
expect_present math ' _?culebra_ns_group_Math$' "Math named, its group must be linked"
expect_present math 'culebra::_ns_math_floor[(]' "a Math adapter, reached only through the group"
expect_absent math ' _?culebra_ns_group_FS$' "the FS group"
expect_absent math "$fmt_machinery" "libstdc++'s formatter, Math"
expect_output math "4"

build proc 'IO.print(Proc.run(["echo", "spawned"]).stdout)'
expect_class proc "$proc_choke" ".+" "expected defined" "Proc named"
expect_class proc "$regex_choke" "W?" "expected 'W' or absent" "Proc only"
expect_class proc "$search_choke" "W?" "expected 'W' or absent" "Proc only"
expect_class proc "$peg_choke" "" "expected absent" "Proc only"
expect_absent proc "$fmt_machinery" "libstdc++'s formatter, Proc"
expect_output proc "spawned"

# from_png decodes what to_png encoded (the latter rides the Compress axis).
build canvas 'let s = Canvas.Sprite.blank(3, 2, 0xFF336699)
let back = Canvas.Sprite.from_png(s.to_png())
IO.print(back.width() * 10 + back.height())'
expect_class canvas "$png_choke" ".+" "expected defined" "Canvas named"
expect_class canvas "$ttf_choke" ".+" "expected defined" "Canvas named"
expect_class canvas "$regex_choke" "W?" "expected 'W' or absent" "Canvas only"
expect_class canvas "$search_choke" "W?" "expected 'W' or absent" "Canvas only"
expect_absent canvas "$fmt_machinery" "libstdc++'s formatter, Canvas"
expect_absent canvas "$audio_syms" "raylib's audio module, Canvas with no sound"
expect_output canvas "32"

# Naming Audio force-loads its archive: the device code, and no window or SDL.
# The harness keeps the device closed (CULEBRA_AUDIO=off), so it reports none.
build audio 'Audio.tone(440, 1)
IO.print(Audio.available())'
expect_present audio "$audio_syms" "Audio named"
expect_absent audio "$window_syms" "the window and SDL, for Audio alone"
expect_absent audio "$fmt_machinery" "libstdc++'s formatter, Audio"
expect_output audio "false"

# Kauai plays its songs on the Audio runtime: naming Kauai alone, never Audio,
# force-loads the same archive, as its preamble calls `_Audio` (else the weak
# silent bodies play the song).
build kauai 'let song = Kauai.new(`
band Solo {
  voice Lead  pulse  plays melody  vol 20
}
song Tune {
  tempo 120
  band Solo
  melody in C5..B5
  Theme
}
section Theme {
  C  e4 g c2
}
`)
IO.print(song.length())'
expect_present kauai "$audio_syms" "Kauai named, Audio not"
expect_absent kauai "$window_syms" "the window and SDL, for Kauai alone"
expect_output kauai "2.0"

# Synth builds its sounds as Audio.Graphs: a program that names Synth alone
# gets Audio through Synth's needs (preamble.h), and with it the archive.
build synth 'let {sine, render} = Synth
IO.print(render(sine(440.0) * 0.5, 0.01).size())'
expect_present synth "$audio_syms" "Synth named, Audio not"
expect_absent synth "$window_syms" "the window and SDL, for Synth alone"
expect_output synth "441"

# The wrap fixture: naming __Foreign force-loads its archive, and the
# registrar has to have run for the namespace to resolve at all.
build foreign 'let c = __Foreign.Counter.new(10)
c.add(5)
IO.print(c.value())'
expect_present foreign "$foreign_choke" "__Foreign named"
expect_class foreign "$regex_choke" "W?" "expected 'W' or absent" "__Foreign only"
expect_class foreign "$search_choke" "W?" "expected 'W' or absent" "__Foreign only"
expect_absent foreign "$fmt_machinery" "libstdc++'s formatter, __Foreign"
expect_output foreign "15"

# CodeGen.Module: naming it force-loads its archive the same way.
build codegen 'let m = CodeGen.Module.new()
let a = m.literal(v: 40, line: 1, col: 1)
let b = m.literal(v: 2, line: 1, col: 1)
let sum = m.binary(op: "add", lhs: a, rhs: b, line: 1, col: 1)
let args = m.list_new()
m.list_push(args, sum)
let stmts = m.list_new()
m.list_push(stmts, m.intrinsic(name: "print", args: args, line: 1, col: 1))
m.add_func(name: "main", num_locals: 0, num_captures: 0, num_cells: 0, num_params: 0,
          body: m.block(stmts: stmts, line: 1, col: 1))
m.verify()
m.run()'
expect_present codegen "$codegen_choke" "CodeGen named"
expect_class codegen "$regex_choke" "W?" "expected 'W' or absent" "CodeGen only"
expect_class codegen "$search_choke" "W?" "expected 'W' or absent" "CodeGen only"
expect_class codegen "$peg_choke" "" "expected absent" "CodeGen only"
expect_absent codegen "$fmt_machinery" "libstdc++'s formatter, CodeGen"
expect_output codegen "42"

# Isolate.spawn_source: the front end and the executor ride the core's object
# built again with them (culebra_rt_source), linked in its place only when the
# program names spawn_source. A source can name only what the binary carries, which
# --with extends: Synth is written in Culebra and reaches the native Audio
# half, so the source's Synth.hz runs only on a binary built --with Synth.
source_entry='culebra::vm::run_source_isolate[(]'
expect_absent none "$source_entry" "the front end and the executor"
build source 'IO.print(Isolate.spawn_source("1 + 2").join())'
expect_present source "$source_entry" "spawn_source named"
expect_output source "3"
build source_with 'IO.print(Isolate.spawn_source("Synth.hz(69.0)").join())' --with Synth
expect_output source_with "440.0"
# Without --with, Synth's module fails as it is built, which no call of the
# source entered: it reports at the source's reference to Synth.
build source_unlinked 'try {
  Isolate.spawn_source("Synth.hz(69.0)").join()
} catch e {
  IO.print("{e.kind} {e.line}:{e.col}")
}'
expect_output source_unlinked "InternalError 1:1"

# Http, both halves of its axis. The default links OpenSSL; --no-tls links the
# other archive and must carry not one OpenSSL symbol. The second probe also
# runs, because "no OpenSSL" is only half the contract: an https URL has to
# come back as an ordinary HttpError naming the flag, rather than as httplib's
# own std::invalid_argument escaping as a crash. Neither probe touches the
# network — the refusal happens before any connect.
build http 'IO.print(Http.get("http://127.0.0.1:1/").status)'
expect_present http "$openssl_syms" "Http named, TLS is the default"
expect_class http "$peg_choke" "" "expected absent" "Http only"

build http_notls 'try {
  Http.get("https://127.0.0.1:1/")
  IO.print("no-refusal")
} catch e {
  IO.print("refused")
}' --no-tls
expect_absent http_notls "$openssl_syms" "OpenSSL under --no-tls"
expect_absent http_notls "$tensor_kernels" "cpp-tensorlib's elementwise kernels"
expect_output http_notls "refused"

# Tensor: `+=` and `+` both have to reach the real kernels, and the printed
# value is what proves they did — the core archive's stub throws rather than
# computing, so a binary that force-loaded nothing would die here instead of
# quietly answering wrong.
build tensor 'mut a = Tensor.from([[1.0, 2.0]])
a += Tensor.from([[10.0, 20.0]])
let b = a + Tensor.from([[100.0, 200.0]])
IO.print(b.to_array()[0][1])'
expect_present tensor "$tensor_kernels" "Tensor named, the kernels must link"
expect_class tensor "$regex_choke" "W?" "expected 'W' or absent" "Tensor only"
expect_class tensor "$search_choke" "W?" "expected 'W' or absent" "Tensor only"
expect_class tensor "$peg_choke" "" "expected absent" "Tensor only"
expect_absent tensor "$fmt_machinery" "libstdc++'s formatter, Tensor"
expect_output tensor "222.0"

# The Tensor axis reached by method NAME rather than by namespace. lowering.h
# maps `clone` / `backward` / `detach` (and a dozen more) to the tensor
# runtime helpers, so a user class with a method so named emits a Tensor arm
# for it -- in a program the AST scan reports as Tensor-free, which is what
# decides whether `-framework Metal` is on the link line. That this probe
# BUILDS is the check; the symbols are the same axis said the other way.
build method_names 'class Box {
  new(v) {
    self.v = v
  }
  clone() {
    Box.new(self.v)
  }
  backward() {
    self.v
  }
  detach() {
    self.v
  }
}
let b = Box.new(2)
IO.print(b.clone().v + b.backward() + b.detach())'
expect_absent method_names "$tensor_kernels" "cpp-tensorlib's elementwise kernels"
expect_absent method_names "$tensor_device_clone" "clone()'s device arm"
expect_output method_names "6"

# A Shared.new view: its reader arrives through the hook, and the view's
# `copy` reaches the deserializer, which reaches everything else.
build shared 'let s = Shared.new({a: 1, xs: [10, 20]})
IO.print(s.a + s.xs[1])'
expect_present shared "$shared_reader" "Shared named"
expect_present shared 'culebra::jit_serialize[(]' "Shared named"
expect_class shared "$regex_choke" "W?" "expected 'W' or absent" "Shared only"
expect_class shared "$search_choke" "W?" "expected 'W' or absent" "Shared only"
expect_absent shared "$fmt_machinery" "libstdc++'s formatter, Shared"
expect_output shared "21"

# The spec after a colon in an interpolation IS std::format's mini-language
# (shared.h's format_value_as vformats it), so this one program is expected to
# carry the formatter. Without it, the seven checks above could pass because
# the probe stopped working rather than because the boundary holds.
# Llama: an axis only a build with CULEBRA_ENABLE_LLAMA=ON carries; the driver
# of any other build has no Llama to probe. Naming it force-loads the strong
# bodies and links the four embedded llama.cpp statics; the weak stubs in the
# core archive must be what a program that never names it gets. That the
# binary runs the engine, on every OS, is misc/aot_axes/probe_llama_aot.sh's.
llama_choke='^culebra::llama::load[(]'
# (captured, then matched: under pipefail a `| grep -q` that exits on its first
# hit fails the pipeline with SIGPIPE, which reads as "has Llama")
llama_probe=$(printf 'IO.print(Llama)\n' | "$bin" --vm - 2>&1 || true)
if [[ "$llama_probe" == *"undefined variable 'Llama'"* ]]; then
  echo "check_aot_feature_axes: this driver has no Llama; the Llama axis is not probed"
else
  expect_class none "$llama_choke" "W?" "expected 'W' or absent" "no Llama use"
  expect_absent none ' _?llama_model_load_from_file$| _?ggml_backend_load_all$' "llama.cpp"
  llama_prog='try {
  Llama.load("/nonexistent/model.gguf")
} catch e {
  IO.print(e.kind)
}'
  build llama "$llama_prog"
  expect_class llama "$llama_choke" "T" "expected 'T'" "Llama named"
  expect_present llama ' _?llama_model_load_from_file$' "Llama named, llama.cpp must be linked"
  expect_class llama "$regex_choke" "W?" "expected 'W' or absent" "Llama only"
  expect_absent llama "$fmt_machinery" "libstdc++'s formatter, Llama"
  expect_output llama "LlamaError"
  # --llama-cpu carries no GPU code at all, whether or not this driver has the
  # Vulkan backend (what the default link runs on is probe_llama_aot.sh's).
  build llama_cpu "$llama_prog" --llama-cpu
  expect_absent llama_cpu ' _?vk[A-Z][A-Za-z0-9]*$' "Vulkan, --llama-cpu"
  expect_absent llama_cpu ' _?ggml_metal_[a-z]' "Metal, --llama-cpu"
  expect_output llama_cpu "LlamaError"
fi

# A Dir default the library calls by name (Compress.zip asks for files(),
# server.static for size()) runs though the program never names it, so the
# builtins its body reaches link anyway: `size` raises through __raise, which
# neither this program nor (with no `Dir` named) the Dir module names.
build dirzip 'class Own {
  read(p) { "x" }
  list_dir(p) { p == "" ? ["a"] : [] }
  exists(p) { true }
  is_file(p) { p == "a" }
  is_dir(p) { p == "" }
}
IO.print(Compress.zip(Own()) != "")'
expect_present dirzip ' _?culebra_builtin_fn_raise_internal$' "a library-called Dir default's builtin"
expect_output dirzip "true"

build spec 'let x = 1.5
IO.print("{x:.2f}")'
expect_present spec "$fmt_machinery" "an interpolation spec asks for std::format"
expect_output spec "1.50"

if (( fail )); then
  cat >&2 <<'EOF'
  Regex 'W' (or nothing) where 'T' was expected: the axis did not force-load —
  check the kFeatureAxes row (src/main.cc) and that libculebra_rt_regex.a is
  in _rt_embed_files (CMakeLists). A Regex strong body where none was
  expected, or a `reg::` symbol in `none`: something bypasses the
  CULEBRA_RT_REGEX_WEAK gate, or regexlib.h leaked into an always-linked
  translation unit (see the comment in include/stdlib/regex.h).
  Search 'W' (or nothing) where 'T' was expected, or a `searchlib::` symbol
  in `none`: the same two causes as Regex, one file over — the kFeatureAxes
  row and _rt_embed_files, or something bypassing CULEBRA_RT_SEARCH_WEAK (see
  include/stdlib/search.h). A `segmentlib::` symbol in `search`, or the
  segmenter choke 'W' where 'T' was expected: the same again for the
  `segmenter` row and CULEBRA_RT_SEGMENTER_WEAK (include/stdlib/search_segmenter.h).
  Proc / Canvas / PEG: a choke present in `none`, or absent where it was
  named: something outside the choke reaches the engine unconditionally, or
  the adapter isn't reachable only through its kNsRows_* table.
  libstdc++'s formatter in a probe: a header the runtime archive compiles
  called std::format (or std::print/println) — put the message on
  culebra::format instead, see include/base/format.h. Missing from `spec`:
  the control stopped working, so fix the probe (or fmt_machinery) before
  trusting the rest.
  A namespace group or adapter in a binary that never names it: something in
  the core archive refers to the group (only the program object may), or an
  adapter is reachable outside its kNsRows_* table.
EOF
  exit 1
fi
echo "aot-feature-axes OK ($checks checks: Regex / Search / Tensor / Http+TLS / Audio / __Foreign / CodeGen / spawn_source by axis; Proc/Canvas/PEG/Shared by namespace group, no peglib in none; groups linked only when named; no libstdc++ formatter)"
