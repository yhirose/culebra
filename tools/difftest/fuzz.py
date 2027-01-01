#!/usr/bin/env python3
"""Hold the engines to each other over random programs, and shrink what differs.

gen.cul sweeps one construct at a time; this composes them: a variable whose
type changes inside a loop, a `defer` under a `break`, a generator abandoned
half way, a resumed effect, an instance whose last reference goes in a `catch`.
Some run one loop, or call one function, hundreds of times over.
Every program runs on the executor (`--vm`), which the others are held to:

  faststart  --jit-faststart, every program
  jit        --jit, the seeds --jit-every divides (an optimized compile costs
             several of the fast ones)
  aot        the executable `culebra build` makes, the seeds --aot-every
             divides. Needs the runtime archive in the binary, which
             build-dev/ leaves out: pass --aot-every 0 there
  stress     --vm collecting on every allocation, the seeds --stress-every
             divides
  wrapped    --vm on the same program with a call of the identity function
             around some of its numbers, the seeds --wrap-every divides. Both
             engines run one compiler's bytecode, so a wrong answer of the
             compiler's is the same on both; this is what can see it. The
             positions in the errors move and are left out.
  unmarked   --vm on the same program with its effect fns made plain ones, where
             every clause is one that needs no continuation: the two then mean
             the same, and only one of them keeps its frame apart from the
             stack. The seeds --unmark-every divides

Not a gate: nothing runs this on its own. What it finds becomes a test in
tests/, in the shrunk form.

Usage: fuzz.py <culebra> <out-dir> [--programs N | --seconds T] [--seed S] ...

A program is its seed: this runs those of seeds S, S+1, ..., --jobs at a time.
One program of each kind of difference (the 8 most frequent; the rest are
listed by seed) is shrunk and left in <out-dir> as p<seed>.cul with
p<seed>.diff beside it. `--seed <seed> --programs 1` runs one
again, and `--print` writes it out. Exits 1 when something differs, and 2 when
the programs did not run.
"""
import os
import re
import sys
import tempfile

import fuzz_core
from fuzz_core import Arm

# What the programs are written against. `log` keeps the order of everything
# observable, `__drop__` included, and is printed at the end; a long loop prints
# what each round of it logged, which would make the next ones slow.
HEAD = """let log = []
mut forks = 0
class P {
  new(@x, @y) {}
  sum() { @x + @y }
  bump(k) { @x += k
    self }
  get twin() { P(@y, @x) }
  __add__(o) { P(@x + o.x, @y + o.y) }
  __neg__() { P(-@x, -@y) }
  __matmul__(o) { @x * o.x }
  __index__(i) { i == 0 ? @x : @y }
  __call__(k) { @x + k }
  __eq__(o) { o is P && @x == o.x }
}
class W {
  n = 4
  new(@k) {}
  static of(k) { W(k) }
  up(by = 1) { @n += by
    @k = @n
    self }
}
enum E { One(Any), Two(Any, Any), None }
class D {
  new(@tag) {}
  __drop__() { log.push("drop {self.tag}") }
}
fn flush(from) {
  for line in log[from..] { println(line) }
  while log.size() > from { log.pop() }
}
@value
class V {
  new(@x: Float, @y: Float) {}
  scale(k: Float) { V(@x * k, @y * k) }
  len() { @x * @x + @y }
}
class Holder {
  v: V
  seen = []
  new(@v: V) {}
  move(k: Float) { @v = @v.scale(k)
    @seen.push(@v.x)
    @v.x + @v.y }
  run(n) {
    for i in 0..n { @v = V(@v.y, @v.x + 1.0) }
    @v.len()
  }
}
effect fn ask(v)
fn id(v) { v }
fn show(v) { "{type_of(v)}:{v}" }
fn why(e) {
  match e {
    {kind, message, line, col} => "!{kind}|{message}|{line}|{col}",
    _ => "thrown {show(e)}",
  }
}
fn pick(c, a, b) { c ? a : b }
fn twice(f, v) { f(f(v)) }
fn total(p, q, *, scale = 1) { (p + q) * scale }
fn typed(n: Long) -> Long { n + 1 }
fn rest(p, *more) { [p, more.size(), ...more] }
fn many(a) { [a, ...__ARGS__] }
fn sort_of(n: Long) { "long" }
fn sort_of(n: Float) { "float" }
fn sort_of(s: String) { "string" }
fn down(n, f) { n <= 0 ? f(0) : f(n) + down(n - 1, f) }
fn count(n) {
  defer { log.push("count closed") }
  mut i = 0
  while i < n {
    yield i
    i += 1
  }
}
"""

NUMS = ["0", "1", "2", "-1", "3", "7", "0.5", "1.5", "-2.5", "2.0", "0.0", "64", "4294967296",
        "9223372036854775807", "1e300"]
FLOATS = ["1.0", "0.5", "2.0", "-1.5", "0.0", "1e300"]
OTHERS = ["nil", "true", "false", "'ab'", "''", "[1, 2]", "[]", "{mut z: 1}", "(1, 2.5)", "P(1, 2.5)",
          "V(1.0, 2.5)", "D('t')", "E.One(3)", "E.Two(1, 0.5)", "E.None", "W(2)", "Set(1, 2)", "0..3"]
ARITH = ["+", "-", "*", "/", "%", "**"]
BITS = ["&", "|", "^", "<<", ">>", ">>>"]
TYPES = ["Long", "Float", "String", "P", "V", "Long | Float", "Array", "Nil", "Long?"]
CMP = ["<", "<=", ">", ">=", "==", "!="]

# Around a number the `wrapped` arm passes through id(); never in a program.
OPEN, CLOSE = "\u27e6", "\u27e7"
# Ends a program with a clause that needs its continuation captured.
CAPTURES = "# captures\n"


class Scope:
    """The names a statement may use, and where it stands.

    nums hold a number whatever happens; anys may hold anything. Two names are
    only ever combined when both are nums, so nothing grows by doubling."""

    def __init__(self, **kw):
        self.nums, self.set_nums, self.anys, self.set_anys, self.vals = [], [], [], [], []
        self.lists = []
        self.loops, self.in_loop, self.yields = [], False, False
        self.effect = False  # in an `effect fn` body, where a `perform` may stand
        # Put before what may end a long loop, so that it mostly runs on.
        self.late = ""
        self.__dict__.update(kw)

    def inner(self, **kw):
        copied = {k: list(v) if isinstance(v, list) else v for k, v in self.__dict__.items()}
        return Scope(**{**copied, **kw})

    def closure(self):
        """Inside another function: the names stay, the loops around it do not."""
        return self.inner(loops=[], in_loop=False, yields=False, effect=False)


class Writer:
    DEEP = 3  # statements nest this far

    def __init__(self, c):
        self.c, self.n = c, 0
        self.left = 16  # statements that may still nest
        self.long = False  # whether the program has its one long loop
        self.functions = []
        self.captures = False  # whether a clause keeps its continuation

    def fresh(self, p):
        self.n += 1
        return f"{p}{self.n}"

    # --- expressions ------------------------------------------------------
    # Every one is an atom or is bracketed, so it goes anywhere.
    def num(self, s, d=0):
        e = self.plain_num(s, d)
        return f"{OPEN}{e}{CLOSE}" if d and self.c.below(4) == 3 else e

    def plain_num(self, s, d):
        c, d1 = self.c, d + 1
        k = c.below(20) if d < 2 else c.below(2)
        if k == 0:
            return c.choice(NUMS)
        if k == 1:
            return c.choice(s.nums) if s.nums else "1"
        if k <= 5:
            return f"({self.num(s, d1)} {c.choice(['+', '-', '*'])} {self.num(s, d1)})"
        if k == 6:
            return f"pick({self.cond(s, d1)}, {self.num(s, d1)}, {self.num(s, d1)})"
        if k == 7:
            return f"total({self.num(s, d1)}, {self.num(s, d1)}, scale: {self.num(s, d1)})"
        if k == 8:
            return f"P({self.num(s, d1)}, {self.num(s, d1)}).{c.choice(['x', 'sum()', 'twin.x', 'bump(1).x'])}"
        if k == 9:
            q = self.fresh("q")
            return f"twice(|{q}| {q} {c.choice(['+', '-', '*'])} {self.num(s, d1)}, {self.num(s, d1)})"
        if k == 10:
            return f"({self.cond(s, d1)} ? {self.num(s, d1)} : {self.num(s, d1)})"
        if k == 11:
            return f"{self.val(s, d1)}.{c.choice(['x', 'y', 'len()'])}"
        if k == 12 and s.vals:
            return f"{c.choice(s.vals)}.{c.choice(['x', 'y', 'len()'])}"
        if k == 13:
            q = self.fresh("q")
            return f"down({c.below(4)}, |{q}| {q} * {self.num(s, d1)})"
        if k == 14:
            return f"count({c.below(4)}).reduce({self.num(s, d1)}, |x, y| x {c.choice(['+', '-'])} y)"
        if k == 15:
            return f"(-({self.num(s, d1)}))"
        if k == 16:
            return f"W.of({self.num(s, d1)}).up({c.choice(['', self.num(s, d1)])}).{c.choice(['n', 'k'])}"
        if k == 17:
            use = c.choice(["move(2.0)", "run(3)", "v.x", "v.scale(0.5).y"])
            return f"Holder({self.val(s, d1)}).{use}"
        if k == 18:
            return f"(P({self.num(s, d1)}, 2) @ P({self.num(s, d1)}, 1))"
        return f"id({self.num(s, d1)})"

    def val(self, s, d=0):
        """A `V`: the class whose instances may live unboxed."""
        c = self.c
        if s.vals and c.below(2):
            return c.choice(s.vals)
        v = f"V({c.choice(FLOATS)}, {c.choice(FLOATS)})"
        return f"{v}.scale({c.choice(FLOATS)})" if d < 2 and c.below(3) == 2 else v

    def cond(self, s, d=0):
        c = self.c
        k = c.below(6)
        if k <= 3 or d > 2:
            return f"({self.num(s, d + 1)} {c.choice(CMP)} {self.num(s, d + 1)})"
        if k == 4:
            return f"({self.cond(s, d + 1)} {c.choice(['&&', '||'])} {self.cond(s, d + 1)})"
        return f"(!{self.cond(s, d + 1)})"

    def literal(self):
        return self.c.choice(NUMS if self.c.below(2) == 0 else OTHERS)

    def any(self, s, d=0):
        """Anything; may throw, which a `try` or the call's own report shows."""
        c, d1 = self.c, d + 1
        k = c.below(29) if d < 2 else c.below(3)
        names = s.anys or s.nums or ["1"]
        if k == 0:
            return self.literal()
        if k == 1:
            return c.choice(names)
        if k <= 4:
            return self.num(s, d1)
        if k == 5:
            return f"({c.choice(names)} {c.choice(ARITH + CMP + BITS)} {self.literal()})"
        if k == 6:
            return f"{c.choice(names)}[{c.choice(['0', '1', '-1', '5', "'z'"])}]"
        if k == 7:
            return f"{c.choice(names)}.{c.choice(['x', 'size()', 'sum()', 'z', 'to_string()', 'twin', 'len()'])}"
        if k == 8:
            m = self.fresh("m")
            return (f"match {c.choice(names)} {{ ..0 => {self.any(s, d1)}, {m}: Long if {m} > {self.num(s, d1)} => "
                    f"{self.any(s, d1)}, {m}: Float => {m}, [{m}, ...{m}t] => {m}, ({m}, _) => {m}, P => "
                    f"{self.literal()}, {{z}} => z, _ => {self.any(s, d1)} }}")
        if k == 9:
            e = self.fresh("e")
            return f"(try {{ {self.any(s, d1)} }} catch {e} {{ why({e}) }})"
        if k == 10:
            q = self.fresh("q")
            tail = c.choice([".collect()", ".take(2).collect()", ".to_set()"])
            return f"count({c.below(5)}).map(|{q}| {q} * {self.num(s, d1)}){tail}"
        if k == 11:
            return f"({c.choice(names)} ?? {self.any(s, d1)})"
        if k == 12:
            return f"sort_of({c.choice(names)})"
        if k == 13:
            return f"typed({self.any(s, d1)})"
        if k == 14:
            return f"[{self.any(s, d1)}, {self.num(s, d1)}]"
        if k == 15:
            return f"({self.num(s, d1)} {c.choice(['/', '%'] + BITS)} {self.num(s, d1)})"
        if k == 16 and s.lists:
            return f"{c.choice(s.lists)}{c.choice(['.size()', '.pop()', '[0]', '.reversed()', '.sum()', '.last()'])}"
        if k == 17 and self.functions:
            return self.call(self.c.choice(self.functions), s, d1)
        if k == 18:
            return f"\"{{{self.num(s, d1)}}}-{{{c.choice(names)}}}\""
        if k == 19:
            return f"({c.choice(names)} {c.choice(['is', '!is'])} {c.choice(TYPES)})"
        if k == 20:
            xs = c.choice(s.lists or ["[1, 2.5]", "(1, 'b')"])
            return c.choice([f"[...{xs}, {self.num(s, d1)}]", f"(...{xs}, {self.num(s, d1)})",
                             f"rest({self.num(s, d1)}, *{xs})", f"many(*{xs})"])
        if k == 21:
            return f"{{...{c.choice(['{mut z: 1, y: 2}', *names])}, mut z: {self.any(s, d1)}}}"
        if k == 22:
            return f"\"{{{c.choice(names)}:{c.choice(['>6', '.2', '<4', '05'])}}}\""
        if k == 23:
            return f"({c.choice(['~', '-', '!'])}{c.choice(names)})"
        if k == 24:
            return f"({c.choice(names)}?.{c.choice(['x', 'z', 'size()', 'twin.y'])} ?? {self.any(s, d1)})"
        if k == 25:
            m = self.fresh("m")
            return (f"match {c.choice(['E.One(1.5)', 'E.Two(2, 3)', *names])} {{ One({m}) => {m}, "
                    f"Two({m}, {m}b) => [{m}, {m}b], None => {self.num(s, d1)}, _ => {self.any(s, d1)} }}")
        if k == 26:
            return f"{c.choice(names)}({self.num(s, d1)})"
        if k == 27:
            return f"({c.choice(names)}!!)"
        return f"id({self.any(s, d1)})"

    def call(self, f, s, d):
        name, kind = f
        e = f"{name}({self.any(s, d + 1)}, {self.any(s, d + 1)})"
        if kind == "generator":
            return f"{e}{self.c.choice(['.collect()', '.take(1).collect()', '.count()'])}"
        if kind == "effect":
            v = self.fresh("v")
            clauses = [
                f"k({v})",  # the tail call: no continuation is captured
                f"{v}",  # never resumed
                f"log.push('asked')\n    k({v} + 1)",
                f"let {v}r = k({v})\n    [{v}r]",  # resumed, then more to do
                f"forks += 1\n    forks < 7 ? [k({v}), k(2)] : [k({v})]",
            ]
            clause = self.c.choice(clauses)
            self.captures |= clause in clauses[3:]
            return f"(handle {{ {e} }} with ask({v}, k) {{\n    {clause}\n  }})"
        return e

    # --- statements -------------------------------------------------------
    def block(self, s, ind, depth, lo=1, hi=4):
        s, out = s.inner(), []
        for _ in range(self.c.randint(lo, hi)):
            out += self.statement(s, ind, depth)
        return out

    def braced(self, head, s, ind, depth, hi=4):
        pad = "  " * ind
        return [f"{pad}{head} {{", *self.block(s, ind + 1, depth + 1, 1, hi), f"{pad}}}"]

    def then(self, lines, head, ind, body):
        """The block after `lines`, its head on their closing brace."""
        lines[-1] += f" {head} {{"
        lines += [*body, "  " * ind + "}"]

    def statement(self, s, ind, depth):
        c, pad = self.c, "  " * ind
        self.left -= 1
        flat = ["say", "let_num", "let_any", "set_num", "set_any", "say_any", "defer", "leave", "let_val",
                "let_list", "use_list", "swap", "return_", "throw", "let_drop", "field", "unpack",
                "keep_val", "suspend", "suspend"]
        nested = ["for_", "for_", "while_", "if_", "if_", "try_", "try_", "closure", "scope", "for_values", "long_loop"]
        if depth >= self.DEEP or self.left < 0:
            nested = []
        lines = getattr(self, c.choice(flat + nested))(s, ind, depth)
        return lines if lines else [f"{pad}log.push(show({self.num(s)}))"]

    def one(self, ind, text):
        return ["  " * ind + text]

    def say(self, s, ind, depth):
        return self.one(ind, f"log.push(show({self.num(s)}))")

    def say_any(self, s, ind, depth):
        return self.one(ind, f"log.push(show({self.any(s)}))")

    def let_num(self, s, ind, depth):
        v = self.fresh("n")
        line = self.one(ind, f"mut {v} = {self.num(s)}")
        s.nums.append(v)
        s.set_nums.append(v)
        return line

    def let_any(self, s, ind, depth):
        v = self.fresh("d")
        line = self.one(ind, f"mut {v} = {self.any(s)}")
        s.anys.append(v)
        s.set_anys.append(v)
        return line

    def let_val(self, s, ind, depth):
        v = self.fresh("v")
        line = self.one(ind, f"mut {v} = {self.val(s)}")
        s.vals.append(v)
        return line

    def let_list(self, s, ind, depth):
        v = self.fresh("l")
        line = self.one(ind, f"let {v} = [{self.num(s)}, {self.literal()}]")
        s.lists.append(v)
        return line

    def let_drop(self, s, ind, depth):
        v = self.fresh("r")
        return self.one(ind, f"mut {v} = D('{v}')") + \
            (self.one(ind, f"{v} = {self.literal()}") if self.c.below(2) else [])

    def set_num(self, s, ind, depth):
        if s.vals and self.c.below(3) == 2:
            v = self.c.choice(s.vals)
            return self.one(ind, f"{v} = {self.val(s)}")
        if s.set_nums:
            return self.one(ind, f"{self.c.choice(s.set_nums)} {self.c.choice(['=', '+=', '-=', '*='])} {self.num(s)}")

    def set_any(self, s, ind, depth):
        if s.anys and self.c.below(12) == 11:
            return self.one(ind, f"{self.c.choice(s.anys)} = {self.literal()}")  # may be immutable
        if s.set_anys:
            v, k = self.c.choice(s.set_anys), self.c.below(5)
            if k == 3:
                return self.one(ind, f"{v} ??= {self.any(s)}")
            if k == 4:
                return self.one(ind, f"{v} {self.c.choice(['+=', '-=', '*=', '/='])} {self.literal()}")
            return self.one(ind, f"{v} = {self.any(s)}")

    def use_list(self, s, ind, depth):
        if s.lists:
            v = self.c.choice(s.lists)
            return self.one(ind, self.c.choice([
                f"{v}.push({self.num(s)})", f"{v}[0] = {self.num(s)}", f"{v}[1] = {self.literal()}",
                f"log.push(show({v}))", f"{v}[0] += {self.num(s)}"]))

    def swap(self, s, ind, depth):
        if len(s.set_nums) > 1:
            a, b = self.c.sample(s.set_nums, 2)
            return self.one(ind, f"({a}, {b}) = ({b}, {self.num(s)})")

    def unpack(self, s, ind, depth):
        a, b = self.fresh("u"), self.fresh("u")
        s.anys += [a, b]
        return self.one(ind, self.c.choice([
            f"let [{a}, ...{b}] = {self.c.choice(s.lists or ['[1, 2, 3]'])}",
            f"let ({a}, {b}) = ({self.any(s.inner(anys=s.anys[:-2]))}, {self.num(s)})",
            f"let {{z: {a}, ...{b}}} = {{z: {self.num(s)}, y: 2}}"]))

    def keep_val(self, s, ind, depth):
        """A `V` in places that hold anything, and taken out again."""
        o, v = self.fresh("o"), self.fresh("v")
        lines = self.one(ind, f"let {o} = {self.c.choice(['{{mut x: {}}}', 'P({}, 2)', '[{}, 1]', 'Holder({})']).format(self.val(s))}")
        at = "[0]" if lines[0].endswith("]") else ".v" if "= Holder" in lines[0] else ".x"
        lines += self.one(ind, f"{o}{at} = {self.val(s)}") if self.c.below(2) else []
        lines += self.one(ind, f"mut {v} = {o}{at}")
        s.vals.append(v)
        return lines

    def field(self, s, ind, depth):
        v = self.fresh("o")
        return self.one(ind, f"let {v} = {self.c.choice(['P(1, 2.5)', '{mut x: 1, mut y: 2}'])}") + \
            self.one(ind, f"{v}.x {self.c.choice(['=', '+=', '*='])} {self.num(s)}") + \
            self.one(ind, f"log.push(show({v}))")

    def defer(self, s, ind, depth):
        return self.one(ind, f"defer {{ log.push(\"deferred {{{self.num(s)}}}\") }}")

    def leave(self, s, ind, depth):
        if s.in_loop:
            to = self.c.choice(["", *s.loops])
            return self.one(ind, f"if {s.late}{self.cond(s)} {{ {self.c.choice(['break', 'continue'])} {to}".rstrip() + " }")

    def return_(self, s, ind, depth):
        value = "" if s.yields else " " + self.any(s)
        return self.one(ind, f"if {s.late}{self.cond(s)} {{ return{value} }}")

    def throw(self, s, ind, depth):
        what = self.c.choice(["'thrown'", "P(1, 2)", "D('thrown')", self.num(s)])
        return self.one(ind, f"if {s.late}{self.cond(s)} {{ throw {what} }}")

    def suspend(self, s, ind, depth):
        if s.yields:
            return self.one(ind, f"yield {self.any(s)}")
        if s.effect:
            v = self.fresh("n")
            effects = [f for f, kind in self.functions if kind == "effect"]
            if effects and self.c.below(3) == 2:
                return self.one(ind, f"{self.c.choice(effects)}({self.num(s)}, {self.num(s)})")
            line = self.one(ind, f"let {v} = perform ask({self.num(s)})")
            s.anys.append(v)
            return line

    def loop(self, head, s, ind, depth, nums, before=(), anys=(), **kw):
        c, pad = self.c, "  " * ind
        label = self.fresh("at") if c.below(3) == 2 else ""
        inner = s.inner(in_loop=True, **kw)
        inner.nums += nums
        inner.anys += anys
        if label:
            inner.loops.append(label)
            head = f"{label}: {head}"
        lines = [f"{pad}{head} {{", *before, *self.block(inner, ind + 1, depth + 1), f"{pad}}}"]
        if c.below(5) == 4:
            self.then(lines, "nobreak", ind, self.block(s, ind + 1, self.DEEP, 1, 2))
        return lines

    def for_(self, s, ind, depth):
        i = self.fresh("i")
        over = self.c.choice(["0..{}", "0..={}", "1..{} by 2", "{}..0 by -1"]).format(self.c.randint(1, 4))
        return self.loop(f"for {i} in {over}", s, ind, depth, [i])

    def for_values(self, s, ind, depth):
        i = self.fresh("x")
        generators = [f for f, kind in self.functions if kind == "generator"]
        over = self.c.choice(["[1, 2.5, 3]", "count(3)", "(4, 'z')", "Set(1, 2)",
                              *(f"{f}(1, 2)" for f in generators)])
        return self.loop(f"for {i} in {over}", s, ind, depth, [], anys=[i])

    def while_(self, s, ind, depth):
        i, pad = self.fresh("w"), "  " * ind
        return [f"{pad}mut {i} = 0"] + self.loop(
            f"while {i} < {self.c.randint(1, 4)}", s, ind, depth, [i], [f"{pad}  {i} += 1"])

    def long_loop(self, s, ind, depth):
        """Only numbers and a `V` go from one round to the next, so a round
        costs what the one before it did."""
        if self.long:
            return None
        self.long = True
        i, mark, pad = self.fresh("i"), self.fresh("m"), "  " * ind
        # A handler may resume in the middle of its clause, which nests a round
        # in the one before it.
        rounds = self.c.choice([2, 50, 50] if s.effect else [2, 200, 1000, 200, 1000])
        s = s.inner(set_anys=[], lists=[])
        before, late = [f"{pad}  flush({mark})"], f"{i} >= {rounds // 2} && "
        if self.c.below(2):
            lines = self.loop(f"for {i} in 0..{rounds}", s, ind, depth, [i], before, late=late)
        else:
            lines = [f"{pad}mut {i} = 0"] + self.loop(
                f"while {i} < {rounds}", s, ind, depth, [i], [*before, f"{pad}  {i} += 1"], late=late)
        return [f"{pad}let {mark} = log.size()", *lines, f"{pad}flush({mark})"]

    def if_(self, s, ind, depth):
        lines = self.braced(f"if {self.cond(s)}", s, ind, depth)
        if self.c.below(2):
            self.then(lines, "else", ind, self.block(s, ind + 1, depth + 1))
        return lines

    def scope(self, s, ind, depth):
        return self.braced("if true", s, ind, depth)

    def try_(self, s, ind, depth):
        e, pad = self.fresh("e"), "  " * ind
        lines = self.braced("try", s, ind, depth)
        if self.c.below(3) == 2:
            self.then(lines, f"catch {e}: {self.c.choice(['TypeError', 'P', 'String', 'D'])}", ind,
                      [f"{pad}  log.push(\"typed \" + why({e}))"])
            if self.c.below(3) == 2:
                return lines  # what it does not name goes on
        self.then(lines, f"catch {e}", ind,
                  [f"{pad}  log.push(why({e}))", *self.block(s, ind + 1, depth + 1, 0, 2)])
        return lines

    def closure(self, s, ind, depth):
        g, pad = self.fresh("g"), "  " * ind
        inner = s.closure()
        return [f"{pad}let {g} = fn () {{", *self.block(inner, ind + 1, depth + 1), f"{pad}  {self.any(inner)}",
                f"{pad}}}", *(self.one(ind, f"log.push(show({g}()))") * self.c.randint(1, 2))]

    # --- programs ---------------------------------------------------------
    def function(self):
        kind = self.c.choice(["plain", "plain", "generator", "effect"])
        f, s = self.fresh("f"), Scope(anys=["a", "b"], yields=kind == "generator",
                                          effect=kind == "effect")
        body = self.block(s, 1, 0, 1, 7)
        if kind == "generator":
            body.append(f"  yield {self.any(s)}")
        else:
            body.append(f"  {self.any(s)}")
        self.functions.append((f, kind))
        return ("effect " if kind == "effect" else "") + f"fn {f}(a, b) {{\n" + "\n".join(body) + "\n}\n"

    def program(self):
        text, calls = HEAD, []
        for _ in range(self.c.randint(1, 3)):
            text += self.function()
            for _ in range(self.c.randint(1, 2)):
                e, i, mark = self.fresh("e"), self.fresh("i"), self.fresh("m")
                often = not self.long and self.c.below(4) == 3
                s = Scope(nums=[i], anys=[i, f"[{i}, 1.5, 'z', nil][{i} % 4]"]) if often else Scope()
                line = (f"log.push(try {{ show({self.call(self.functions[-1], s, 1)}) }} "
                        f"catch {e} {{ why({e}) }})")
                if often:
                    self.long = True
                    line = (f"let {mark} = log.size()\nfor {i} in 0..{self.c.choice([2, 300, 300])} {{\n  flush({mark})\n  {line}\n}}\n"
                            f"flush({mark})")
                calls.append(line)
        return text + "\n".join(calls) + "\nfor line in log { println(line) }\nprintln('end')\n"


class Mixed:
    def __init__(self, a):
        self.a = a

    def generate(self, choices):
        w = Writer(choices)
        text = w.program()
        return text + CAPTURES if w.captures else text

    def arms(self, text, seed):
        plain = text.replace(OPEN, "").replace(CLOSE, "")
        due = lambda every: every and seed % every == 0
        unplaced = lambda out: re.sub(r"\|\d+\|\d+", "", out)
        yield Arm("vm", plain, ["--vm"])
        yield Arm("faststart", plain, ["--jit-faststart"])
        if due(self.a.jit_every):
            yield Arm("jit", plain, ["--jit"])
        if due(self.a.aot_every):
            yield Arm("aot", plain, built=True)
        if due(self.a.stress_every):
            yield Arm("stress", plain, ["--vm"], env={"CULEBRA_GC_STRESS": "1"})
        if due(self.a.wrap_every):
            yield Arm("wrapped", text.replace(OPEN, "id(").replace(CLOSE, ")"), ["--vm"],
                      seen=unplaced, reference_seen=unplaced)
        if due(self.a.unmark_every) and CAPTURES not in text:
            yield Arm("unmarked", re.sub(r"effect (fn f\d)", r"       \1", plain), ["--vm"])


if __name__ == "__main__":
    ap = fuzz_core.arguments(__doc__, programs=500)
    ap.add_argument("--jit-every", type=int, default=5)
    ap.add_argument("--aot-every", type=int, default=10)
    ap.add_argument("--stress-every", type=int, default=5)
    ap.add_argument("--wrap-every", type=int, default=1)
    ap.add_argument("--unmark-every", type=int, default=1)
    args = ap.parse_args()
    if args.aot_every and not args.print:
        os.makedirs(args.outdir, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.outdir) as work:
            out, code = fuzz_core.run(args.binary, Arm("aot", "println('end')\n", built=True),
                                      os.path.join(work, "probe.cul"), fuzz_core.ARM_LIMIT)
        if code != 0:
            print(f"FAIL: cannot build ahead of time (--aot-every 0 goes without):\n{out}", file=sys.stderr)
            sys.exit(2)
    sys.exit(fuzz_core.main(Mixed(args), args))
