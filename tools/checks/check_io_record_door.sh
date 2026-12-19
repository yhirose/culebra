#!/usr/bin/env bash
# I/O-record door gate.
#
# `--record-io` (include/base/io_record.h) is a build tool's depfile: a file
# the program touches and the record leaves out is a dependency the tool never
# learns, and nothing says so. Each door reports the file where it opens it,
# so a door added later without io_record would be such a gap.
#
# So every function that opens a file by its path (a std::fstream of either
# way, fopen, open(2), CreateFile, sqlite3_open, a stream's .open(path), and
# the library loaders that open a path themselves: raylib's LoadFontEx and
# llama's load) also calls io_record, or a Dir's note() that does. Those
# below record in their caller, or open what no program asked for, and say so.
set -euo pipefail
cd "$(dirname "$0")/../.."

python3 - <<'PY'
import re, sys
sys.path.insert(0, 'tools/checks')
import door_gate

LABEL = 'io-record-door'
# The CLI's own files (history, LSP, doctest, the build's caches and
# toolchain) and the compiler's: not the running program's.
SKIP_DIRS = ('include/cli/', 'include/jit/', 'include/frontend/scope_check',
             'include/aot/')
SKIP_FILES = {'src/toolchain_cmd.cc', 'src/init_cmd.cc', 'src/preamble_cc.cc',
              'include/base/io_record.h'}
ALLOWED = {
    # recorded by the FS row that calls them (_ns_fs_noted, bindings.h)
    ('include/stdlib/bindings.h', 'culebra_runtime_read_file'),
    ('include/stdlib/bindings.h', 'culebra_runtime_write_file'),
    # FS.readlink / FS.is_symlink / FS.remove on Windows: the FS row records
    ('include/stdlib/bindings.h', 'open_reparse'),
    # a Dir's live kinds note() the path in the method that calls it
    ('include/stdlib/vfs.h', 'read_file_range'),
    # Dir.zip's archive, recorded by _dir_zip_need_file before it is opened
    # (another isolate reopens one already recorded)
    ('include/stdlib/zip.h', 'open_file'),
    # FS.watch's directory, recorded by its FS row
    ('include/stdlib/fswatcher.h', 'platform_start'),
    # Search's models: a cache of a download named by the model, not a file
    # the program names
    ('include/stdlib/search_model.h', None),
    # the debugger's source excerpt, the terminal, /proc, the NUL device
    ('include/rt/runtime.inc.h', 'culebra_runtime_debugger_break'),
    ('include/stdlib/term.h', None),
    ('include/base/confirm.h', None),
    ('include/base/process_memory.h', None),
    ('include/stdlib/proc.h', None),
    # culebra build's runtime archive cache
    ('src/main.cc', 'materialize_archive'),
    # culebra build --licenses's file: the build's own, no program runs
    ('src/main.cc', 'write_build_licenses'),
    # and its scratch file of a Windows executable's resources
    ('src/main.cc', 'write_resources'),
}
OPENS = re.compile(
    r'\bstd::(?:i|o)?fstream\s*(?:>\s*\(|\w+\s*\(|\()'
    r'|\bfopen\s*\(|(?<![\w:])::open\s*\(|\bCreateFile[AW]?\s*\('
    r'|\bsqlite3_open\w*\s*\(|\.open\s*\(\s*(?:path|p\b|file)'
    r'|\bLoadFontEx\s*\(|\bllama::load\s*\(')
RECORDS = re.compile(r'\bio_record\s*\(|\bnote\s*\(\s*IoKind::')
door_gate.require_scanner(LABEL, lambda s: OPENS.search(s),
                          'x;\n  std::ifstream f(\n      path);')


def outermost(spans, n):
    """The span of the outermost function holding line `n`, or None."""
    held = [s for s in spans if s[0] <= n <= s[1]]
    return min(held, key=lambda s: s[0]) if held else None


text = {p: t for p, t in door_gate.sources().items()
        if p not in SKIP_FILES and not p.startswith(SKIP_DIRS)}
bad, used = [], set()
for path in sorted(text):
    sites = door_gate.sites(text[path], lambda s: OPENS.search(s))
    if not sites:
        continue
    code = door_gate.blank(text[path])
    spans = door_gate.function_spans_re(code, r'[A-Za-z_][\w:]*')
    for n, stmt in sites:
        if (path, None) in ALLOWED:  # the whole file
            used.add((path, None))
            continue
        span = outermost(spans, n)
        name = None
        if span:
            m = re.search(r'([A-Za-z_][\w:]*)\s*\(',
                          code.split('\n')[span[0] - 1])
            name = m.group(1) if m else None
            if (path, name) in ALLOWED:
                used.add((path, name))
                continue
            if RECORDS.search(text[path][span[3]:span[4]]):
                continue
        bad.append((path, n, f'{stmt} (in {name or "no function"})'))

stale = [(f'{p}' + (f' {f}' if f else '') + ' to open a file', False)
         for p, f in sorted(ALLOWED - used, key=str)]
door_gate.report(
    LABEL, bad, stale,
    'Call io_record (include/base/io_record.h) where the file is opened, or '
    'list the function in ALLOWED with why it records elsewhere or not at all.',
    text, 'every opener records')
PY
