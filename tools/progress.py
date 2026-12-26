"""How much of the game is readable C? Counts 6502 instructions.

  python tools/progress.py [-v]     -v: list what is left, biggest first
"""
import collections
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import recomp  # noqa: E402
from live import replaced  # noqa: E402
from rom import Rom  # noqa: E402

PARTS = {0: "names", 19: "scripts, menus", 20: "title menu, scenes", 23: "battle", 24: "save slot window",
         25: "windows, scenes", 26: "intro, ending", 27: "sound of the ending", 28: "sound", 30: "map, objects, core"}


def main():
    an = recomp.Analyzer(Rom(), recomp.load_config()).run()
    done_f = set(replaced())
    code, done = collections.defaultdict(set), collections.defaultdict(set)
    for l, f in an.funcs.items():
        code[l[0]] |= set(f.body)
        if l in done_f:
            done[l[0]] |= set(f.body)
    for b in sorted(code):
        print("bank %2d  %-22s %5d of %5d instructions  %3d%%" % (
            b, PARTS.get(b, ""), len(done[b]), len(code[b]), 100 * len(done[b]) // len(code[b])))
    a, n = sum(map(len, done.values())), sum(map(len, code.values()))
    print("total %37d of %5d instructions  %.1f%%" % (a, n, 100 * a / n))
    if "-v" in sys.argv:
        left = sorted(((len(set(f.body) - done[l[0]]), l) for l, f in an.funcs.items() if l not in done_f), reverse=True)
        for n, l in left[:60]:
            print("  %4d  %s" % (n, recomp.fname(l)))


if __name__ == "__main__":
    main()
