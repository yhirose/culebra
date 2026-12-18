#!/usr/bin/env python3
# PROBE (throwaway): print the [scan-where] report of the collections numbered
# lo..hi from a stderr file, with each frame's offset in the binary named by
# its nearest symbol (nm -n), since the Release build carries no debug info.
import bisect
import re
import subprocess
import sys

binary, path, lo, hi = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
syms = []
out = subprocess.run(["nm", "-n", "-C", "--defined-only", binary],
                     capture_output=True, text=True).stdout
for line in out.splitlines():
    parts = line.split(" ", 2)
    if len(parts) == 3 and parts[1] in "tTwWiI":
        try:
            syms.append((int(parts[0], 16), parts[2]))
        except ValueError:
            pass
addrs = [a for a, _ in syms]
# A non-PIE executable's symbols are absolute: name the raw ip there.
with open(binary, "rb") as fb:
    hdr = fb.read(18)
is_exec = hdr[:4] == b"\x7fELF" and int.from_bytes(hdr[16:18], "little") == 2


def name(off):
    i = bisect.bisect_right(addrs, off) - 1
    if i < 0:
        return "?"
    a, n = syms[i]
    return "%s+0x%x" % (n[:160], off - a)


start = re.compile(r"^\[scan-where\] seq=(\d+) lo=")
frame = re.compile(r"(\S+)\+0x([0-9a-f]+) ")
cur = None
with open(path, errors="replace") as f:
    for line in f:
        m = start.match(line)
        if m:
            cur = int(m.group(1))
        if cur is None or not (lo <= cur <= hi):
            continue
        line = line.rstrip("\n")
        if " frame #" in line:
            fm = frame.search(line.split(" size=")[1])
            if fm and fm.group(1) != "(jit)":
                ip = int(re.search(r" ip=(0x[0-9a-f]+)", line).group(1), 16)
                line += "   = " + name(ip - 1 if is_exec else int(fm.group(2), 16) - 1)
        print(line)
