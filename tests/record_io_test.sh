#!/usr/bin/env bash
# `--record-io=<file>` (include/base/io_record.h): what a run read and wrote,
# written as it ends. A file the process writes on its way out, so only a
# subprocess can see it. Each door is touched once and named in the record
# under its kind; the record is the same on the VM and the JIT, holds an
# isolate's reads, and is written when the program throws.
# Usage: record_io_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: record_io_test.sh <culebra-binary>}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
# the record resolves symlinks (macOS's /var is /private/var)
TMP=$(cd "$TMP" && pwd -P)
fail=0

mkdir -p "$TMP/lib" "$TMP/assets" "$TMP/tree/sub"
echo 'fn two() { 2 }
export {two}' > "$TMP/lib/two.cul"
echo 'emb' > "$TMP/assets/a.txt"
echo 'in' > "$TMP/in.txt"
echo 'src' > "$TMP/src.txt"
echo 'iso' > "$TMP/iso.txt"
echo 'x' > "$TMP/tree/sub/f"

cat > "$TMP/main.cul" <<'EOF'
import two from './lib/two.cul'
let dir = FS.dirname(Sys.script)
let r = FS.read("{dir}/in.txt")
let missing = FS.exists("{dir}/missing.txt")
FS.write("{dir}/out.txt", r)
FS.copy("{dir}/src.txt", "{dir}/copied.txt")
let e = Dir.embedded('assets').read('a.txt')
let w = FS.walk("{dir}/tree")
let h = Isolate.spawn(|| FS.read("{dir}/iso.txt"))
let got = h.join()
println("{two.two()} {missing} {got.trim()}")
throw 'after' if Sys.argv.size() > 0
EOF

# Whether the record names `path` under `kind`: each kind is on a line of
# its own.
names() {  # file kind path
  grep "\"$2\": \[" "$1" | grep -qF "\"$3\""
}
has() {
  names "$@" || { echo "FAIL $(basename "$1"): $3 not in $2"; fail=1; }
}
hasnt() {
  names "$@" && { echo "FAIL $(basename "$1"): $3 in $2"; fail=1; }
}

engines=(--vm)
"$CULEBRA" --version | grep -q jit && engines+=(--jit)
for e in "${engines[@]}"; do
  rec="$TMP/rec$e.json"
  out=$("$CULEBRA" "$e" --record-io="$rec" "$TMP/main.cul" 2>&1)
  [[ "$out" == "2 false iso" ]] || { echo "FAIL $e: ran as '$out'"; fail=1; }
  [[ -s "$rec" ]] || { echo "FAIL $e: no record"; fail=1; continue; }
  has "$rec" modules "$TMP/main.cul"
  has "$rec" modules "$TMP/lib/two.cul"
  has "$rec" read "$TMP/in.txt"
  has "$rec" read "$TMP/src.txt"
  has "$rec" read "$TMP/assets/a.txt"
  has "$rec" read "$TMP/iso.txt"
  has "$rec" probed "$TMP/missing.txt"
  has "$rec" probed "$TMP/tree"
  has "$rec" wrote "$TMP/out.txt"
  has "$rec" wrote "$TMP/copied.txt"
  # a file read is not listed again as only looked at (Dir.embedded asks
  # whether it is a file before it reads it)
  hasnt "$rec" probed "$TMP/assets/a.txt"
done
if [[ ${#engines[@]} -eq 2 ]]; then
  cmp -s "$TMP/rec--vm.json" "$TMP/rec--jit.json" ||
    { echo "FAIL: the VM's record differs from the JIT's"; fail=1; }
fi

# An uncaught error still writes it.
"$CULEBRA" --vm --record-io="$TMP/thrown.json" "$TMP/main.cul" again >/dev/null 2>&1
[[ $? -ne 0 ]] || { echo "FAIL thrown: exited 0"; fail=1; }
names "$TMP/thrown.json" read "$TMP/in.txt" 2>/dev/null ||
  { echo "FAIL thrown: no record of the reads"; fail=1; }

# The flag needs a file.
"$CULEBRA" --record-io= "$TMP/main.cul" >/dev/null 2>"$TMP/err"
[[ $? -ne 0 ]] && grep -q 'record-io' "$TMP/err" ||
  { echo "FAIL empty: --record-io= was taken"; fail=1; }

[[ $fail -eq 0 ]] && echo "record_io_test: ok"
exit $fail
