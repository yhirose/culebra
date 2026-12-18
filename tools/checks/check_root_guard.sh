#!/usr/bin/env bash
# Root-guard gate.
#
# A root is where the process, or a thread of its own, starts running culebra
# code. Each answers for what culebra throws and runs its body under run_root
# (include/base/root_guard.h), which ends the process on anything else — a C++
# exception a native let out, an NSException — the same way from every root
# and engine: the defers it unwound through have run, one line names it, and
# the process aborts. A root without it left that to the engine: the
# executor's frames re-raised into std::terminate, and the JIT's cleanup pads,
# with no handler above them, fell off the end of their re-raise.
#
# So this holds, over the tree's own C++:
#
#   1. every listed root runs under run_root;
#   2. every `main` is a listed root, or listed as running no program;
#   3. a thread starts only in SizedThread — the thread for culebra code, whose
#      body is a root — or at a listed place that runs none, each with what it
#      runs instead. A new thread that runs a program is a SizedThread.
set -euo pipefail
cd "$(dirname "$0")/../.."

python3 - <<'PY'
import re, sys
sys.path.insert(0, 'tools/checks')
import door_gate

LABEL = 'root-guard'
ROOTS = [
    ('src/main.cc', 'main'),
    ('include/aot/bootstrap.h', 'culebra_aot_bootstrap'),
    ('include/base/shared.h', 'run_boxed'),    # SizedThread, POSIX
    ('include/base/shared.h', 'SizedThread'),  # SizedThread, Windows
    ('include/conc/sendable.h', '_jit_isolate_settle_child'),
    ('include/conc/sendable.h', 'jit_parallel_worker'),
]
# A `main` that runs no culebra program.
NOT_ROOTS = [
    ('src/preamble_cc.cc', 'main'),  # compiles the stdlib preambles at build
]
# Where a thread other than a SizedThread starts, and what it runs instead.
THREADS = [
    ('include/base/shared.h', 'SizedThread'),  # the root above
    ('include/cli/lsp.h', 'run'),  # reads the client's messages
    ('include/cli/dap.h', 'setup_output_capture'),  # the debuggee's output
    ('include/conc/isolate_core.h', '_ensure_signal_delivery_thread'),  # SIGINT
    ('include/jit/jit.h', 'request'),  # the reoptimizer compiles
    ('include/stdlib/fswatcher.h', 'platform_start'),  # the OS's notifications
    ('include/stdlib/http.h', 'add'),  # wakes clients an interrupt cancels
    ('include/stdlib/http.h', 'http_server_serve_async'),  # accepts sockets
    ('include/stdlib/proc.h', 'spawn_child'),  # drains a child's pipes
    ('include/stdlib/proc.h', 'spawn_detached'),  # the same
    ('src/runtime/culebra_rt_audio.cc', 'ensure_feeder'),  # feeds the device
]
RUN_ROOT = re.compile(r'\brun_root\s*\(')
MAIN = re.compile(r'^[ \t]*int[ \t]+main\s*\(', re.M)
# Constructing a thread, by name or not, or a container of raw threads, which
# starts each by emplacing it.
START = re.compile(r'\b(?:std::thread\s*[({]|std::thread\s+\w+\s*[({]'
                   r'|std::jthread\b|pthread_create\s*\(|CreateThread\s*\('
                   r'|_beginthread(?:ex)?\s*\(|std::async\s*\()|<\s*std::thread\s*>')


def outside(pattern, code, spans, what=None):
    """(path, line, text) for each match of `pattern` outside a listed place."""
    bad = []
    for path, c in code.items():
        for m in pattern.finditer(c):
            n = c.count('\n', 0, m.start()) + 1
            if not door_gate.enclosing(spans, path, n):
                bad.append((path, n, what or
                            ' '.join(c[m.start():m.start() + 80].split())))
    return bad


# The scanner has to be able to fail, or a green run proves nothing.
planted = door_gate.blank(
    'void f() {\n  std::vector<std::thread> ts;\n  ts.emplace_back(g);\n'
    '  auto t = std::thread(\n      g);\n}\n')
if len(outside(START, {'planted.h': planted}, {})) != 2:
    sys.exit(f'{LABEL} FAIL: the scanner no longer sees a thread start, so a '
             'green run proves nothing')

text = door_gate.sources()
code = {p: door_gate.blank(s) for p, s in text.items()}
unbalanced = sorted(p for p in {p for p, _ in ROOTS + NOT_ROOTS + THREADS}
                    if code.get(p, '').count('{') != code.get(p, '').count('}'))
spans = {k: door_gate.function_spans(code.get(k[0], ''), k[1])
         for k in ROOTS + NOT_ROOTS + THREADS}

bad = outside(START, code, {k: spans[k] for k in THREADS})
bad += outside(MAIN, code, {k: spans[k] for k in ROOTS + NOT_ROOTS
                            if k[1] == 'main'},
               'a `main` neither run_root nor listed as no root')

population = [(f'{p}: braces balanced once comments and literals are blanked',
               False) for p in unbalanced]
for path, name in ROOTS + NOT_ROOTS + THREADS:
    population.append((f'{name} defined in {path}', len(spans[(path, name)]) >= 1))
for key in ROOTS:
    population.append((f'{key[1]} in {key[0]} to run under run_root', any(
        RUN_ROOT.search(code[key[0]], b0, b1) for _, _, _, b0, b1 in spans[key])))
for key in THREADS:
    population.append((f'{key[1]} in {key[0]} to start a thread', any(
        START.search(code[key[0]], b0, b1) for _, _, _, b0, b1 in spans[key])))

door_gate.report(
    LABEL, bad, population,
    '  A thread that runs culebra code is a SizedThread (base/shared.h), whose\n'
    '  body is a root. A thread that runs none goes on THREADS with what it\n'
    '  runs; a new entry point runs its body under run_root\n'
    '  (base/root_guard.h) and goes on ROOTS.',
    text, 'every root runs under run_root, every other thread runs no program')
PY
