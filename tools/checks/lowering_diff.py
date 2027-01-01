#!/usr/bin/env python3
"""A statement means the same in a fn, a generator body and an effect body.

A generator body and an effect body are compiled as written and run in a frame
that leaves the stack at each yield or perform; a plain fn's never does. This
places one statement on the same line and column of the three, and fails when
what they print or raise (kind, line, column, message) differs. EMIT(x) in a
statement is spelled
`plain_emit__(x)`, `yield       (x)` and `perform emit(x)`, the same width,
so the columns after it line up.

The sweeps:
  body     the statement mid-body, over statement forms x conditions x values
  tail     the statement last, so the fn's value is compared too (plain, effect)
  iter     `for x in v` over iterable and non-iterable kinds of `v`
  sole     the statement as the whole body, which declares nothing ahead of it
  exit     control leaving a loop, by `return` or to a loop further out, where
           the loop emits and where it does not (plain, effect: a generator's
           `return` takes no value)
  leave    when what a scope held is let go of: a `__drop__`, a generator's
           close and a `defer`, in the order they come (plain, effect)
  binding  what a name means where it is written: declared or reassigned, in
           reach or not, mutable or not, captured by which closure
  place    the emit where an expression or a header takes one, and a jump out of
           a `try` or a `match` around it (plain, effect)
  try      statements in a `try` / `catch` around the emits
  fork     each `perform` resumed twice: what every fork performs and returns,
           against a plain fn run from the start once for each way through

A context that hangs or dies without a word fails the case even when the
others do the same, and each sweep must run at least one case to a value in
every context, so that a check that measures nothing cannot pass.

Usage: lowering_diff.py <culebra-binary> [--jit] [--sweep name,...]
JOBS (default: the CPU count) bounds the processes run at once, and
CULEBRA_TEST_TIMEOUT (default 60) each one's seconds.
"""
import concurrent.futures
import itertools
import os
import re
import subprocess
import sys
import tempfile

CUL = sys.argv[1]
ENGINE = '--jit' if '--jit' in sys.argv[2:] else '--vm'
JOBS = int(os.environ.get('JOBS') or os.cpu_count() or 4)
TIMEOUT = int(os.environ.get('CULEBRA_TEST_TIMEOUT') or 60)

CATCH = 'catch e { "ERR {e.kind} {e.line}:{e.col} {e.message}" }'
EMITS = {'plain': 'plain_emit__', 'gen': 'yield       ', 'eff': 'perform emit'}

# The statement among others; its value is not looked at.
BODY = {
    'plain': """mut out = [-1]; fn plain_emit__(x) { out.push(x); nil }
fn run(z) { mut a = 0; mut b = 0
  {S}
  out
}
print(try { run({Z}) } """ + CATCH + """)
""",
    'gen': """// gen
fn run(z) { mut a = 0; mut b = 0; yield -1
  {S}
}
print(try { run({Z}).collect() } """ + CATCH + """)
""",
    'eff': """effect fn emit(x)
effect fn run(z) { mut a = 0; mut b = 0; perform emit(-1)
  {S}
  nil
}
mut out = []
print(try { handle { run({Z}) } with emit(x, k) { out.push(x); k(nil) }; out } """ + CATCH + """)
""",
}

# The statement last: the fn's value is compared too (a generator has none).
TAIL = {
    'plain': """mut out = [-1]; fn plain_emit__(x) { out.push(x); nil }
fn run(z) { mut a = 0; mut b = 0
  {S}
}
print(try { [run({Z}), out] } """ + CATCH + """)
""",
    'eff': """effect fn emit(x)
effect fn run(z) { mut a = 0; mut b = 0; perform emit(-1)
  {S}
}
mut out = []
print(try { [handle { run({Z}) } with emit(x, k) { out.push(x); k(nil) }, out] } """ + CATCH + """)
""",
}

# The statement is the whole body, which no declaration precedes: what it
# binds is the body's own, and a block around it collapses onto it.
SOLE = {
    'plain': """mut out = []; fn plain_emit__(x) { out.push(x); nil }
fn run(z) {
  {S}
}
print(try { [run({Z}), out] } """ + CATCH + """)
""",
    'gen': """// gen
fn run(z) {
  {S}
}
print(try { [nil, run({Z}).collect()] } """ + CATCH + """)
""",
    'eff': """effect fn emit(x)
effect fn run(z) {
  {S}
}
mut out = []
print(try { [handle { run({Z}) } with emit(x, k) { out.push(x); k(nil) }, out] } """ + CATCH + """)
""",
}


def without(templates, ctx):
    return {c: t for c, t in templates.items() if c != ctx}


# What a name means where it is written. Each form ends in an EMIT, so a
# plain fn's value is nil as a generator's is. `top` and `mtop` are top-level
# names a local may hide or the body may write; `log` is what a defer writes.
BINDING_PRELUDE = 'top = 5\nmut mtop = 5\nmut log = []\n'
BINDING_FORMS = [
    # Reassigning what cannot be reassigned...
    'a = 1; a = 2; EMIT(a)',
    'a = 1; EMIT(a); a = 2; EMIT(a)',
    'a = 1; a += 2; EMIT(a)',
    'a = 1; { a = 2 }; EMIT(a)',
    'a = 1; if C { a = 2 }; EMIT(a)',
    'a = 1; f = fn () { a = 2 }; f(); EMIT(a)',
    'let a = 1; a = 2; EMIT(a)',
    'let a = 1; EMIT(a); a = 2; EMIT(a)',
    'let a = 1; while false { a = 2 }; EMIT(a)',
    'z = 5; EMIT(z)',
    'z += 5; EMIT(z)',
    'println = 1; EMIT(1)',
    'top = 6; EMIT(top)',
    '(a, b) = (1, 2); a = 3; EMIT(a)',
    '(a, b) = (1, 2); EMIT(a); (a, b) = (3, 4); EMIT(a)',
    'let (a, b) = (1, 2); a = 3; EMIT(a)',
    'mut a = 1; b = 2; EMIT(a); (a, b) = (3, 4); EMIT(a)',
    'let a = nil; a ??= 1; EMIT(a)',
    'let a = 1; a ??= 2; EMIT(a)',
    'a = 1; a: String = "s"; EMIT(a)',
    'a = 1; EMIT(a); a: Long = "s"; EMIT(a)',
    'a = [1]; a += [2]; EMIT(a)',
    'a = 1; a = 2 if C; EMIT(a)',
    'a = 1; f = fn () { a += 1 }; EMIT(try { f() } catch e { e.kind }); EMIT(a)',
    'mut a = 1; b = 2; EMIT(try { (a, b) = (3, 4) } catch e { e.kind }); EMIT([a, b])',
    'for x in [1, 2] { EMIT(x); x = 5 }',
    # The declaration written last decides.
    'mut a = 1; let a = 2; a = 3; EMIT(a)',
    'let a = 1; mut a = 2; a = 3; EMIT(a)',
    'mut a = 1; EMIT(a); let a = 2; EMIT(a); a = 3; EMIT(a)',
    # A store written as an expression, and one in another's right-hand side.
    'a = 1; EMIT((a = 2)); EMIT(a)',
    'a = 1; C && (a = 2); EMIT(a)',
    'a = 1; b = 2; EMIT(try { a = b = 3 } catch e { e.kind }); EMIT([a, b])',
    'mut a = 1; b = 2; EMIT(try { a = b = 3 } catch e { e.kind }); EMIT([a, b])',
    'a = 1; b = 2; EMIT(try { (a, b) = (b = 3, 4) } catch e { e.kind }); EMIT([a, b])',
    # ...and what can.
    'mut a = 1; a = 2; EMIT(a)',
    'mut (a, b) = (1, 2); a = 3; EMIT(a)',
    'mut a = nil; a ??= 1; EMIT(a)',
    'mtop = 6; EMIT(mtop)',
    'EMIT(1); mtop += 1; EMIT(mtop)',
    'mut a = 1; f = fn () { a = a + 1 }; f(); EMIT(a); f(); EMIT(a)',
    # What a loop, a match arm or a catch binds.
    'for x in [1] { x = 2 }; EMIT(1)',
    'for x in [1] { EMIT(x); x = 2 }',
    'for x in [1, 2] { x += 10; EMIT(x) }',
    'for (x, y) in [(1, 2)] { x = 5 }; EMIT(1)',
    'match z { q => { q = 2 } }; EMIT(1)',
    'try { throw "t" } catch e { e = 1 }; EMIT(1)',
    # A name read where no declaration reaches.
    'EMIT(a); a = 1',
    'q += 1; EMIT(1)',
    '{ a = 1 }; EMIT(a)',
    '{ a = 1; EMIT(a) }; EMIT(a)',
    '{ a = 1 }; a = 2; EMIT(a)',
    'if C { a = 1 }; EMIT(a)',
    'if C { a = 1; EMIT(a) }; EMIT(a)',
    'if C { a = 1 }; a = 2; EMIT(a)',
    'if C { a = 1 } else { a = 2 }; EMIT(a)',
    'if C { a = 1 } else { a = 2 }; a = 3; EMIT(a)',
    'if C { mut a = 1 }; a = 2; EMIT(a)',
    'if C { (a, b) = (1, 2) }; EMIT(a)',
    'if C { (a, b) = (1, 2) }; a = 3; EMIT(a)',
    'a = 1 if C; EMIT(a)',
    'a = 1 if C; a = 2; EMIT(a)',
    'while C { a = 1; break }; EMIT(a)',
    'while C { a = 1; EMIT(a); break }; EMIT(a)',
    'for x in [1] { EMIT(x) }; EMIT(x)',
    'match z { q => 0 }; EMIT(q)',
    'try { a = 1 } catch e { 0 }; EMIT(a)',
    'try { throw "t" } catch e { 0 }; EMIT(e)',
    'if let d = 1; C { EMIT(d) }; EMIT(d)',
    # A nested scope's declaration over an outer name.
    'a = 1; { let a = 2; EMIT(a) }; EMIT(a)',
    'let a = "outer"; if C { let a = "inner"; EMIT(a) }; EMIT(a)',
    'let a = "outer"; if C { EMIT(0) } else { let a = "inner"; EMIT(a) }; EMIT(a)',
    'let a = "outer"; EMIT(C ? (let a = "inner") : 0); EMIT(a)',
    'let a = "outer"; while C { let a = "inner"; EMIT(a); break }; EMIT(a)',
    'let a = "outer"; for q in [1] { let a = "inner"; EMIT(a) }; EMIT(a)',
    'let a = "outer"; for a in [7] { EMIT(a) }; EMIT(a)',
    'let a = "outer"; match z { a => 0 }; EMIT(a)',
    'let a = "outer"; try { let a = "inner" } catch e { 0 }; EMIT(a)',
    '{ let top = 1 }; EMIT(top)',
    'if C { let top = 1 }; EMIT(top)',
    'if C { let top = 1; EMIT(top) }; EMIT(top)',
    'if C { let z = 9; EMIT(z) }; EMIT(z)',
    '{ mut z = 9; z += 1; EMIT(z) }; EMIT(z)',
    # Sibling arms: one name, two variables.
    'if C { mut a = 1; a = 2; EMIT(a) } else { a = 3; a = 4; EMIT(a) }',
    'if C { a = 1; EMIT(a) } else { mut a = 3; a = 4; EMIT(a) }; EMIT(0)',
    # The variable a closure captures.
    'mut fs = []; for i in [1, 2, 3] { fs.push(|| i) }; EMIT(fs.map(|f| f()))',
    'mut fs = []; for i in [1, 2, 3] { let x = i * 10; fs.push(|| x) }; EMIT(fs.map(|f| f()))',
    'mut fs = []; for i in [1, 2, 3] { let x = i * 10; fs.push(|| x); EMIT(i) }; EMIT(fs.map(|f| f()))',
    'mut fs = []; mut i = 0; while i < 3 { let x = i; fs.push(|| x); i += 1 }; EMIT(fs.map(|f| f()))',
    'mut fs = []; mut i = 0; while i < 3 { let x = i; fs.push(|| x); EMIT(i); i += 1 }; EMIT(fs.map(|f| f()))',
    'mut f = nil; if C { let a = 1; f = || a }; EMIT(f == nil ? 0 : f())',
    'mut f = nil; a = 0; if C { let a = 1; f = || a; EMIT(a) }; EMIT([a, f == nil ? 0 : f()])',
    'f = fn () { a }; a = 1; EMIT(f())',
    'f = fn () { a }; EMIT(0); { a = 1 }; EMIT(1)',
    'c = || x; EMIT(try { c() } catch e { e.kind }); let x = 5; EMIT(x)',
    'c = || h(); EMIT(try { c() } catch e { e.kind }); fn h() { 1 }; EMIT(c())',
    'c = || K; EMIT(try { c() } catch e { e.kind }); class K { new() {} }; EMIT(1)',
    'a = 1; { c = || a; EMIT(try { c() } catch e { e.kind }); let a = 2; EMIT(c()) }',
    'for i in [1, 2] { c = || x; EMIT(try { c() } catch e { e.kind }); let x = i; EMIT(c()) }',
    'let x = (|| x)(); EMIT(x)',
    'c = || (x += 1); EMIT(try { c() } catch e { e.kind }); mut x = 5; EMIT(x)',
    'c = || (x ??= 3); EMIT(try { c() } catch e { e.kind }); mut x = 5; EMIT(x)',
    'c = || (x += (mtop += 1)); EMIT(try { c() } catch e { e.kind }); let x = 5; EMIT(mtop)',
    'let f = || f; EMIT(f() == f)',
    # A function's own declaration over an enclosing one.
    'a = 1; f = fn () { let a = 2; a }; EMIT(f())',
    'a = 1; f = fn (a) { a }; EMIT(f(2))',
    '{ let println = 1 }; EMIT(1)',
    # A declaration in an expression that may not run is the scope's around it.
    'C && (let h = 1); EMIT(h)',
    'if false { EMIT(0) } else if (let m = C) { EMIT(m) }; EMIT(m)',
    # ... and a name declared again, read where it is not by now.
    'let a = 1; EMIT(0); { !C && (let a = 5); EMIT(a) } if (let a = 3)',
    'let a = 1; EMIT(0); let a = 2; if true { !C && (let a = 5); EMIT(a) }; EMIT(a)',
    'let {*} = Kauai; let q = 1; EMIT(0); let q = 2; if true { EMIT(1); !C && (let q = 9); EMIT(q) }',
    'let a = 1; { C && (let a = 2); EMIT(a) }',
    'let a = 1; for i in [1, 2] { (i == 1) && (let a = i); EMIT(a) }',
    'for i in [1, 2] { (i == 1) && (let h = i); EMIT(try { h } catch e { e.kind }) }',
    'C && (mut h = 1); EMIT(try { h += 1 } catch e { e.kind })',
    'C && (let (p, q) = (1, 2)); EMIT(try { p } catch e { e.kind })',
    '{ C && (let a = 2); EMIT(try { type_of(a) } catch e { e.kind }) }; let a = 1; c = || a; EMIT(c())',
    'let a = 1; { C && (mut a = 2); EMIT(try { a = 5 } catch e { e.kind }); EMIT(a) }',
    'mut a = 1; { C && (mut a = 10); EMIT(try { a += 1 } catch e { e.kind }); EMIT(a) }; EMIT(a)',
    'C && (mut h = 1); h = 2; EMIT(try { h = 3 } catch e { e.kind })',
    'mut a = 1; { C && (mut a = 10); (a, _) = (a + 1, 0); EMIT(a) }; EMIT(a)',
    'C && (mut type_of = 1); EMIT(try { type_of = 5; 0 } catch e { e.kind })',
    'mut a = 1; { !C && (let a = 3); C && (mut a = 10); EMIT(try { a = 7 } catch e { e.kind }); EMIT(a) }; EMIT(a)',
    'mut a = nil; { C && (mut a = 1); a ??= 5; EMIT(a) }; EMIT(a)',
    'mut a = 1; { C && (let a = 2); { !C && (mut a = 3); EMIT(try { a = 9 } catch e { e.kind }); EMIT(a) }; EMIT(a) }; EMIT(a)',
    'mut a = 1; { C && (mut a = 2); f = || a; a = 7; EMIT(try { f() } catch e { e.kind }) }; EMIT(a)',
    'C && (mut (p, q) = (1, 2)); p = 5; EMIT(try { p = 7; p } catch e { e.kind })',
    'C && (mut h = 1); let h = 2; EMIT(try { h = 3 } catch e { e.kind })',
    'mut a = 1; let b = 1; { C && (mut a = 0); EMIT(try { (a, b) = (5, 6) } catch e { e.kind }); EMIT(a) }; EMIT(a)',
    'mut a = 1; let b = 1; { C && (mut a = 0); EMIT(try { [a, [b]] = [5, [6]] } catch e { [e.kind, e.col] }); EMIT(try { a = 7; a } catch e { e.kind }) }; EMIT(a)',
    'mut f = || 1; { C && (mut f = || 2); EMIT(f()) }; EMIT(f())',
    'mut o = {x: 1}; { C && (let o = {x: 2}); o.x = 5; o.x += 1; EMIT(o.x) }; EMIT(o.x)',
    'C && (mut z = 10); EMIT(try { z = 5; z } catch e { e.kind })',
    'C && (mut mtop = 1); EMIT(mtop); mtop = 9; mtop += 1; EMIT(mtop)',
    'C && (let top = 1); EMIT(top); EMIT(try { top = 2 } catch e { e.kind })',
    # A destructuring is worth its right-hand side, the last of a block too.
    'mut a = 0; EMIT(try { [a, [b]] = [5, [6]] } catch e { e.kind }); EMIT(a)',
    'mut a = 0; EMIT(if C { {a, b} = {a: 7, b: 8} } else { 0 }); EMIT(a)',
    'mut a = 1; b = 2; EMIT(try { [a, [q]] = b = [3, [4]] } catch e { e.kind }); EMIT(a)',
    # Where a declaration reports what it raises.
    'let m: Long = C; EMIT(m)',
    'let (p, q) = C; EMIT(p)',
    'if (let m = C) { EMIT(m) }; EMIT(m)',
    'while (let m = C) { EMIT(m); break }; EMIT(0)',
    # An init clause's.
    'if mut d = 1; C { d += 1; EMIT(d) }; EMIT(0)',
    'while let d = 1; C { EMIT(d); break }; EMIT(0)',
    # A class of the body's own.
    'class K { new() {} }; EMIT(1); EMIT(K() == nil)',
    # A named fn's.
    'fn h() { 1 }; EMIT(1); EMIT(h())',
    'if C { fn h() { 1 }; EMIT(h()) }; EMIT(h())',
    'a = 1; if C { fn h() { a }; EMIT(h()) }; EMIT(a)',
    # A defer of an inner scope.
    '{ defer { log.push("d") }; log.push("body") }; log.push("after"); EMIT(log)',
    'if C { defer { log.push("d") }; log.push("body") }; log.push("after"); EMIT(log)',
]

# Statements in a try / catch around the emits.
TRY_FORMS = [
    'try { EMIT(1) } catch e { EMIT(2) }',
    'try { EMIT(1) } catch e { EMIT(2) }; EMIT(3)',
    'try { EMIT(1); throw 5 } catch e { EMIT(e) }',
    'try { if C { throw 1 }; EMIT(1) } catch e { EMIT(e) }; EMIT(0)',
    'try { EMIT(1); EMIT(1 + z) } catch e { EMIT([e.kind, e.line, e.col]) }',
    'try { EMIT(z.nope) } catch e { EMIT(e.kind) }; EMIT(2)',
    'try { throw 1 } catch e { EMIT(e); to_long("x") }',
    'for x in [1, 2, 3] { try { if C { continue }; EMIT(x) } catch e { EMIT(e) } }',
    'for x in [1, 2, 3] { try { if C { break }; EMIT(x); throw x } catch e { EMIT(e) } }',
    'try { try { EMIT(1); throw 1 } catch e { EMIT(e); throw e + 1 } } catch e { EMIT(e) }',
    'mut v = try { EMIT(1); if C { throw 1 }; 2 } catch e { 3 }; EMIT(v)',
    'try { (a, b) = (1, 2) if C; EMIT(a) } catch e { EMIT(e) }',
    'while C { try { EMIT(1); break } catch e { EMIT(2) } }; EMIT(0)',
    'try { EMIT(1) } catch e { EMIT(2) } unless C',
]

BODY_FORMS = [
    'EMIT(1) if C',
    'EMIT(1) unless C',
    'if C { EMIT(1) }',
    'if C { EMIT(1) } else { EMIT(2) }',
    'if false { EMIT(0) } else if C { EMIT(1) }',
    'if C { EMIT(1) } else if C { EMIT(2) } else { EMIT(3) }',
    'while C { EMIT(1); break }',
    'mut i = 0; while i < 2 && C { EMIT(i); i = i + 1 }',
    'outer: while true { while C { EMIT(1); break outer }; break }',
    '{ EMIT(1) if C }',
    '{ EMIT(1) unless C }',
    '{ let q = 1; EMIT(q) if C }',
    'if C { { EMIT(1) } }',
    '{ { EMIT(1) unless C } }',
    'for x in [1, 2] { EMIT(x) if C }',
    'for x in [1, 2] { EMIT(x) unless C }',
    'for x in z { EMIT(x) }',
    'for x in [z] { EMIT(x) unless C }',
    '(a, b) = (1, 2) if C; EMIT(a)',
    '(a, b) = (1, 2) unless C; EMIT(a)',
    '(a, b) = (1, 2) unless C; (a, b) = (b, a) if C; EMIT(a)',
    'if C { (a, b) = (3, 4); EMIT(a) }',
    '(a, (b,)) = (1, (2,)); (a, (b,)) = (3, (4,)); EMIT(a + b)',
    'EMIT(C)',
    'EMIT(1) if C && true',
    'EMIT(1) unless C || false',
    'EMIT(1) unless !(C)',
    'EMIT(if C { 1 } else { 2 })',
    'EMIT([C, 1][1]) if true',
    'EMIT(1) if C; EMIT(2)',
]
TAIL_FORMS = [
    '{ 5 }',
    '{ EMIT(1); 5 }',
    '{ { EMIT(1) } }',
    'if C { 5 }',
    'if C { EMIT(1); 5 } else { 6 }',
    'if C { { EMIT(1); 5 } } else { 6 }',
    'EMIT(1)',
    'EMIT(1) if C',
    'EMIT(1) unless C',
    'while C { EMIT(1); break }',
    'for x in [1] { EMIT(x) }',
    '(a, b) = (1, 2) if C',
    'if C { 1 } else if !(C) { EMIT(2); 2 }',
    'C && true',
    'true && C',
]
# `log` is the order a generator's close and what follows the loop come in.
EXIT_PRELUDE = """mut log = []
fn walked() { defer { log.push("closed") }; yield 1; yield 2 }
"""
EXIT_FORMS = [
    'for x in [1, 2] { if C { return x } }; EMIT(0); 7',
    'for x in [1, 2] { return x if C; EMIT(x) }; 7',
    'for x in [1, 2] { return x if C }',
    'for x in [1, 2] { for y in [3, 4] { if C { return [x, y] } } }; EMIT(0)',
    'for x in [1, 2] { EMIT(x); for y in [3, 4] { if C { return [x, y] } } }',
    'for x in z { return x }; EMIT(0)',
    'mut i = 0; while i < 2 { i += 1; for y in [3] { if C { return i } } }; EMIT(0)',
    'for x in [1, 2] { if C { break } } nobreak { return 5 }; EMIT(0); 7',
    'for x in [1, 2] { EMIT(x); if C { break } } nobreak { return 5 }; 7',
    'if C { for x in [1, 2] { return x } }; EMIT(0); 7',
    'for x in [1, 2] { { let q = x * 2; if C { return q } } }; EMIT(0); 7',
    'outer: for x in [1, 2] { for y in [3, 4] { if C { break outer }; EMIT(y) } }; EMIT(0); 7',
    'outer: for x in [1, 2] { for y in [3, 4] { if C { break outer } }; EMIT(x) }; EMIT(0); 7',
    'outer: for x in [1, 2] { for y in [3, 4] { if C { continue outer } }; EMIT(x) }; EMIT(0); 7',
    'outer: for x in [1, 2] { for y in [3] { if C { break outer } } } nobreak { EMIT(5) }; 7',
    'mut fs = []; for i in [1, 2, 3] { fs.push(|| i); if C && i == 2 { return fs.map(|f| f()) } }; EMIT(0); 7',
    'for x in [1, 2] { x = 5; return x if C }; EMIT(0); 7',
    'for x in [1, 2] { return x + "s" if C }; EMIT(0); 7',
    'for x in walked() { if C { return x } }; EMIT(0); log',
    'for x in walked() { EMIT(x); if C { break } }; log.push("after"); log',
    'outer: for w in [1] { for x in walked() { if C { break outer } }; EMIT(w) }; log.push("after"); log',
]
# `log` is what the scopes left on the way out, and after the body's end.
LEAVE = {ctx: t + 'print(log)\n' for ctx, t in without(SOLE, 'gen').items()}
LEAVE_PRELUDE = """mut log = []
class D {
  new(@n) {}
  __drop__() { log.push("drop {self.n}") }
}
fn walked(n = "g") { defer { log.push("closed {n}") }; yield 1; yield 2 }
fn one(a, b) { 1 }
"""
LEAVE_FORMS = [
    'let a = D("a"); let b = D("b"); EMIT(0); log.push("last")',
    'defer { log.push("deferred") }; let b = D("b"); let a = D("a"); EMIT(0); nil',
    'if true { let b = D("b"); let a = D("a"); EMIT(0) }; log.push("after")',
    'if true { let a = D("a"); { let b = D("b"); EMIT(0) }; log.push("mid") }; log.push("after")',
    'if C { 1 } else { let a = D("a"); EMIT(0) }; log.push("after")',
    'if let a = D("a"); C { EMIT(0) }; log.push("after")',
    'while let a = D("a"); C { EMIT(0); break }; log.push("after")',
    'if true { let (b, a) = (D("b"), D("a")); EMIT(0) }; log.push("after")',
    'if true { one(D("a"), EMIT(0)) }; log.push("after")',
    'if true { one(D("a"), EMIT(0)); log.push("next") }; log.push("after")',
    'if true { one(one(D("a"), EMIT(1)), one(D("b"), EMIT(2))); log.push("next") }; log.push("after")',
    'if true { let r = D(one(D("a"), EMIT(0))); log.push("next") }; log.push("after")',
    'if true { [D("a"), EMIT(0), D("b")]; log.push("next") }; log.push("after")',
    'if true { mut d = D("d"); one(d, EMIT(0)); d = nil; log.push("next") }; log.push("after")',
    'for i in [1, 2] { one(D("a{i}"), EMIT(i)); log.push("next {i}"); if C { break } }; log.push("after")',
    'let a = D("a"); EMIT(0); let b = D("b"); let a = D("{a.n}2"); log.push(a.n)',
    'if true { let a = D("a"); EMIT(0); if C { log.push(a.n) }; let a = D("a2"); log.push(a.n) }; log.push("after")',
    'for i in [1, 2] { let a = D("a{i}"); EMIT(i); if C { continue }; let a = D("b{i}"); log.push(a.n) }; log.push("after")',
    'mut a = D("a"); a = D("b"); EMIT(0); mut a = D("c"); a = D("d"); log.push(a.n)',
    'let (a, b) = (D("a"), D("b")); EMIT(0); let (b, a) = (D("c"), D("d")); log.push(a.n)',
    'if let a = D("a"), let a = D("{a.n}2"); true { EMIT(0); log.push(a.n) }; log.push("after")',
    'let a = D("a"); let f = || a.n; EMIT(0); let a = D("b"); log.push(f() + a.n)',
    'if true { let a = D("x"); let f = || a.n; log.push(f()) }; let a = D("a"); EMIT(0); let a = D("b"); log.push(a.n)',
    'class a { static d = D("a") }; EMIT(0); let a = 2; log.push("s")',
    'fn a() { 1 }; EMIT(0); let a = D("a"); let a = D("b"); log.push("s")',
    'let a = D("a"); let a = D("b"); EMIT(0); enum a { X }; log.push("s")',
    'C && (let a = D("a")); EMIT(0); let b = D("b"); let a = D("c"); log.push("end")',
    'let a = D("a"); EMIT(0); C && (let a = D("b")); let a = D("c"); log.push(a.n)',
    'if true { mut a = D("a"); EMIT(0); mut (a, b) = (D("a2"), D("b")); let f = fn () { b = 0 }; log.push("s") }; log.push("after")',
    'let x = D("x"); if true { let a = D("a"); EMIT(0); if C { return 5 } }; log.push("after")',
    'if true { let a = D("a"); EMIT(0); if C { return a } }; log.push("after")',
    'if true { let a = D("a"); EMIT(0); if C { throw "x" } }; log.push("after")',
    'defer { log.push("deferred") }; if true { let a = D("a"); EMIT(0); if C { return 5 } }; log.push("after")',
    'defer { log.push("deferred") }; if true { let a = D("a"); EMIT(0); if C { throw "x" } }; log.push("after")',
    'for i in [1, 2, 3] { let a = D("a{i}"); EMIT(i); if C && i == 2 { break } }; log.push("after")',
    'for i in [1, 2, 3] { let a = D("a{i}"); EMIT(i); if C && i == 2 { continue }; log.push("end {i}") }; log.push("after")',
    'outer: for i in [1, 2] { let a = D("a{i}"); for j in [1, 2] { let b = D("b{j}"); EMIT(j); if C { continue outer } } }; log.push("after")',
    'outer: for w in walked("o") { let a = D("a"); for x in walked("i") { let b = D("b"); EMIT(x); if C { break outer } } }; log.push("after")',
    'for x in walked() { EMIT(x); if C { break } }; log.push("after")',
    'defer { log.push("deferred") }; for x in walked() { EMIT(x); if C { return 5 } }; log.push("after")',
    'let it = walked(); for x in it { EMIT(x); if C { break } }; log.push("after {it.has_next()}")',
    'if true { mut a = D("a"); let f = fn () { a = D("b") }; EMIT(0); f() }; log.push("after")',
    'if true { let a = D("a"); let b = D("b"); let f = || b.n; EMIT(0); log.push(b.n) }; log.push("after")',
    'for i in [1, 2] { let a = D("a{i}"); let b = D("b{i}"); let f = || a.n; EMIT(0); log.push(f()) }; log.push("after")',
    'if true { let ab = D("ab"); let f = || ab.n; if true { let a = D("a"); let g = || a.n; EMIT(0); log.push(g()) }; log.push(f()) }',
    'mut f = nil; if true { let a = D("a"); f = || a.n; EMIT(0) }; log.push("after {f()}")',
    'let fs = []; for i in [1, 2] { let a = D("a{i}"); fs.push(|| a.n); EMIT(i) }; log.push("after {fs.map(|f| f())}")',
    'if true { let p = D("p"); mut a = D("a"); let f = fn () { a = nil }; if C { f() }; log.push("end") }; EMIT(0)',
    'try { throw D("a") } catch e { let f = fn () { e = nil }; if C { f() }; log.push("end") }; EMIT(0)',
    'if mut a = D("a"); true { let f = fn () { a = nil }; if C { f() }; log.push("end") }; EMIT(0)',
    'if mut a = D("a"), let p = D("p"); true { let f = fn () { a = nil }; log.push("end") }; EMIT(0)',
    'if true { mut (a, b) = (D("a"), D("b")); let f = fn () { b = nil }; if C { f() }; log.push("end") }; EMIT(0)',
    'if mut n = 1, let m = n; true { let f = fn () { n += 1 }; EMIT(0); f(); log.push([n, m]) }',
    'while mut n = 0, let m = n; n < 3 { let f = fn () { n += 1 }; EMIT(0); f(); log.push([n, m]) }',
    'if mut (n, m) = (1, 2); true { let f = fn () { n += m }; EMIT(0); f(); log.push(n) }',
    'if true { mut a = 0; mut b = 5; let f = fn () { a += 1 }; C && ((a, b) = (b, a)); f(); log.push([a, b]) }; EMIT(0)',
    'if true { mut a = 0; mut b = 5; let f = fn () { a += 1 }; EMIT(0); C && ({a, b} = {a: 1, b: 2}); f(); log.push([a, b]) }',
    'if true { mut n = 1; let f = fn () { n += 1; n }; let n = 10; log.push([f(), n]) }; EMIT(0)',
]
# The emit inside an expression or a header; its own value is nil.
PLACE_FORMS = [
    'match EMIT(1) { nil => EMIT(2), _ => EMIT(3) }; 7',
    'let v = match 1 { _ => { if C { return 9 }; EMIT(2) } }; v',
    'if EMIT(1) == z { EMIT(2) } else { EMIT(3) }; 7',
    'while EMIT(1) == z { EMIT(2); break }; 7',
    'if let q = EMIT(1); C { EMIT(q) }; 7',
    'for x in EMIT(1) ?? [1, 2] { EMIT(x) }; 7',
    '[EMIT(1), z, EMIT(2) ?? z]',
    '"{EMIT(1)} {z} {EMIT(2)}"',
    '{a: EMIT(1), b: [EMIT(2)]}',
    '1 / 0 / EMIT(3)',
    '2 < 1 < EMIT(3)',
    '1 < 2 < (EMIT(3) ?? 9) < EMIT(4)',
    '(C && EMIT(1)) ?? 7',
    '(C || EMIT(1)) ?? 7',
    '(C ? EMIT(1) : EMIT(2)) ?? 7',
    'mut n = z; n ??= EMIT(1) ?? 3; n',
    'mut n = 1; n += EMIT(1) ?? 3; n',
    'let {a: q} = {a: EMIT(1) ?? z}; q',
    'mut o = {f: 1}; o[EMIT(1) ?? "f"] = EMIT(2); o',
    '[3, 4][EMIT(1) ?? 1]',
    '[3, 4].map(|x| x + 1).push(EMIT(1)).size()',
    'pair(EMIT(1), *[EMIT(2)])',
    'pair(b: EMIT(1), a: EMIT(2) ?? 5)',
    'pair(EMIT(1), pair(EMIT(2), EMIT(3)))',
    'EMIT(1).nope',
    'z.nope(EMIT(1))',
    'throw EMIT(1) ?? "x"',
    'return EMIT(1) ?? 5',
    'try { return EMIT(1) ?? 5 } catch e { 3 }; 7',
    'try { if C { return 9 }; EMIT(1) } catch e { 3 }; 7',
    'for x in [1, 2] { try { if C { break }; EMIT(x) } catch e { 1 } }; 7',
    'outer: for x in [1, 2] { for y in [3, 4] { match x { _ => { if C { continue outer }; EMIT(y) } } } }; 7',
]
CONDS = ['z', '(z)', '((z))', '!z', 'z == 1']
VALUES = ['true', 'false', 'nil', '1', '"s"']

# What a `for` walks, and what it refuses.
ITER_PRELUDE = """class Counted {
  new(@n) {}
  iter() { Walk(0, self.n) }
}
class Walk {
  new(@i, @n) {}
  has_next() { self.i < self.n }
  next() { self.i = self.i + 1; self.i }
}
class Bare {
  new() {}
}
class OnlyStep {
  new() {}
  has_next() { false }
  next() { 1 }
}
class RetFive {
  new() {}
  iter() { 5 }
}
class RetBare {
  new() {}
  iter() { {a: 1} }
}
fn gen2() { yield 1; yield 2 }
"""
ITER_VALUES = [
    '[1, 2]', '(1, 2)', '"ab"', 'Set(1, 2)', '{a: 1}', '{}', '0..2', 'range(2)',
    'gen2()', 'Counted(2)', 'Bare()', 'OnlyStep()', '[1, 2].map(|x| x * 10)',
    'RetFive()', 'RetBare()', 'Tensor.zeros(2)', 'nil', '1', 'true', '1.5',
    'fn () { 1 }',
]

# Each EMIT has two answers (past the fifth, one), and a run is one way through
# them: the values it emitted and what it returned.
FORK = {
    'plain': """mut path__ = []; mut picks__ = []; fn plain_emit__(x) { let n = path__.size(); picks__.push(0) if n == picks__.size(); path__ = path__ + [x]; [2, false][picks__[n]] }
fn run(z) {
  {S}
}
mut ways__ = []
while true {
  path__ = []
  let v = try { run({Z}) } """ + CATCH + """
  ways__.push([path__, v])
  while picks__.size() > 0 && (picks__.size() > 5 || picks__[-1] == 1) { picks__.pop() }
  break if picks__.size() == 0
  picks__[-1] = 1
}
print(ways__)
""",
    'eff': """mut path__ = []; effect fn emit(x)
effect fn run(z) {
  {S}
}
print(handle { try { run({Z}) } """ + CATCH + """ } with emit(x, k) {
  let here = path__ + [x]
  mut ways = []
  for v in here.size() > 5 ? [2] : [2, false] {
    path__ = here
    ways += k(v)
  }
  ways
} with return(v) { [[path__, v]] })
""",
}
FORK_PRELUDE = """fn pair(a, b) { [a, b] }
fn all(*xs) { xs }
fn wrap(f) { || f() }
fn tapped(xs, f) { xs.iter().tap(|v| f(v)) }
"""
# What a fork has of its own: the variables, whatever reaches them, the
# literals half built and the place of each walk.
FORK_FORMS = [
    '[EMIT(1), EMIT(2)]',
    '(EMIT(1), [EMIT(2), 3], EMIT(4))',
    '{a: EMIT(1), b: {c: EMIT(2)}, 3: EMIT(3)}',
    '{...{a: EMIT(1)}, b: EMIT(2), ...{a: EMIT(3)}}',
    '[0, ...[EMIT(1)], ...[EMIT(2), 5], EMIT(3)]',
    '(0, ...[EMIT(1)], EMIT(2))',
    'all(EMIT(1), *[EMIT(2)], *[EMIT(3)])',
    'mut n = 0; let fs = [|| { n += 1; n }, EMIT(1)]; fs[0](); EMIT(n); [n, fs[1]]',
    'mut n = 0; let o = {f: || { n += 1; n }, v: EMIT(1)}; o.f(); EMIT(n); n',
    'mut n = 0; let f = || { n += 1; n }; EMIT(f()); EMIT(f()); [f(), n]',
    'mut n = 0; let f = wrap(|| { n += 1; n }); EMIT(f()); EMIT(f()); [f(), n]',
    'mut n = 0; let f = wrap(wrap(|| { n += 1; n })); EMIT(1); f(); EMIT(n); f(); n',
    'mut n = 0; fn mk() { fn b() { n += 1; n }; || b() }; let f = mk(); EMIT(1); f(); EMIT(n); f(); n',
    'mut n = 0; fn mk() { mut g = nil; let f = fn () { g() }; g = fn () { n += 1; n }; f }; let f = mk(); EMIT(1); f(); EMIT(n); f(); n',
    'mut n = 0; fn up(x: Long) { n += x }; fn up(x: String) { 0 }; EMIT(1); up(2); EMIT(n); up("s"); up(3); n',
    'mut n = 0; fn ev(x) { n += 1; od(x - 1) if x > 0 }; fn od(x) { n += 10; ev(x - 1) if x > 0 }; EMIT(1); ev(3); EMIT(n); od(2); n',
    'mut n = 0; let f = || || { n += 1; n }; let g = f(); EMIT(1); g(); EMIT(n); f()(); g(); n',
    'mut f = || 1; let g = || f(); EMIT(g()); f = || 2; EMIT(g()); let h = f; f = || h() + 1; [g(), f()]',
    'mut n = 0; for x in [1, 2] { let m = x; let f = || { n += m; m }; EMIT(x); f() }; n',
    'mut n = 0; for x in tapped([1, 2], |v| { n += v }) { EMIT(x + n) }; n',
    'mut n = 1; for x in [1, 2].iter().map(|v| v * n).filter(|v| v > 0) { n += 1; EMIT(x) }; n',
    'for x in "ab" { for (k, v) in {a: 1, b: 2} { EMIT("{x}{k}{v}"); break if z } }; 7',
    'for (i, x) in [5, 6].enumerate() { continue if EMIT(i); EMIT(x) }; 7',
    'mut i = 0; while i < 3 { i += 1; let j = i; let f = || j + i; break if !EMIT(f()); f() }; i',
    'mut s = "a"; s += "{EMIT(1)}-{EMIT(2)}"; s',
    'let (a, b) = (EMIT(1), EMIT(2)); mut c = a; let f = || { c = b; c }; EMIT(f()); [a, b, c]',
    'mut n = 0; try { n += 1; EMIT(n); n += 1; throw "x" if !EMIT(n) } catch e { n += 10; EMIT(n) }; n',
    'mut n = 0; { defer { n += 1 }; EMIT(n); n += 5 }; EMIT(n); n',
    'match EMIT(1) { 2 => { mut m = 1; let f = || { m += 1; m }; EMIT(2); f() }, _ => EMIT(3) }',
    'mut n = 0; effect fn up() { let v = EMIT(n); n += 1; [v, n] }; [up(), up(), n]',
    'mut n = 0; effect fn up(x) { EMIT(x); n += 1; fn(x - 1) if x > 0; n }; [up(1), n]',
    'mut n = 0; effect fn mk() { EMIT(1); mut m = 0; || { m += 1; n += m; m } }; let f = mk(); f(); EMIT(n); f(); EMIT(n); [f(), n]',
]

SWEEPS = [  # name, templates, statement forms, conditions, values of z, prelude
    ('body', BODY, BODY_FORMS, CONDS, VALUES, ''),
    ('tail', TAIL, TAIL_FORMS, CONDS, VALUES, ''),
    ('iter', BODY, ['for x in z { EMIT(x) }'], CONDS, ITER_VALUES, ITER_PRELUDE),
    ('sole', SOLE, BODY_FORMS, CONDS, VALUES, ''),
    ('exit', without(SOLE, 'gen'), EXIT_FORMS, ['z'], VALUES, EXIT_PRELUDE),
    ('leave', LEAVE, LEAVE_FORMS, ['z'], ['true', 'false'], LEAVE_PRELUDE),
    ('binding', SOLE, BINDING_FORMS, ['z'], VALUES, BINDING_PRELUDE),
    ('place', without(SOLE, 'gen'), PLACE_FORMS, ['z'], VALUES,
     'fn pair(a, b) { [a, b] }\n'),
    ('try', BODY, TRY_FORMS, CONDS, VALUES, ''),
    # Not what an Array the forks share, or a module's variable, is left at.
    ('fork', FORK,
     FORK_FORMS + [f for f in PLACE_FORMS + BINDING_FORMS
                   if not re.search(r'\.push\(|mtop|log|o\[|^throw', f)],
     ['z'], ['true', 'false'], FORK_PRELUDE + BINDING_PRELUDE),
]
if '--sweep' in sys.argv:
    only = sys.argv[sys.argv.index('--sweep') + 1].split(',')
    SWEEPS = [s for s in SWEEPS if s[0] in only]

def spell(stmt, ctx):
    """EMIT(x) -> the context's emitter applied to x."""
    out, i = '', 0
    while (j := stmt.find('EMIT(', i)) >= 0:
        out += stmt[i:j]
        depth, k = 0, j + 4
        while True:
            depth += {'(': 1, ')': -1}.get(stmt[k], 0)
            if depth == 0:
                break
            k += 1
        out += EMITS[ctx] + '(' + stmt[j + 5:k] + ')'
        i = k + 1
    return out + stmt[i:]


def cases():
    """(sweep, label, {context: program}) for every distinct case."""
    for sweep, templates, forms, conds, values, prelude in SWEEPS:
        # A form no condition is written in is one statement, not one per
        # condition; one two conditions spell alike is the first's.
        stmts = dict.fromkeys(f.replace('C', c)
                              for f, c in itertools.product(forms, conds))
        for stmt, val in itertools.product(stmts, values):
            yield (sweep, f'{sweep} {stmt!r} z={val}',
                   {ctx: prelude + t.replace('{S}', spell(stmt, ctx))
                                    .replace('{Z}', val)
                    for ctx, t in templates.items()})


def run(src):
    """All the program printed, on one line, or why it printed nothing."""
    with tempfile.NamedTemporaryFile('w', suffix='.cul', delete=False) as f:
        f.write(src)
        path = f.name
    try:
        r = subprocess.run([CUL, ENGINE, path], capture_output=True, text=True,
                           timeout=TIMEOUT)
        out = (r.stdout + r.stderr).strip()
        # The binary names the file by its real path (/private/tmp on macOS).
        for p in (os.path.realpath(path), path):
            out = out.replace(p, '<file>')
        # An error's report shows its line of code, which is where the three
        # programs differ by construction; the position above it is compared.
        out = re.sub(r'(\n  at <file>:[^\n]*)\n +\d+ \| [^\n]*\n +\| +\^(?=\n|$)',
                     r'\1', out)
        return ' | '.join(out.splitlines()) or f'<no output, rc={r.returncode}>'
    except subprocess.TimeoutExpired:
        return '<timeout>'
    finally:
        os.unlink(path)


def main():
    jobs = list(cases())
    live = set()
    diffs = []
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        futures = [{ctx: pool.submit(run, src) for ctx, src in progs.items()}
                   for *_, progs in jobs]
        for (sweep, label, _), futs in zip(jobs, futures):
            got = {ctx: f.result() for ctx, f in futs.items()}
            if all(o.startswith('[') for o in got.values()):
                live.add(sweep)
            if len(set(got.values())) > 1 or any(o.startswith('<')
                                                 for o in got.values()):
                diffs.append(f'  {label}\n' + ''.join(
                    f'    {ctx:5}: {out}\n' for ctx, out in got.items()))
    if diffs:
        print(f'lowering-diff FAIL: {len(diffs)} of {len(jobs)} cases differ '
              f'({ENGINE})', file=sys.stderr)
        sys.stderr.write(''.join(diffs))
        return 1
    dead = [sweep for sweep, *_ in SWEEPS if sweep not in live]
    if dead:
        print(f'lowering-diff FAIL: no case of {", ".join(dead)} ran to a value '
              f'in every context ({ENGINE})', file=sys.stderr)
        return 1
    print(f'lowering-diff OK ({len(jobs)} cases, {ENGINE})')
    return 0


sys.exit(main())
