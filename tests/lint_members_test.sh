#!/usr/bin/env bash
# `culebra lint`'s member check (include/cli/lint_members.h): a call of a
# member that no value of the receiver's type has, where the type is plain
# from the text, is a warning that names the member, with the nearest name.
# Silence is the priority, so most cases here are ones that must stay clean.
# The two sweeps at the end hold the check to the runtime: every member a
# namespace has at run time passes, and every call the check flags on a
# built-in value raises the runtime's own miss.
# Usage: lint_members_test.sh <path-to-culebra>
set -u
CULEBRA="${1:?usage: lint_members_test.sh <culebra-binary>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0

# The module the import cases read.
printf 'fn helper() { 1 }\nlet value = 2\nfn hidden() { 3 }\nexport { helper, value }\n' \
  > "$TMP/m.cul"

# The check's own warnings, apart from lint's others (an unused binding).
MEMBER='is not a method of|has no member|does not export'
# Each case is a file of its own; one lint run reads them all (as `culebra
# lint .` does, sharing what it reads of the imports) and each is judged by
# its own lines below.
n=0
warns() {  # $1=label $2=source $3=the one warning, without its position
  n=$((n + 1)); printf '%s\n' "$2" > "$TMP/c$n.cul"
  printf '%s\t%s\t%s\n' "$n" "$1" "$3" >> "$TMP/warns.tsv"
}
clean() {  # $1=label $2=source
  n=$((n + 1)); printf '%s\n' "$2" > "$TMP/c$n.cul"
  printf '%s\t%s\n' "$n" "$1" >> "$TMP/clean.tsv"
}

# --- what a literal is ---
warns "array" '[3, 1].revresed()' "'revresed' is not a method of Array; did you mean \`reversed\`?"
warns "string" "'ab'.uper()" "'uper' is not a method of String; did you mean \`upper\`?"
warns "range" '(0..5).mapp(|x| x)' "'mapp' is not a method of Range; did you mean \`map\`?"
warns "tuple" '(1, 2).nope()' "'nope' is not a method of Tuple"
warns "set" 'Set(1).ad(2)' "'ad' is not a method of Set; did you mean \`add\`?"
warns "number" '5.upper()' "'upper' is not a method of Long"
warns "object" '{a: 1}.kyes()' "'kyes' is not a method of Object; did you mean \`keys\`?"
warns "through a let" 'let xs = [1]
xs.pussh(2)' "'pussh' is not a method of Array; did you mean \`push\`?"
warns "file" "File.open('x').truncat(1)" "'truncat' is not a method of File; did you mean \`truncate\`?"
warns "file in a let" "let f = File.open('x', 'r+')
f.syncc()" "'syncc' is not a method of File; did you mean \`sync\`?"
# --- a namespace ---
warns "namespace call" "IO.eprntln('x')" "namespace 'IO' has no member 'eprntln'; did you mean \`eprintln\`?"
warns "namespace read" 'let t = Math.tau' "namespace 'Math' has no member 'tau'; did you mean \`tan\`?"
warns "namespace destructure" 'let {abss} = Math' "namespace 'Math' has no member 'abss'; did you mean \`abs\`?"
# --- a class ---
CLS='class Foo {
  new(v) { self.v = v }
  get() { self.v }
}'
warns "constructor call" "$CLS
Foo(1).gte()" "'gte' is not a method of Foo; did you mean \`get\`?"
warns "new" "$CLS
Foo.new(1).gte()" "'gte' is not a method of Foo; did you mean \`get\`?"
warns "instance in a let" "$CLS
let f = Foo(1)
f.gte()" "'gte' is not a method of Foo; did you mean \`get\`?"
# --- a module ---
warns "module member" "import m from './m.cul'
m.helpr()" "module './m.cul' does not export 'helpr'; did you mean \`helper\`?"
warns "module private" "import m from './m.cul'
let h = m.hidden" "module './m.cul' does not export 'hidden'"
warns "module destructure" "import m from './m.cul'
let {helpr} = m" "module './m.cul' does not export 'helpr'; did you mean \`helper\`?"

# --- silent: what the text does not settle ---
clean "ufcs" 'fn twice(xs) { xs.map(|x| x * 2) }
let r = [1].twice()'
clean "ufcs on a namespace member of a module" "import m from './m.cul'
let a = m.helper()
let {helper, value} = m"
clean "stdlib global" "let s = 5.to_string()"
clean "nil-safe" 'let z = nil
let a = z?.next()'
clean "namespace constants" 'let a = Math.pi + Math.e
let b = Sys.argv'
clean "trait default" 'trait T {
  zz() { 1 }
}
class A {
  new() {}
}
let a = A().zz()'
clean "derived" '@derive(Eq, Comparable)
class P {
  new(v) { self.v = v }
}
let a = P(1).eq(P(1)) && P(1).neq(P(2)) && P(1).lt(P(2))'
clean "member set outside" 'class A {
  new() {}
}
let a = A()
a.f = fn () { 1 }
let b = a.f()'
clean "instance escapes" 'class A {
  new() {}
}
fn grow(o) { o.g = fn () { 1 } }
let a = A()
grow(a)
let b = a.g()'
clean "self index" 'class A {
  new(k) { self[k] = fn () { 1 } }
}
let a = A("g").g()'
clean "reassigned" 'class A {
  new() {}
  m() { 1 }
}
mut x = [1]
x = A()
let a = x.m()'
clean "object key" "let o = {go: fn () { 1 }}
let a = o.go()"
clean "spread object" 'let base = {go: fn () { 1 }}
let a = {...base}.go()'
clean "iterator-shaped class" 'class C {
  new() { self.i = 0 }
  has_next() { self.i < 3 }
  next() { self.i += 1; self.i }
}
let a = C().map(|x| x)'
clean "dict methods" "let a = {a: 1}.get('a')
let b = {a: 1}.keys()"
clean "range members" 'let a = (0..5).map(|x| x).collect()
let b = (0..5).reversed()
let c = (0..5).partition_point(|x| x < 2)
let d = (0..3).parameters()'
clean "protocol in fields" 'class Countdown {
  new(n) {
    mut i = n
    self.has_next = || i > 0
    self.next = fn () { i -= 1; i + 1 }
  }
}
let a = Countdown(3).map(|x| x * 10).collect()'
clean "file members" "let f = File.open('x', 'w+')
f.write('a')
f.truncate(0)
let a = f.lines().map(|l| l.size()).collect()
let b = f.keys()
f.close()"
clean "self let out" 'fn bind_events(o, events) {
  for ev in events {
    o["on_" + ev] = fn () { "handled " + ev }
  }
}
class Button {
  new() { bind_events(self, ["click"]) }
}
let a = Button().on_click()'

"$CULEBRA" lint "$TMP"/c*.cul > "$TMP/cases.out" 2>&1
while IFS=$'\t' read -r i label want; do
  out=$(grep -F "$TMP/c$i.cul:" "$TMP/cases.out" | grep -E "$MEMBER")
  if [[ "$out" != *": warning: $want" || $(grep -c . <<< "$out") -ne 1 ]]; then
    echo "FAIL warns [$label]: $out"; fail=1
  fi
done < "$TMP/warns.tsv"
while IFS=$'\t' read -r i label; do
  out=$(grep -F "$TMP/c$i.cul:" "$TMP/cases.out" | grep -E "$MEMBER|error:")
  if [[ -n "$out" ]]; then
    echo "FAIL clean [$label]: $out"; fail=1
  fi
done < "$TMP/clean.tsv"

# --- the runtime's namespaces: every member one has passes ---
# The namespaces the reference documents, each asked for its members at run
# time; a read of each must draw no word from the check.
NS=$(grep -v '^#' "$ROOT/tools/checks/api_surface.txt" \
       | grep -oE '^[A-Z][A-Za-z0-9]*\.' | tr -d . | sort -u)
for n in $NS; do
  printf 'try { for k in %s.keys() { println("%s." + k) } } catch e {}\n' "$n" "$n"
done > "$TMP/all.cul"
# Leave out what this build does not have (Llama without the llama build):
# lint names each as an undefined variable.
"$CULEBRA" lint "$TMP/all.cul" 2>&1 | grep "undefined variable" \
  | sed -E 's/^[^:]*:([0-9]+):.*/\1/' > "$TMP/absent.txt"
awk 'FILENAME == ARGV[1] { gone[$1] = 1; next } !(FNR in gone)' "$TMP/absent.txt" "$TMP/all.cul" \
  > "$TMP/keys.cul"
"$CULEBRA" --vm "$TMP/keys.cul" 2>/dev/null | grep -E '^[A-Z][A-Za-z0-9]*\.[A-Za-z_][A-Za-z0-9_]*$' \
  | awk '{ print "let _ = " $0 }' > "$TMP/reads.cul"
if [[ $(wc -l < "$TMP/reads.cul") -lt 200 ]]; then
  echo "FAIL namespace sweep: only $(wc -l < "$TMP/reads.cul") members listed"; fail=1
fi
out=$("$CULEBRA" lint "$TMP/reads.cul" 2>&1 | grep -E 'has no member|does not export|is not a method')
if [[ -n "$out" ]]; then
  echo "FAIL namespace sweep: a member the runtime has was flagged:"; echo "$out"; fail=1
fi

# --- built-in values: every call the check flags is a miss at run time ---
# Each method name the reference documents, called on a value of each
# built-in type. The flagged calls run, and each must raise the runtime's
# "is not a method of" (calls the check passes are not run: UFCS may reach
# any global).
NAMES=$(grep -v '^#' "$ROOT/tools/checks/api_surface.txt" \
          | grep -oE '\.[a-z_][A-Za-z0-9_]*\(' | tr -d '.(' | sort -u)
{
  for v in '[1, 2]' "'ab'" '({a: 1})' '(0..3)' '(1, 2)' 'Set(1)' '5' '1.5' 'true' 'nil'; do
    for n in $NAMES; do printf '%s.%s()\n' "$v" "$n"; done
  done
} > "$TMP/calls.cul"
"$CULEBRA" lint "$TMP/calls.cul" 2>&1 | grep -E 'is not a method of' \
  | sed -E 's/^[^:]*:([0-9]+):.*/\1/' > "$TMP/flagged.txt"
if [[ $(wc -l < "$TMP/flagged.txt") -lt 1000 ]]; then
  echo "FAIL value sweep: only $(wc -l < "$TMP/flagged.txt") calls flagged"; fail=1
fi
awk 'FILENAME == ARGV[1] { want[$1] = 1; next }
     FNR in want { printf "try { %s; println(\"line %d ran\") } catch e { if !e.message.contains(\"is not a method of\") { println(\"line %d: \" + e.message) } }\n", $0, FNR, FNR }' \
  "$TMP/flagged.txt" "$TMP/calls.cul" > "$TMP/run.cul"
out=$("$CULEBRA" --vm "$TMP/run.cul" 2>&1)
if [[ -n "$out" ]]; then
  echo "FAIL value sweep: a flagged call is not a runtime miss:"; echo "$out" | head -20; fail=1
fi

if [[ $fail -eq 0 ]]; then echo "lint_members_test OK"; exit 0; fi
exit 1
