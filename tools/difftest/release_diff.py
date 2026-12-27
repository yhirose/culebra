#!/usr/bin/env python3
"""Compare two binaries' output over the generated corpus, case by case.

Driven by release_diff.sh, which builds the corpus and runs it under the
previous release's binary and this one.  What arrives here is two files of
records, one per case, in the same order.

Not a byte diff.  The older binary answers `err=` where this one answers `ok=`
whenever a release added a built-in, and an `ok=` case may print lines the
`err=` case never gets to, so the files stop lining up as text long before they
stop lining up as cases.  `_p` emits exactly one record per case under every
binary, so the records are walked positionally and each one carries the output
printed after it.

A change is allowed by naming it in release_diff_allow.txt as a glob over the
case label, which is what makes that file a draft of the release notes.  The
contract runs both ways, like the leak-abort allowlist: an unlisted change
fails, and a listed pattern that no longer matches anything is reported so the
file can shrink after the release that needed it ships.

A message that gained a clause is a change of another shape: it touches every
case that reaches the message, and a glob wide enough to name them all would
also allow whatever else changes in them.  A `+ <regex>` entry names the added
text instead: a case is allowed when this build's output, with every match
removed, is the baseline's.  A message reworded outright is the same shape,
and a `~ <old regex> => <new regex>` entry names both wordings: a case is
allowed when the baseline matches the old as often as this build matches the
new, and the two outputs are the same once those matches are removed.

Text every message of a kind loses is a third: a `- <regex>` entry names what
the baseline said and this build does not.  It is taken out of the baseline
before anything else is asked, so a case that also gained or reworded a clause
is still allowed by the entry that names that.

Usage: release_diff.py --baseline F --head F --allow F --cases N
                       [--baseline-name S] [--head-name S]
"""
import argparse
import re
import sys
from collections import Counter

SEP = " ::: "
# What release_diff.sh's per-case fallback writes for a case a binary could not
# run at all.  Expected on the baseline side — that is what a release predating
# a syntax looks like — and a failure on the head side, which generated the
# corpus and therefore can run every case in it.
UNSUPPORTED = "unsupported"
# How many unlisted changes to spell out in full.  The category tally above
# them is complete either way; this only bounds the paste.
SHOW = 60


def read_records(path):
    """Read one side into [label, body], body carrying any printed output."""
    records = []
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        if SEP in line:
            label, _, body = line.partition(SEP)
            records.append([label, body])
        elif records:
            records[-1][1] += "\n" + line
        # Output printed before the first record belongs to no case: the
        # preamble does not print, so this is a diagnostic from the binary
        # itself, and the completion guard in the shell has already seen it.
    return records


WILDCARDS = {"*": ".*", "?": "."}


def compile_glob(pattern):
    """`*` and `?` are the wildcards; every other character is literal.

    Not fnmatch: a case label is a fragment of culebra source, so `[1, 2, 3]`
    is ordinary text in one and a character class to the other — an entry
    written to name one case would quietly match a hundred.
    """
    body = "".join(WILDCARDS.get(ch) or re.escape(ch) for ch in pattern)
    return re.compile(body + r"\Z", re.DOTALL)


ADDED = "+ "
DROPPED = "- "
REWORDED = "~ "
REWORDED_SEP = " => "


def read_allow(path):
    """Read the allowlist into label globs, dropped-text, added-text and
    reworded regexes.

    Each is [(text, regex)] — a reworded entry's regex is the (old, new)
    pair — keeping the text for reports.
    """
    # No FileNotFoundError arm: the file is committed, so a missing one means a
    # mistyped --allow, and returning [] there would report every difference as
    # unlisted or — with no differences — print OK having read nothing.
    labels, dropped, added, reworded = [], [], [], []
    text = open(path, encoding="utf-8").read()
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith(ADDED):
            added.append((line, re.compile(line[len(ADDED):])))
        elif line.startswith(DROPPED):
            dropped.append((line, re.compile(line[len(DROPPED):])))
        elif line.startswith(REWORDED):
            old, sep, new = line[len(REWORDED):].partition(REWORDED_SEP)
            if not sep:
                sys.exit(f"release-diff: '{line}' lacks '{REWORDED_SEP}'")
            reworded.append((line, (re.compile(old), re.compile(new))))
        else:
            labels.append((line, compile_glob(line)))
    return labels, dropped, added, reworded


def without_dropped(baseline, dropped):
    """The baseline less every dropped text, and the entries that took some."""
    hits = []
    for text, rx in dropped:
        baseline, n = rx.subn("", baseline)
        if n:
            hits.append(text)
    return baseline, hits


def without_added(body, baseline, added):
    """The added-text entries that turn `body` back into `baseline`, or None.

    All of them are applied: a case may reach two messages that each gained a
    clause.  Only the ones that removed something are reported as used.
    """
    hits = []
    for text, rx in added:
        body, n = rx.subn("", body)
        if n:
            hits.append(text)
    return hits if hits and body == baseline else None


def rewordings(body, baseline, reworded):
    """The reworded entries that account for every difference, or None.

    All of them are applied, each removing its old wording from the baseline
    and its new one from `body` the same number of times.
    """
    hits = []
    for text, (old, new) in reworded:
        baseline, n_old = old.subn("", baseline)
        body, n_new = new.subn("", body)
        if n_old != n_new:
            return None
        if n_old:
            hits.append(text)
    return hits if hits and body == baseline else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--baseline", required=True)
    ap.add_argument("--head", required=True)
    ap.add_argument("--allow", required=True)
    ap.add_argument("--cases", type=int, required=True)
    ap.add_argument("--baseline-name", default="baseline")
    ap.add_argument("--head-name", default="head")
    args = ap.parse_args()

    base = read_records(args.baseline)
    head = read_records(args.head)

    print(f"release-diff: {args.cases} cases")
    print(f"  baseline: {args.baseline_name}")
    print(f"  head:     {args.head_name}")

    # The fallback in the shell exists to make this hold; if it still does not,
    # the two sides are not describing the same corpus and nothing below means
    # anything.
    if len(base) != len(head):
        print(
            f"release-diff: FAIL — record count differs: "
            f"baseline={len(base)} head={len(head)}",
            file=sys.stderr,
        )
        return 1

    patterns, dropped, added, reworded = read_allow(args.allow)
    changed, unlisted, used = [], [], set()
    for (blabel, bbody), (hlabel, hbody) in zip(base, head):
        if blabel != hlabel:
            print(
                f"release-diff: FAIL — records out of step: "
                f"baseline '{blabel}' vs head '{hlabel}'",
                file=sys.stderr,
            )
            return 1
        if hbody == UNSUPPORTED:
            print(
                f"release-diff: FAIL — the head binary could not run "
                f"'{hlabel}', a case it generated",
                file=sys.stderr,
            )
            return 1
        if bbody == hbody:
            continue
        changed.append((blabel, bbody, hbody))
        hit = next((text for text, rx in patterns if rx.match(blabel)), None)
        if hit is not None:
            used.add(hit)
            continue
        kept, drops = without_dropped(bbody, dropped)
        if kept == hbody:
            hits = []
        elif (hits := without_added(hbody, kept, added)) is None:
            hits = rewordings(hbody, kept, reworded)
        if hits is None:
            unlisted.append((blabel, bbody, hbody))
        else:
            used.update(drops, hits)

    print(
        f"  {len(changed)} changed, {len(changed) - len(unlisted)} allowed, "
        f"{len(unlisted)} unlisted"
    )

    stale = [text for text, _ in patterns + dropped + added + reworded if text not in used]
    if stale:
        # Advisory, not a failure: the release that needed the entry may not
        # have shipped yet, and a gate that fails on an entry being *too*
        # generous teaches people to write it late.
        print()
        print(f"{len(stale)} allowlist pattern(s) match nothing — {args.allow} can shrink:")
        for p in stale:
            print(f"  {p}")

    if not unlisted:
        print()
        print("release-diff: OK")
        return 0

    print()
    print("unlisted changes by category:")
    for cat, n in Counter(label.split("|")[0] for label, _, _ in unlisted).most_common():
        print(f"  {n:6d}  {cat}")
    print()
    print(f"unlisted (< baseline / > head), first {SHOW}:")
    for label, bbody, hbody in unlisted[:SHOW]:
        print(f"< {label}{SEP}{bbody}")
        print(f"> {label}{SEP}{hbody}")
    if len(unlisted) > SHOW:
        print(f"  ... and {len(unlisted) - SHOW} more")
    print()
    print(
        f"release-diff: FAIL — {len(unlisted)} behavioural change(s) not named "
        f"in {args.allow}",
        file=sys.stderr,
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
