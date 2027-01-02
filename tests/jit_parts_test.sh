#!/usr/bin/env bash
# --jit compiles a large program as several objects side by side
# (JIT::split_into_parts). CULEBRA_JIT_PART_SIZE=1 makes a small program such
# a one, and the run has to be the one the whole module gives: stdout, stderr
# and exit status — cold, from the object cache by either key, and with a
# function past the block cut optimized again. A top level past the second
# line (JIT::kMaxReoptimizedBlocks) makes any program one of several: it has
# a part of its own, which the fast backend compiles (JIT::compiles_fast).
#
# Usage: jit_parts_test.sh <path-to-culebra>
set -u

CULEBRA="${1:?usage: jit_parts_test.sh <culebra>}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export CULEBRA_REQUIRE_EXPLICIT_ENGINE=1

# What crosses a part: calls and function values, strings and inline caches,
# globals written from one function and read in another, a throw unwinding
# through frames of several functions with their defers and drops, a
# generator, a class and an isolate. `big` is past the size that shares its
# caller's part (JIT::kJoinCalleeInstructions), so its direct call crosses.
cat > "$TMP/a.cul" <<'EOF'
let mut count = 0

fn leaf(n) {
  throw "bad {n}" if n > 3
  count += 1
  "leaf {n}"
}

fn middle(n) {
  defer {
    println("leaving middle {n}")
  }
  leaf(n)
}

class Point {
  new(x) {
    self.x = x
  }
  twice() { self.x * 2 }
}

class Noisy {
  __drop__() { println("dropped") }
}

fn naturals(n) {
  for i in range(n) {
    yield i
  }
}

fn top(n) {
  let held = Noisy()
  middle(n)
}

fn big(n) {
  let mut s = ""
  for i in range(n) {
    s = s + "{i},"
  }
  defer {
    println("leaving big {n}")
  }
  throw "big {s.size()}" if n > 2
  [s.size(), s.upper(), s.trim(), s.split(",").size()]
}

fn through_big(n) {
  let held = Noisy()
  defer {
    println("leaving through_big {n}")
  }
  big(n)
}

for i in range(6) {
  try {
    println(top(i))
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
println(through_big(2))
try {
  println(through_big(5))
} catch e {
  println("caught: {e}")
}
leaf(9)
EOF

# A function past the block cut, called often enough to be optimized again:
# its snapshot names the symbols of a program that is several objects.
{
  echo 'let mut total = 0'
  echo 'fn long(n) {'
  echo '  let mut s = n'
  for i in $(seq 1 100); do  # some 6000 blocks: past 4096, under 16384
    echo "  if s > $i { s -= 1 } else { s += 2 }"
  done
  echo '  total += 1'
  echo '  s'
  echo '}'
  echo 'fn drive() {'
  echo '  let mut acc = 0'
  echo '  for i in range(4000) { acc += long(i) }'
  echo '  acc'
  echo '}'
  echo 'println(drive())'
  echo 'println(total)'
} > "$TMP/long.cul"

# A top level past 16384 blocks, whose values, cells, defers and drops cross
# throws: a caught one, one through a function of another part, and the last,
# which ends the program with its place and trace.
{
  echo 'class Noisy {'
  echo '  new(@n) {}'
  echo '  __drop__() { println("dropped {@n}") }'
  echo '}'
  echo 'fn check(n) {'
  echo '  let held = Noisy(n)'
  echo '  throw "bad {n}" if n % 100 == 0'
  echo '  n'
  echo '}'
  echo 'let mut s = 0'
  echo 'let mut seen = []'
  echo 'defer { println("leaving {s} {seen.size()}") }'
  for i in $(seq 1 180); do
    echo "if s > $i { s -= 1 } else { s += 2 }"
    (( i % 10 )) && continue
    echo "let a$i = [\"item {s}\", $i.5]"
    echo "let f$i = fn () { a$i[1] + s }"
    echo "try { let t = Noisy(-$i); seen.push(check($i) + f$i()) } catch e {"
    echo "  println(\"caught {e} {a$i[0]}\")"
    echo '}'
  done
  echo 'let mut sum = 0.0'
  echo 'for i in range(1000) { sum = sum * 0.5 + seen[i % seen.size()] }'
  echo 'println(sum)'
  echo 'println(seen)'
  echo 'check(700)'
} > "$TMP/huge.cul"

# A function past the same line, as deep as the recursion limit lets it go:
# its frame has to stay small enough for the stack to hold that many.
{
  echo 'fn deep(d) {'
  echo '  let mut s = d'
  for i in $(seq 1 350); do
    echo "  if s > $i { s -= 1 } else { s += 2 }"
  done
  echo '  return 0 if d == 0'
  echo '  1 + deep(d - 1)'
  echo '}'
  echo 'println(deep(900))'
  echo 'try { deep(5000) } catch e { println(e.kind) }'
} > "$TMP/deep.cul"

fail=0
bad() { echo "FAIL: $1" >&2; fail=1; }

# capture <name> <command...>: its stdout, stderr and exit status
capture() {
  local name="$1"; shift
  "$@" > "$TMP/$name.out" 2> "$TMP/$name.err"
  echo "$?" > "$TMP/$name.rc"
}
# run <name> <part size> <cache> <file> [env...]
run() {
  local name="$1" size="$2" cache="$3" file="$4"; shift 4
  capture "$name" env CULEBRA_JIT_PART_SIZE="$size" \
    CULEBRA_JIT_CACHE="$cache" "$@" "$CULEBRA" --jit "$file"
}
# In bash alone: the Windows job's shell has no cmp.
equal() { [ "$(< "$1")" = "$(< "$2")" ]; }
# What a run said on stderr, a line as the program wrote it: no blank line,
# none of the timer's, and no carriage return (a Windows console ends each
# line with one). Both runs go through it, so they are compared alike.
said() {
  local line
  while IFS= read -r line || [ -n "$line" ]; do
    line=${line%$'\r'}
    [[ -z $line || $line == '[jit-time]'* ]] || printf '%s\n' "$line"
  done < "$1"
}
same() {  # the two runs agree on all three
  local part
  for part in out rc; do
    equal "$TMP/$1.$part" "$TMP/$2.$part" ||
      bad "$2 differs from $1 in $part: $(head -c 400 "$TMP/$2.$part") $(head -c 400 "$TMP/$2.err")"
  done
  said "$TMP/$1.err" > "$TMP/$1.said"
  said "$TMP/$2.err" > "$TMP/$2.said"
  equal "$TMP/$1.said" "$TMP/$2.said" ||
    bad "$2 differs from $1 in err: $(printf '%q' "$(< "$TMP/$2.said")")
  where $1 said: $(printf '%q' "$(< "$TMP/$1.said")")"
}
# A timed run also prints LLVM's reports: stdout and status are what to compare.
agrees() {
  equal "$TMP/$1.out" "$TMP/$2.out" && equal "$TMP/$1.rc" "$TMP/$2.rc" ||
    bad "$2 differs from $1: $(head -c 400 "$TMP/$2.out")"
}

HUGE=1000000000
for p in a long; do
  run "$p.want" $HUGE off "$TMP/$p.cul"
  run "$p.parts" 1 off "$TMP/$p.cul"
  same "$p.want" "$p.parts"
  run "$p.wait" 1 off "$TMP/$p.cul" CULEBRA_JIT_REOPTIMIZE=wait
  same "$p.want" "$p.wait"
done
run reopt 1 off "$TMP/long.cul" CULEBRA_JIT_REOPTIMIZE=wait \
  CULEBRA_JIT_TIME_PASSES=1
grep -q '^\[jit-time\] reopt ' "$TMP/reopt.err" ||
  bad "long was not optimized again"

# The huge top level: the run is the executor's, here with the rest of the
# program in one part and below, from the cache's runs, in several. LLVM's own
# report names the allocators: the fast one is for the top level alone.
capture huge.want "$CULEBRA" --vm "$TMP/huge.cul"
run huge.alone $HUGE off "$TMP/huge.cul" CULEBRA_JIT_TIME_PASSES=1
agrees huge.want huge.alone
for a in Fast Greedy; do
  grep -q "$a Register Allocator" "$TMP/huge.alone.err" ||
    bad "huge.cul: no $a Register Allocator among its passes"
done
capture deep.want "$CULEBRA" --vm "$TMP/deep.cul"
run deep 1 off "$TMP/deep.cul"
same deep.want deep
grep -q 'Fast Register Allocator' "$TMP/reopt.err" &&
  bad "long, a function, went to the fast backend"

# The parts are really parts: the timings name the split.
run split 1 off "$TMP/a.cul" CULEBRA_JIT_TIME_PASSES=1
grep -q '^\[jit-time\] split ' "$TMP/split.err" || bad "a.cul was not split"

# The cache: cold, then the source key (no pipeline), then the object keys
# alone (the .ref entries removed), and a part evicted (a, long).
for p in a long huge; do
  cache="$TMP/cache-$p"
  run "$p.cold" 1 "$cache" "$TMP/$p.cul"
  same "$p.want" "$p.cold"
  run "$p.source" 1 "$cache" "$TMP/$p.cul" CULEBRA_JIT_TIME_PASSES=1 \
    CULEBRA_JIT_REOPTIMIZE=wait
  agrees "$p.want" "$p.source"
  grep -q '^\[jit-time\] split ' "$TMP/$p.source.err" &&
    bad "$p: the source key did not answer"
  rm -f "$cache"/*.ref
  run "$p.object" 1 "$cache" "$TMP/$p.cul" CULEBRA_JIT_TIME_PASSES=1
  agrees "$p.want" "$p.object"
  grep -q '^\[jit-time\] cached ' "$TMP/$p.object.err" ||
    bad "$p: the object keys did not answer"
  [ "$p" = huge ] && continue
  rm -f "$(ls "$cache"/*.o | head -1)"
  run "$p.evicted" 1 "$cache" "$TMP/$p.cul"
  same "$p.want" "$p.evicted"
done

[ "$fail" = 0 ] && echo "jit parts: ok"
exit "$fail"
