"""Print part of a listing without the byte column: show.py BANK START END"""
import re, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rom import ROOT
b, lo, hi = int(sys.argv[1]), int(sys.argv[2], 16), int(sys.argv[3], 16)
pend = []
for l in open(os.path.join(ROOT, "build", "asm", "bank%d.asm" % b)):
    m = re.search(r"; ([0-9A-F]{4})(:|$)", l.rstrip())
    if not m:
        pend.append(l.strip()); continue
    a = int(m.group(1), 16)
    if lo <= a < hi:
        for p in pend:
            if p.endswith(":"): print(p)
        print("%04X  %s" % (a, l.split(";")[0].strip()))
    pend = []
