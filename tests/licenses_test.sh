#!/usr/bin/env bash
# `culebra licenses` (include/cli/licenses.h) tells every notice this binary
# carries, and `culebra build --licenses` only those of the program it built.
# The build half needs the AOT archives, which a `just dev` binary has not: it
# is skipped there, and told. Usage: licenses_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: licenses_test.sh <culebra-binary>}"
fail=0
work=$(mktemp -d "${TMPDIR:-/tmp}/culebra-licenses.XXXXXX")
trap 'rm -rf "$work"' EXIT

has() {  # <label> <file> <component>...
  local label=$1 file=$2; shift 2
  for c in "$@"; do
    grep -q "^$c (" "$file" || { echo "FAIL [$label]: no $c"; fail=1; }
  done
}
lacks() {
  local label=$1 file=$2; shift 2
  for c in "$@"; do
    grep -q "^$c (" "$file" && { echo "FAIL [$label]: $c is there"; fail=1; }
  done
}

"$CULEBRA" licenses > "$work/all.txt" || { echo "FAIL: culebra licenses"; fail=1; }
has all "$work/all.txt" Culebra cpp-tensorlib 'Unicode character data' cpp-linenoise cpp-embedlib
"$CULEBRA" licenses extra > /dev/null 2>&1; [ $? = 2 ] || { echo "FAIL: an argument is taken"; fail=1; }
# cut from a source file: whole, with the comment's marks gone (a build without
# a window has none)
if grep -q '^SDL (' "$work/all.txt"; then
  grep -q '^Copyright (c) 2008-2018 The Khronos Group Inc.$' "$work/all.txt" || { echo "FAIL: glad's notice"; fail=1; }
  grep -q '^MATERIALS OR THE USE OR OTHER DEALINGS IN THE MATERIALS.$' "$work/all.txt" || { echo "FAIL: glad's notice ends early"; fail=1; }
fi

echo "println(Regex.compile('a').test('a'))" > "$work/p.cul"
"$CULEBRA" build "$work/p.cul" -o "$work/x" --rt-lib=x.a --licenses "$work/x.txt" > "$work/log" 2>&1 && { echo "FAIL: --rt-lib is taken"; fail=1; }
grep -q 'cannot tell what' "$work/log" || { echo "FAIL: --rt-lib refused for another reason: $(head -1 "$work/log")"; fail=1; }

if "$CULEBRA" build "$work/p.cul" -o "$work/p" --licenses "$work/p.txt" > "$work/log" 2>&1; then
  has built "$work/p.txt" Culebra cpp-tensorlib cpp-regexlib
  lacks built "$work/p.txt" SDL raylib cpp-zipper OpenSSL LLVM cpp-linenoise
  # the axes a game has, where this binary has a window
  if grep -q '^SDL (' "$work/all.txt"; then
    "$CULEBRA" build "$work/p.cul" -o "$work/g" --with Scene,Audio,Compress --licenses "$work/g.txt" > "$work/log" 2>&1 || { echo "FAIL: the build with a window"; cat "$work/log"; fail=1; }
    has game "$work/g.txt" SDL HIDAPI raylib 'Khronos headers' cpp-midilib cpp-zipper Info-ZIP
    lacks game "$work/g.txt" OpenSSL LLVM webview
  fi
elif grep -q "embedded runtime archive 'libculebra_rt.a' not found" "$work/log"; then
  echo "licenses_test: the build half skipped (no AOT archives)"
else
  echo "FAIL: the build"; cat "$work/log"; fail=1
fi
[ $fail = 0 ] && echo "licenses_test: ok"
exit $fail
