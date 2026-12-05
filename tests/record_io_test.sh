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

# Each run gets a tree of its own, as a run changes it.
fresh() {  # dir
  local d=$1
  mkdir -p "$d/lib" "$d/assets" "$d/tree/sub" "$d/tmp"
  printf 'fn two() { 2 }\nexport {two}\n' > "$d/lib/two.cul"
  echo 'emb' > "$d/assets/a.txt"
  echo 'in' > "$d/in.txt"
  echo 'src' > "$d/src.txt"
  echo 'iso' > "$d/iso.txt"
  echo 'x' > "$d/tree/sub/f"
  echo 'old' > "$d/again.txt"
  echo 'target' > "$d/target.txt"
  ln -s "$d/target.txt" "$d/link"
  mkdir -p "$d/deep/inner"
  echo 'up' > "$d/deep/up.txt"
  ln -s "$d/deep/inner" "$d/lnk"
  cp "$TMP/main.cul" "$d/main.cul"
}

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
# `..` past a symlinked directory, as the OS walks it
let up = FS.read("{dir}/lnk/../up.txt")
# its own output, looked at before and read back after it is written
let fresh = FS.is_dir("{dir}/made")
FS.mkdir("{dir}/made")
FS.write("{dir}/made/back.txt", 'b')
let back = FS.read("{dir}/made/back.txt")
# read, then written over: an input and an output both
FS.write("{dir}/again.txt", FS.read("{dir}/again.txt"))
FS.remove("{dir}/link")
let tmp = FS.mkdtemp("rec")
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
  D="$TMP/run$e"
  fresh "$D"
  # FS.mkdtemp's directory goes under the run's own tree
  out=$(TMPDIR="$D/tmp" "$CULEBRA" "$e" --record-io="$rec" "$D/main.cul" 2>&1)
  [[ "$out" == "2 false iso" ]] || { echo "FAIL $e: ran as '$out'"; fail=1; }
  [[ -s "$rec" ]] || { echo "FAIL $e: no record"; fail=1; continue; }
  has "$rec" modules "$D/main.cul"
  has "$rec" modules "$D/lib/two.cul"
  has "$rec" read "$D/in.txt"
  has "$rec" read "$D/src.txt"
  has "$rec" read "$D/assets/a.txt"
  has "$rec" read "$D/iso.txt"
  has "$rec" probed "$D/missing.txt"
  has "$rec" probed "$D/tree"
  has "$rec" wrote "$D/out.txt"
  has "$rec" wrote "$D/copied.txt"
  has "$rec" read "$D/again.txt"
  has "$rec" wrote "$D/again.txt"
  has "$rec" wrote "$D/made"
  has "$rec" wrote "$D/made/back.txt"
  # what was touched, whatever the order: written and read back is both
  has "$rec" read "$D/made/back.txt"
  has "$rec" read "$D/deep/up.txt"
  # a link removed is the link, not what it led to
  has "$rec" wrote "$D/link"
  hasnt "$rec" wrote "$D/target.txt"
  grep '"wrote": \[' "$rec" | grep -qF "\"$D/tmp/rec" ||
    { echo "FAIL $e: FS.mkdtemp's directory not in wrote"; fail=1; }
  # a file read is not listed again as only looked at (Dir.embedded asks
  # whether it is a file before it reads it)
  hasnt "$rec" probed "$D/assets/a.txt"
done
if [[ ${#engines[@]} -eq 2 ]]; then
  # the same but for each run's own tree and temporary directory
  same() { sed -E -e "s#$TMP/run--(vm|jit)#D#g" -e 's#"[^"]*/rec[^"/]*"#"T"#g' "$1"; }
  [[ "$(same "$TMP/rec--vm.json")" == "$(same "$TMP/rec--jit.json")" ]] ||
    { echo "FAIL: the VM's record differs from the JIT's"; fail=1; }
fi

# An uncaught error still writes it.
fresh "$TMP/thrown"
TMPDIR="$TMP/thrown/tmp" "$CULEBRA" --vm --record-io="$TMP/thrown.json" "$TMP/thrown/main.cul" again >/dev/null 2>&1
[[ $? -ne 0 ]] || { echo "FAIL thrown: exited 0"; fail=1; }
names "$TMP/thrown.json" read "$TMP/thrown/in.txt" 2>/dev/null ||
  { echo "FAIL thrown: no record of the reads"; fail=1; }

# A record that cannot be written stops the run before it starts.
fresh "$TMP/unwritable"
out=$("$CULEBRA" --vm --record-io="$TMP/no/such/dir/rec.json" "$TMP/unwritable/main.cul" 2>"$TMP/err")
[[ $? -ne 0 && -z "$out" ]] && grep -q 'cannot write' "$TMP/err" ||
  { echo "FAIL unwritable: the run went on without its record"; fail=1; }

# The flag needs a file.
"$CULEBRA" --record-io= "$TMP/unwritable/main.cul" >/dev/null 2>"$TMP/err"
[[ $? -ne 0 ]] && grep -q 'record-io' "$TMP/err" ||
  { echo "FAIL empty: --record-io= was taken"; fail=1; }

[[ $fail -eq 0 ]] && echo "record_io_test: ok"
exit $fail
