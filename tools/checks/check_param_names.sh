#!/usr/bin/env bash
# Documented parameter names are the names a call can bind.
#
# Every stdlib function accepts its parameters by keyword and `**` splat, so a
# parameter's name is API: `Canvas.rect(**shape)` works only when the binder's
# names are the ones docs/stdlib.md prints. The binder reads them from two
# places the docs know nothing about -- canon_sigs_table.h for a native, the
# `fn (...)` list for a preamble function -- and both had drifted (`Canvas.rect`
# took `a, b, c, d, e`; `IO.println` takes `arg` where the docs say `x`).
#
# This gate asks the binary: each `Ns.fn(...)` row of tools/checks/api_surface.txt
# (generated from the reference docs) is resolved to its Function value and its
# `fn.params` -- what the binder itself binds -- is compared with the row. The
# documented names must be the leading params in order, each defaulted exactly
# where the row gives it a default; params the row leaves out must all have
# defaults (Http's `into:`, documented in prose). A function
# with no nameable params (`Math.max(*args)`) is skipped, and a function the
# docs list under several rows passes when any row matches.
#
# A method's callback is held to its name too, though no keyword binds it:
# the name is what a call passing a non-Function reports ("parameter 'p'
# expects Function"). An Array method and the iterator method of the same
# name document it alike, and each receiver (an Array; an iterator, a Tuple,
# a Set, a Range) reports the documented name.
#
# Usage: tools/checks/check_param_names.sh [culebra-binary]
set -euo pipefail
cd "$(dirname "$0")/../.."

CULEBRA="${1:-./build-dev/culebra}"
[ -x "$CULEBRA" ] || { echo "param-names: $CULEBRA not found/executable" >&2; exit 1; }

# Well over this many documented functions have nameable params (the rest take
# none, or only `*args`); far fewer means the surface list or the resolution broke, and a
# gate comparing nothing would pass.
MIN_COMPARED=200

# Namespaces a CMake option takes away, read from the table
# tools/checks/check_tests_optional_ns.sh keeps. Their rows run in a file of
# their own, so a binary built without one skips that file instead of failing
# on its name.
OPTIONAL=$(sed -nE "s/^(OPTIONAL=')?([A-Z][A-Za-z0-9]*):CULEBRA_[A-Z_]+'?$/\2/p" \
             tools/checks/check_tests_optional_ns.sh | tr '\n' ' ')
[ -n "$OPTIONAL" ] || {
  echo "param-names: no optional namespaces in check_tests_optional_ns.sh" >&2
  exit 1
}

WORK=$(mktemp -d "${TMPDIR:-/tmp}/culebra-param-names.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

python3 - "$WORK" "$OPTIONAL" <<'PY'
import collections
import re
import sys

work, optional = sys.argv[1], set(sys.argv[2].split())
ROW = re.compile(r'^([A-Z][A-Za-z0-9]*)\.([a-z_][A-Za-z0-9_]*)\((.*)\)(\s*->.*)?$')
# A receiver-less row is a bare global (`to_string(v)`) or a method listed
# under its type's heading (`size()`); only the table's bare globals resolve
# as names, and an unresolvable name would stop the whole file from compiling.
BARE_ROW = re.compile(r'^([a-z_][A-Za-z0-9_]*)\((.*)\)(\s*->.*)?$')
IDENT = re.compile(r'^([A-Za-z_][A-Za-z0-9_]*)')

bare_globals = set()
in_bare = False
for line in open('include/stdlib/canon_sigs_table.h'):
    if line.startswith('inline constexpr CanonSig kCanonSigs_Bare[]'):
        in_bare = True
    elif in_bare and line.startswith('};'):
        break
    elif in_bare and (m := re.match(r'\s*\{"", "", "([a-z][A-Za-z0-9_]*)"', line)):
        bare_globals.add(m.group(1))
if len(bare_globals) < 10:
    sys.exit(f'param-names: found only {len(bare_globals)} bare globals in '
             'canon_sigs_table.h -- did kCanonSigs_Bare move?')


def split_top(s):
    parts, depth, buf = [], 0, ''
    for ch in s:
        if ch in '([{<':
            depth += 1
        elif ch in ')]}>':
            depth -= 1
        if ch == ',' and depth == 0:
            parts.append(buf)
            buf = ''
        else:
            buf += ch
    if buf.strip():
        parts.append(buf)
    return [p.strip() for p in parts]


def names(params):
    out = []
    for p in split_top(params):
        # `fn.params` lists neither a bare `*` nor a `*args` collector, and a
        # `**rest` one exempts the function below.
        if p == '...' or p.startswith('*'):
            continue
        m = IDENT.match(p)
        if not m:
            return None  # not a signature this gate can read
        out.append((m.group(1), '=' in p))
    return out


rows = collections.OrderedDict()
for line in open('tools/checks/api_surface.txt'):
    line = line.strip()
    if m := ROW.match(line):
        ns, name, params = m.group(1), f'{m.group(1)}.{m.group(2)}', m.group(3)
    elif (m := BARE_ROW.match(line)) and m.group(1) in bare_globals:
        ns, name, params = '', m.group(1), m.group(2)
    else:
        continue
    ps = names(params)
    if ps is None:
        continue
    rows.setdefault((ns, name), []).append(ps)

CHECK = '''
let mut compared = 0
let bad = []
for row in rows {
  let f = try {
    row.resolve()
  } catch e {
    println("SKIP {row.name}: resolving it threw {e.kind}")
    nil
  }
  if f == nil {
    continue
  }
  if type_of(f) != 'Function' {
    println("SKIP {row.name}: a {type_of(f)}, not a Function")
    continue
  }
  let ps = f.params
  if ps.size() == 0 || ps.any(|p| p.kwargs_rest) {
    println("SKIP {row.name}: no nameable params")
    continue
  }
  # `fn.params` leaves a `*args` collector out, so all-keyword-only params
  # (`range(*args, step:)`) mean the documented positionals are collected.
  if ps.all(|p| p.kw_only) {
    println("SKIP {row.name}: positionals collected by *args")
    continue
  }
  compared += 1
  let actual = ps.map(|p| [p.name, p.has_default])
  let matches = fn (d) {
    d.size() <= actual.size() && actual.slice(0, d.size()) == d &&
      ps.slice(d.size(), ps.size()).all(|p| p.has_default)
  }
  if !row.docs.any(matches) {
    # `name?` marks a defaulted param.
    let show = |sig| "(" + sig.map(|e| if e[1] { e[0] + "?" } else { e[0] }).join(", ") + ")"
    let documented = row.docs.map(show).join(" / ")
    bad.push("{row.name} binds {show(actual)}, documented {documented}")
  }
}
for b in bad {
  println("MISMATCH {b}")
}
println("compared {compared}")
'''


def emit(path, items):
    with open(path, 'w') as out:
        out.write('# Generated by tools/checks/check_param_names.sh\n')
        out.write('let rows = [\n')
        for (_, name), docs in items:
            lists = ', '.join(
                '[' + ', '.join(f"[{n!r}, {'true' if dflt else 'false'}]"
                                for n, dflt in d) + ']'
                for d in docs)
            out.write(f"  {{name: '{name}', docs: [{lists}], resolve: || {name}}},\n")
        out.write(']\n')
        out.write(CHECK)


# Callbacks (see the header). The iterator rows stand for the Range, the Set
# and the Tuple too, which take every iterator method.
METHOD_ROW = re.compile(r'^(a|it)\.([a-z_][A-Za-z0-9_]*)\((.*?)\)(\s*->.*)?$')
RECEIVERS = {'a': ['[1]'], 'it': ['[1].iter()', '(1,)', 'Set(1)', '(0..1)']}
methods = {}
for line in open('tools/checks/api_surface.txt'):
    m = METHOD_ROW.match(line.strip())
    if not m:
        continue
    kind, name, params = m.group(1), m.group(2), m.group(3)
    # Positional parameters only: `a.` rows type each one (`p: Function`) and
    # give a keyword its default (`= false`); `it.` rows leave them untyped
    # and spell a keyword with its value (`reverse: false`).
    pos = []
    for prm in split_top(params):
        if prm.startswith('*') or '=' in prm or (kind == 'it' and ':' in prm):
            continue
        pm = IDENT.match(prm)
        if pm:
            pos.append(pm.group(1))
    methods.setdefault(name, {})[kind] = pos
with open(f'{work}/callback_docs.txt', 'w') as out:
    for name, by in sorted(methods.items()):
        if 'a' in by and 'it' in by and by['a'] != by['it']:
            out.write(f"a.{name}({', '.join(by['a'])}) and "
                      f"it.{name}({', '.join(by['it'])}) name their parameters apart\n")
with open(f'{work}/callbacks.cul', 'w') as out:
    out.write('# Generated by tools/checks/check_param_names.sh\n')
    out.write('let calls = [\n')
    for name, by in sorted(methods.items()):
        for kind, pos in by.items():
            if not pos:
                continue
            args = ', '.join(['5'] * len(pos))
            docs = ', '.join(repr(n) for n in pos)
            for recv in RECEIVERS[kind]:
                out.write(f"  {{call: '{recv}.{name}({args})', docs: [{docs}], "
                          f"run: || {recv}.{name}({args})}},\n")
    out.write(']\n')
    out.write('''
mut named = 0
for c in calls {
  let msg = try {
    c.run()
    ''
  } catch e {
    to_string(e.message ?? e)
  }
  let head = "type error: parameter '"
  let tail = "' expects Function"
  continue if !msg.starts_with(head) || !msg.contains(tail)
  let p = msg.slice(head.size(), msg.index_of(tail)).to_string()
  named += 1
  if !c.docs.contains(p) {
    println("MISMATCH {c.call} reports parameter '{p}', documented ({c.docs.join(', ')})")
  }
}
println("named {named}")
''')

core = [(k, v) for k, v in rows.items() if k[0] not in optional]
emit(f'{work}/core.cul', core)
for ns in sorted(optional):
    items = [(k, v) for k, v in rows.items() if k[0] == ns]
    if items:
        emit(f'{work}/optional_{ns}.cul', items)
PY

compared=0
named=0
fail=0
# run_file <file> [counter]: run one generated file, report its MISMATCH lines
# and add the count it prints as `<counter> N` (default: compared) to $counter.
run_file() {
  local file=$1 counter=${2:-compared} out rc=0
  out=$(CULEBRA_CANVAS_HEADLESS=1 CULEBRA_AUDIO=off "$CULEBRA" --vm "$file" 2>&1) || rc=$?
  if [[ $rc -ne 0 ]]; then
    if [[ $file == */optional_* ]] && grep -q "NameError" <<<"$out"; then
      local ns=${file##*/optional_}
      echo "param-names: ${ns%.cul} not in this binary, skipped"
      return
    fi
    echo "param-names FAIL: $file did not run (exit $rc):" >&2
    echo "$out" | tail -20 >&2
    fail=1
    return
  fi
  [[ -n "${PARAM_NAMES_VERBOSE:-}" ]] && { grep '^SKIP ' <<<"$out" || true; }
  if grep -q '^MISMATCH ' <<<"$out"; then
    grep '^MISMATCH ' <<<"$out" | sed 's/^MISMATCH /param-names FAIL: /' >&2
    fail=1
  fi
  printf -v "$counter" '%d' \
    $(( ${!counter} + $(sed -n "s/^$counter //p" <<<"$out") ))
}

run_file "$WORK/core.cul"
for f in "$WORK"/optional_*.cul; do
  [[ -e $f ]] && run_file "$f"
done

# Callbacks (see the header).
if [[ -s "$WORK/callback_docs.txt" ]]; then
  sed 's/^/param-names FAIL: /' "$WORK/callback_docs.txt" >&2
  fail=1
fi
run_file "$WORK/callbacks.cul" named
# Every Array and iterator method that takes a callback reports one, on each
# receiver: far fewer means the rows or the message moved, and a gate
# comparing nothing would pass.
if (( named < 60 )); then
  echo "param-names FAIL: only $named calls reported a callback parameter (floor 60)" >&2
  fail=1
fi

if (( compared < MIN_COMPARED )); then
  echo "param-names FAIL: compared only $compared functions (floor $MIN_COMPARED)" \
       "-- did api_surface.txt or the resolution break?" >&2
  fail=1
fi
(( fail == 0 )) && echo "param-names: $compared documented functions bind their documented names, $named callback calls name theirs"
exit $fail
