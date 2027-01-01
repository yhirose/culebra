#!/usr/bin/env bash
# `culebra build` writes a large program as several objects side by side
# (Lowering::build_object, JIT::split_into_parts). CULEBRA_JIT_PART_SIZE=1
# makes a small program such a one, and its binary has to run as the one built
# whole does: stdout, stderr and exit status. A huge top level has an object of
# its own in a program of any size, and its binary has to run as --vm does.
#
# Usage: aot_parts_test.sh <path-to-culebra>
set -u

CULEBRA="${1:?usage: aot_parts_test.sh <culebra>}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export CULEBRA_REQUIRE_EXPLICIT_ENGINE=1

# What crosses a part: direct calls and function values, a keyword call's
# metadata, strings, a global written in one function and read in another, a
# throw unwinding through frames with defers and drops, a generator, a class,
# an isolate, and a baked stdlib module. `big` is past the size that shares its
# caller's part (JIT::kJoinCalleeInstructions).
cat > "$TMP/a.cul" <<'CUL'
let mut count = 0

fn leaf(n) {
  throw "bad {n}" if n > 2
  count += 1
  "leaf {n}"
}

class Noisy {
  __drop__() { println("dropped") }
}

fn big(n, label = "none") {
  let held = Noisy()
  let mut s = ""
  for i in range(n) {
    s = s + "{i},"
  }
  defer {
    println("leaving big {n}")
  }
  [leaf(n), label, s.size(), s.upper(), s.trim(), s.split(",").size()]
}

class Point {
  new(x) {
    self.x = x
  }
  twice() { self.x * 2 }
}

fn naturals(n) {
  for i in range(n) {
    yield i
  }
}

for i in range(5) {
  try {
    println(big(i, label: "n{i}"))
  } catch e {
    println("caught: {e}")
  }
}
println(count)
println([1, 2, 3].map(|x| Point(x).twice()))
for v in naturals(3) {
  println(v)
}
let worker = Isolate.spawn(fn () { [4, 5].map(|x| Point(x).twice()) })
println(worker.join())
println(Path("a/b.txt").name)
big(9)
CUL

# Values, cells, defers and drops of the top level cross throws: caught ones,
# and the last, which ends the program.
top_level() { # <statements>
  echo 'class Noisy {'
  echo '  new(@n) {}'
  echo '  __drop__() { println("dropped {@n}") }'
  echo '}'
  echo 'fn check(n) {'
  echo '  let held = Noisy(n)'
  echo '  throw "bad {n}" if n % 20 == 0'
  echo '  n'
  echo '}'
  echo 'mut seen = []'
  echo 'defer { println("leaving {seen.size()}") }'
  for ((i = 1; i <= $1; i++)); do
    echo "let v$i = [\"{seen.size()}\", \"$i\"].map(|x| x.size()).size() + $i"
    (( i % 5 )) && continue
    echo "let f$i = fn () { v$i + seen.size() }"
    echo "try { let t = Noisy(-$i); seen.push(check($i) + f$i()) } catch e {"
    echo "  println(\"caught {e} {v$i}\")"
    echo '}'
  done
  echo 'println(seen)'
  echo 'check(700)'
}
top_level 80 > "$TMP/huge.cul"   # past JIT::kMaxReoptimizedBlocks
top_level 20 > "$TMP/short.cul"  # under it, and past kMaxOptimizedBlocks

fail=0
bad() { echo "FAIL: $1" >&2; fail=1; }
# In bash alone: the Windows job's shell has no cmp.
equal() { [ "$(< "$1")" = "$(< "$2")" ]; }

# build <name> <part size> [option...]: $SRC's binary, and the link line it took.
# CULEBRA_VERBOSE keeps the objects, so they go where the trap removes them.
SRC=a
build() {
  local name="$1" size="$2"; shift 2
  env TMPDIR="$TMP" TMP="$TMP" TEMP="$TMP" CULEBRA_VERBOSE=1 \
    CULEBRA_JIT_PART_SIZE="$size" \
    "$CULEBRA" build "$TMP/$SRC.cul" -o "$TMP/$name" "$@" > "$TMP/$name.build" 2>&1
}
run() {
  "$TMP/$1" > "$TMP/$1.out" 2> "$TMP/$1.err"
  echo "$?" > "$TMP/$1.rc"
}
# same <name> <name>: the second ran as the first did.
same() {
  local part
  for part in out err rc; do
    equal "$TMP/$1.$part" "$TMP/$2.$part" ||
      bad "$2 differs from $1 in $part: $(head -c 400 "$TMP/$2.$part")"
  done
}
# The error a run ended with and its places, without the lines of source, which
# a binary has none to quote, the file's directory and Windows' line ends.
places() {
  tr -d '\r' < "$TMP/$1.err" |
    sed -E '/^ +([0-9]+ )?\| /d; s#^(  at ).*[/\\]#\1#'
}
# The program's objects on the link line: its own, then <it>.1.o and on.
split() { grep 'link: ' "$TMP/$1.build" | grep -q '\.o\.1\.o'; }

if ! build whole 1000000000; then
  # A build without the runtime archives (`just dev`) says so; any other
  # failure is one.
  if grep -q "embedded runtime archive .* not found" "$TMP/whole.build"; then
    echo "skip [aot] (this build carries no runtime archive)"
    exit 0
  fi
  echo "FAIL: whole: $(tail -c 800 "$TMP/whole.build")" >&2
  exit 1
fi
split whole && bad "a program under the part size was split"
run whole
[ "$(< "$TMP/whole.rc")" = 1 ] || bad "the whole binary: $(head -c 400 "$TMP/whole.err")"

for opt in -O2 -O0; do
  name="parts$opt"
  build "$name" 1 "$opt" || { bad "$name: $(tail -c 800 "$TMP/$name.build")"; continue; }
  split "$name" || bad "$name: not split"
  # A string one function reads is in that function's object alone.
  holders=$(grep -l "leaving big" "$TMP/$name".*.o | wc -l)
  [ "$holders" -eq 1 ] || bad "$name: $holders objects hold one function's string"
  run "$name"
  same whole "$name"
done

# The trace's table is read off every object: an error's calls, which cross
# parts here, are the whole binary's.
if build traced 1000000000 --error-trace && build traced-parts 1 --error-trace; then
  split traced-parts || bad "--error-trace: not split"
  run traced
  run traced-parts
  grep -q 'in big' "$TMP/traced.err" ||
    bad "--error-trace lists no calls: $(head -c 400 "$TMP/traced.err")"
  same traced traced-parts
else
  bad "--error-trace: $(tail -c 800 "$TMP"/traced*.build)"
fi

# The huge top level (JIT::cut_big_top_level), which LLVM's report shows the
# fast backend compiled. A shorter one, which the JIT would cut, is optimized
# with the rest of its program.
SRC=huge
if CULEBRA_JIT_TIME_PASSES=1 build huge 1000000000 --error-trace; then
  split huge || bad "huge: its top level has no object of its own"
  grep -q "Fast Register Allocator" "$TMP/huge.build" ||
    bad "huge: not for the fast backend"
  run huge
  "$CULEBRA" --vm "$TMP/huge.cul" > "$TMP/vm.out" 2> "$TMP/vm.err"
  echo "$?" > "$TMP/vm.rc"
  for part in out rc; do
    equal "$TMP/vm.$part" "$TMP/huge.$part" ||
      bad "huge differs from --vm in $part: $(head -c 400 "$TMP/huge.$part")"
  done
  want=$(places vm) got=$(places huge)
  [ "$want" = "$got" ] ||
    bad "huge's error: $(printf '%q, not %q' "$got" "$want")"
else
  bad "huge: $(tail -c 800 "$TMP/huge.build")"
fi
SRC=short
if build short 1000000000; then
  split short && bad "short: a top level under the cut was split off"
else
  bad "short: $(tail -c 800 "$TMP/short.build")"
fi

[ "$fail" = 0 ] && echo "aot parts: ok"
exit "$fail"
