"""Random programs, compared and shrunk: what fuzz.py and value_twin.py share.

A program is the list of choices its grammar drew (`Choices`). Shrinking edits
that list and generates again, so every candidate is a program the grammar can
write and no grammar needs a shrinker of its own. A grammar puts its simplest
alternative first: a smaller choice is a simpler program, and a list that ends
early goes on with zeros.

A grammar is an object with
    generate(choices) -> text
    arms(text, seed)  -> [Arm, ...]   the reference first; an arm says how the
                                      text is run and what of its output counts
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

# A program that takes this long is counted apart: on the reference it says
# nothing, on another arm it is a finding (`timeout`).
REFERENCE_LIMIT = 10
ARM_LIMIT = 60
# More of the programs refused than this, and the grammar is what is broken.
MAX_REFUSED = 0.05
# Different findings shrunk in one run; the rest are listed by their seeds.
MAX_SHRUNK = 8


class Choices:
    """Replays `prefix`; past its end draws from `rng`, or 0 without one."""

    def __init__(self, prefix=(), rng=None):
        self.prefix, self.rng, self.log = list(prefix), rng, []

    def below(self, n):
        i = len(self.log)
        if i < len(self.prefix):
            v = self.prefix[i] % n
        else:
            v = self.rng.randrange(n) if self.rng else 0
        self.log.append(v)
        return v

    def choice(self, xs):
        return xs[self.below(len(xs))]

    def randint(self, lo, hi):
        return lo + self.below(hi - lo + 1)

    def random(self):
        return self.below(1000) / 1000

    def choices(self, xs, weights):
        at = self.below(sum(weights))
        for x, w in zip(xs, weights):
            if at < w:
                return [x]
            at -= w

    def sample(self, xs, k):
        rest = list(xs)
        return [rest.pop(self.below(len(rest))) for _ in range(k)]

    def shuffle(self, xs):
        xs[:] = self.sample(xs, len(xs))


class Arm:
    """One way to run a program: by the binary, or `built`, as the executable
    it makes of it. `seen` maps the output to what is compared."""

    def __init__(self, name, text, flags=(), env=None, seen=None, reference_seen=None, built=False):
        self.name, self.text, self.flags, self.built = name, text, list(flags), built
        self.env = env or {}
        same = lambda out: out
        self.seen = seen or same
        # what of the reference's output this arm is held to
        self.reference_seen = reference_seen or same


def run(binary, arm, path, limit):
    with open(path, "w") as f:
        f.write(arm.text)
    # The compiled-code cache would only fill up: no program comes twice. A build
    # cut off leaves its object file, which goes with the folder `path` is in.
    env = dict(os.environ, CULEBRA_JIT_CACHE="off", TMPDIR=os.path.dirname(path), **arm.env)
    command = [binary, *arm.flags, path]
    exe = path + ".out"
    try:
        if arm.built:
            p = subprocess.run([binary, "build", *arm.flags, path, "-o", exe],
                               capture_output=True, timeout=limit, env=env)
            command = [exe]
        if not arm.built or p.returncode == 0:
            p = subprocess.run(command, capture_output=True, timeout=limit, env=env)
    except subprocess.TimeoutExpired:
        return "", None
    finally:
        if os.path.exists(exe):
            os.unlink(exe)
    out = (p.stdout + p.stderr).decode("utf-8", "replace").replace(path, "FILE")
    return out, p.returncode


class Finding:
    def __init__(self, arm, kind, want, got):
        self.arm, self.kind, self.want, self.got = arm, kind, want, got

    def first_difference(self):
        want, got = self.want.split("\n"), self.got.split("\n")
        for w, g in zip(want, got):
            if w != g:
                return w, g
        n = min(len(want), len(got))
        return "\n".join(want[n:n + 1]), "\n".join(got[n:n + 1])

    def key(self):
        """What makes two findings likely one bug; shrinking keeps it. The first
        words of the lines that differ, which name a type or a kind of error."""
        if self.kind != "output":
            return self.arm, self.kind
        word = lambda line: re.match(r"\W*\w*", line)[0]
        return self.arm, self.kind, *map(word, self.first_difference())


def crashed(code):
    """Ended by a signal, seen directly or through a shell's 128 + n."""
    return code < 0 or 128 <= code != 255


class Check:
    """Runs one program on its arms. `verdict` is "ok", "refused" (it never
    ran: no `end` line), "slow", or a Finding."""

    def __init__(self, binary, grammar, work):
        self.binary, self.grammar, self.work = binary, grammar, work

    def __call__(self, text, seed, tag, only=None):
        path = os.path.join(self.work, f"{tag}.cul")
        reference, *others = self.grammar.arms(text, seed)
        out, code = run(self.binary, reference, path, REFERENCE_LIMIT)
        if code is None:
            return "slow", out
        if crashed(code):
            return Finding(reference.name, f"crash {code}", "", out), out
        if "\nend\n" not in "\n" + out:
            return "refused", out
        want = reference.seen(out) + f"[exit {code}]"
        for arm in others:
            if only and arm.name != only:
                continue
            # a shrink (`only`) waits out a hang at every step that keeps it
            got, code = run(self.binary, arm, path, REFERENCE_LIMIT if only else ARM_LIMIT)
            if code is None:
                return Finding(arm.name, "timeout", "", ""), out
            got = arm.seen(got) + f"[exit {code}]"
            held = arm.reference_seen(want)
            if got != held:
                kind = f"crash {code}" if crashed(code) else "output"
                return Finding(arm.name, kind, held, got), out
        return "ok", out


def shrink(check, grammar, seed, log, finding, budget):
    """The smallest choices found that still make the same finding."""
    end, best, tries, key = time.time() + budget, list(log), 0, finding.key()
    failed = set()  # the programs tried that do not

    def holds(candidate):
        nonlocal best, finding, tries
        c = Choices(candidate)
        text = grammar.generate(c)
        if text in failed or (len(c.log), c.log) >= (len(best), best):
            return False
        tries += 1
        verdict, _ = check(text, seed, f"shrink{seed}", only=finding.arm)
        if not isinstance(verdict, Finding) or verdict.key() != key:
            failed.add(text)
            return False
        best, finding = c.log, verdict
        return True

    improved = True
    while improved and time.time() < end:
        improved = False
        size = max(1, len(best) // 2)
        while size and time.time() < end:  # drop a run of choices
            i = len(best) - size
            while i >= 0 and time.time() < end:
                improved |= holds(best[:i] + best[i + size:])
                i = min(i, len(best)) - size
            size //= 2
        i = 0
        while i < len(best) and time.time() < end:  # make each one simpler
            for v in sorted({0, best[i] // 2, best[i] - 1}):
                if 0 <= v < best[i] and holds(best[:i] + [v] + best[i + 1:]):
                    improved = True
                    break
            i += 1
    return best, finding, tries


def arguments(doc, programs):
    ap = argparse.ArgumentParser(description=doc.split("\n")[0])
    ap.add_argument("binary", type=os.path.realpath)
    ap.add_argument("outdir", type=os.path.realpath)
    ap.add_argument("--programs", type=int, default=programs)
    ap.add_argument("--seconds", type=float, help="stop starting programs after this long")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--shrink", type=float, default=60, help="seconds to shrink each finding for")
    ap.add_argument("--print", action="store_true", help="write the program of --seed and stop")
    return ap


def main(grammar, a):
    if a.print:
        # as the first arm runs it: generate() may mark it up, the reference be a twin
        _, arm, *_ = grammar.arms(grammar.generate(Choices(rng=random.Random(a.seed))), a.seed)
        print(arm.text, end="")
        return 0
    binary = a.binary
    os.makedirs(a.outdir, exist_ok=True)
    stop = time.time() + a.seconds if a.seconds else None
    count, groups, refused = Counter(), {}, None

    def one(seed):
        if stop and time.time() > stop:
            return None
        c = Choices(rng=random.Random(seed))
        text = grammar.generate(c)
        verdict, out = check(text, seed, str(seed))
        os.unlink(os.path.join(work, f"{seed}.cul"))
        return seed, c.log, verdict, out

    # The real path, which is how a SyntaxError names a file. Each program has
    # a file of its own and map() hands the results back in order, so what is
    # reported does not depend on --jobs.
    with tempfile.TemporaryDirectory(dir=a.outdir) as work:
        check = Check(binary, grammar, work)
        pool = ThreadPoolExecutor(a.jobs)
        try:
            for r in pool.map(one, range(a.seed, a.seed + a.programs)):
                if r is None:
                    break
                seed, log, verdict, out = r
                count["programs"] += 1
                if isinstance(verdict, Finding):
                    count["differ"] += 1
                    group = groups.setdefault(verdict.key(), [])
                    group.append((seed, log, verdict))
                    if len(group) == 1:
                        w, g = verdict.first_difference()
                        print(f"DIFF seed={seed} {verdict.arm} {verdict.kind}: {w[:70]!r} / {g[:70]!r}", flush=True)
                else:
                    count[verdict] += 1
                    if verdict == "slow":
                        print(f"SLOW seed={seed}: over {REFERENCE_LIMIT} s on the reference", flush=True)
                    if verdict == "refused" and refused is None:
                        refused = seed, out
        finally:
            # an interrupt drops what is queued instead of running it out
            pool.shutdown(cancel_futures=True)

        found = sorted(groups.values(), key=len, reverse=True)
        small = [min(group, key=lambda hit: len(hit[1])) for group in found[:MAX_SHRUNK]]
        with ThreadPoolExecutor(a.jobs) as pool:
            shrunk = list(pool.map(lambda hit: shrink(check, grammar, *hit, a.shrink), small))
        for group, (seed, log, _), (best, finding, tries) in zip(found, small, shrunk):
            text = grammar.generate(Choices(best))
            base = os.path.join(a.outdir, f"p{seed}")
            reference, *others = grammar.arms(text, seed)
            differs = next((arm for arm in others if arm.name == finding.arm), reference)
            with open(base + ".cul", "w") as f:
                f.write(differs.text)
            if differs.text != reference.text:
                with open(base + ".reference.cul", "w") as f:
                    f.write(reference.text)
            with open(base + ".diff", "w") as f:
                f.write(f"arm: {finding.arm} ({finding.kind})\nseeds: {[hit[0] for hit in group]}\n"
                        f"choices: {len(log)} -> {len(best)} in {tries} runs\n"
                        f"--- want\n{finding.want}\n--- got\n{finding.got}\n")
            print(f"{base}.cul: {finding.arm} {finding.kind}, {len(group)} programs, "
                  f"{len(log)} -> {len(best)} choices")
        for group in found[MAX_SHRUNK:]:
            print(f"not shrunk: {group[0][2].key()}, seeds {[hit[0] for hit in group][:5]}")

    n = count["programs"]
    print(f"{count['differ']} of {n} differ; {count['refused']} refused, {count['slow']} too slow to compare")
    # A run that compared nothing must not read as one that found nothing.
    if count["refused"] > n * MAX_REFUSED:
        seed, out = refused
        print(f"FAIL: the grammar writes programs that do not run; seed {seed}:\n{out[-400:]}", file=sys.stderr)
        return 2
    if not count["ok"] and not count["differ"]:
        print("FAIL: no program was compared", file=sys.stderr)
        return 2
    return 1 if groups else 0
