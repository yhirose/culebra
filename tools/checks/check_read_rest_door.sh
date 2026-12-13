#!/usr/bin/env bash
# Read-rest door gate: a stream is read to its end through read_rest
# (include/base/read_rest.h) alone. std::istreambuf_iterator reads a byte a
# call, some ten times slower than the OS hands a file over: FS.read,
# Dir.disk and a build's assets were read so.
set -euo pipefail
cd "$(dirname "$0")/../.."

python3 - <<'PY'
import re, sys
sys.path.insert(0, 'tools/checks')
import door_gate

LABEL = 'read-rest-door'
BYTEWISE = re.compile(r'\bistreambuf_iterator\s*<')
match = lambda stmt: BYTEWISE.search(stmt)
door_gate.require_scanner(
    LABEL, match, 'x;\n  s.assign(std::istreambuf_iterator<char>(f),\n      {});')

text = door_gate.sources()
bad = [(path, n, s) for path in sorted(text)
       for n, s in door_gate.sites(text[path], match)
       if path != 'include/base/read_rest.h']
door_gate.report(
    LABEL, bad, [],
    'Read a stream to its end with culebra::read_rest '
    '(include/base/read_rest.h), which reads it in one call or in blocks.',
    text, 'no stream read a byte a call')
PY
