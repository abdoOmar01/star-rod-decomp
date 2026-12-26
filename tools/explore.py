"""Plays every room with random buttons, to find code that static analysis cannot.

  python tools/explore.py [--seeds N] [--frames N] [--seed0 N] [--rooms 2B,2C] [--diff]

Without --diff the interpreter runs and merges what it executes into tests/coverage.txt.
About a minute for 327 rooms x 2500 frames on 16 threads.
With --verify every call of a C function in src/ is compared with the original.
With --diff recompiled code and interpreter must give the same log in every run.
Needs build/play/stage.state (python tools/play.py builds it from tests/replays/stage.txt).
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rooms  # noqa: E402
from rom import ROOT  # noqa: E402

START = 1906            # frame of the save state
ABILITIES = list(range(0x1A)) + [0xFF] * 6


def buttons(rng, frames):
    """mostly to the right, with jumps, flying, inhaling, copying (down), throwing away (select), doors (up)"""
    lines, n = ["%d ." % (START + 40)], 0
    while n < frames:
        move = rng.choice(["R", "R", "R", "R", "L", "L", "", "U", "D", "RU", "RD", "LU"])
        for _ in range(rng.randint(1, 5)):
            press = rng.choice(["", "A", "A", "B", "B", "AB", "s" if rng.random() < .1 else "", "S" if rng.random() < .03 else ""])
            for k, b in ((rng.randint(2, 30), move + press), (rng.randint(1, 10), move)):
                lines.append("%d %s" % (k, b or "."))
                n += k
    return "\n".join(lines) + "\n"


def run(exe, room, seed, frames, folder, diff, wide, verify):
    rng = random.Random(room * 1000 + seed)
    base = os.path.join(folder, "%03X_%d" % (room, seed))
    with open(base + ".txt", "w") as f:
        f.write(buttons(rng, frames))
    ability = rng.choice(ABILITIES)
    cmd = [exe, "--headless", "--load", os.path.join(ROOT, "build", "play", "stage.state"), "--frames", str(START + frames),
           "--replay", base + ".txt", "-v"] + rooms.warp(room, START + 14, seed).split()
    cmd += ["--poke", "5E3=%X@%d-%d" % (ability, START + 14, START + 14)]
    if rng.random() < .75:
        cmd += ["--poke", "597=2F"]         # health
    out = {}
    if wide:
        p = subprocess.run(cmd + ["--smooth", "--wide-check", "--width", str(wide)], capture_output=True, text=True)
        out["err"] = p.stderr if p.returncode else None
        m = re.search(r"rooms: (\d+) frames, (\d+) late, (\d+) of", p.stderr)
        out["wide"] = tuple(map(int, m.groups())) if m else (0, 0, 0)
    elif verify:
        logs = []
        for mode in ("--original", "--verify --scramble"):
            p = subprocess.run(cmd + mode.split() + ["--ramlog", base + ".log"], capture_output=True, text=True)
            logs.append([l.split()[2:] for l in open(base + ".log")])       # cycles and picture
            os.remove(base + ".log")
        found = [l for l in p.stderr.splitlines() if l.startswith("MISMATCH")]
        out["err"] = found[0] if found else p.stderr if p.returncode and "verify f_" not in p.stderr else None
        if logs[0] != logs[1]:
            out["differs"] = next((str(START + i) for i, (x, y) in enumerate(zip(*logs)) if x != y), "length")
    elif diff:
        logs = []
        for mode in ("--original", "--interp"):
            p = subprocess.run(cmd + [mode, "--ramlog", base + mode + ".log"], capture_output=True, text=True)
            logs.append(open(base + mode + ".log").read())
            os.remove(base + mode + ".log")
            out["err"] = p.stderr if p.returncode else out.get("err")
            if mode == "--original":
                out["misses"] = re.findall(r"  fallback (\d+:\w+)", p.stderr)
        if logs[0] != logs[1]:
            a, b = (l.splitlines() for l in logs)
            out["differs"] = next((x.split()[0] for x, y in zip(a, b) if x != y), "length")
    else:
        p = subprocess.run(cmd + ["--interp", "--coverage", base + ".cov"], capture_output=True, text=True)
        out["err"] = p.stderr if p.returncode else None
        if os.path.exists(base + ".cov"):
            out["cov"] = set(open(base + ".cov").read().splitlines())
            os.remove(base + ".cov")
    os.remove(base + ".txt")
    return room, seed, out


def merge(lines):
    path = os.path.join(ROOT, "tests", "coverage.txt")
    old = set(open(path).read().splitlines()) if os.path.exists(path) else set()
    lines |= old
    with open(path, "w", newline="\n") as f:
        f.write("\n".join(sorted(lines, key=lambda l: (int(l.split()[1]), l.split()[2], l.split()[0]))) + "\n")
    print("coverage: %d lines, %d new" % (len(lines), len(lines) - len(old)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=os.path.join(ROOT, "build", "cmake", "star-rod.exe"))
    ap.add_argument("--seeds", type=int, default=2)
    ap.add_argument("--seed0", type=int, default=0)
    ap.add_argument("--frames", type=int, default=2500)
    ap.add_argument("--rooms", default="")
    ap.add_argument("--jobs", type=int, default=max(1, os.cpu_count() - 1))
    ap.add_argument("--diff", action="store_true")
    ap.add_argument("--verify", action="store_true", help="compare every C function in src/ with the original")
    ap.add_argument("--wide", type=int, help="play in a smooth picture of this width, report slow frames and wrong pictures")
    ap.add_argument("--merge", nargs="*", help="only add these coverage files")
    a = ap.parse_args()
    if a.merge:
        merge({l for p in a.merge for l in open(p).read().splitlines()})
        return
    which = [int(x, 16) for x in a.rooms.split(",")] if a.rooms else range(rooms.COUNT)
    cov, misses, bad, wide = set(), {}, 0, []
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        jobs = [pool.submit(run, a.exe, r, a.seed0 + s, a.frames, folder, a.diff, a.wide, a.verify) for r in which for s in range(a.seeds)]
        for j in concurrent.futures.as_completed(jobs):
            room, seed, out = j.result()
            if out.get("err"):
                print("CRASH room %03X seed %d: %s" % (room, seed, " / ".join(out["err"].strip().splitlines()[-6:])))
                bad += 1
            if out.get("differs"):
                print("DIFFERS room %03X seed %d from frame %s" % (room, seed, out["differs"]))
                bad += 1
            if a.wide:
                wide.append(out["wide"] + (room, seed))
            cov |= out.get("cov", set())
            for m in out.get("misses", ()):
                misses[m] = misses.get(m, 0) + 1
    if a.wide:
        print("%d runs, %d bad: %d frames in rooms, %d late, %d pictures differ" % ((len(jobs), bad) + tuple(sum(w[i] for w in wide) for i in range(3))))
        for i, what in ((1, "late"), (2, "different")):
            print("most %s:" % what, *("%03X/%d:%d" % (w[3], w[4], w[i]) for w in sorted(wide, key=lambda w: -w[i])[:12] if w[i]))
    elif a.verify:
        print("%d runs, %d bad" % (len(jobs), bad))
    elif a.diff:
        print("%d runs, %d bad, %d places fell back to the interpreter" % (len(jobs), bad, len(misses)))
        print(*sorted(misses, key=misses.get, reverse=True)[:40])
    else:
        merge(cov)
        print("%d runs, %d bad" % (len(jobs), bad))
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
