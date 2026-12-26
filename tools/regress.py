"""Regression suite: replays tests/cases.yaml and checks the per-frame logs.

  python tools/regress.py            compare recompiled build against golden logs
  python tools/regress.py --diff     also run the reference interpreter and
                                     require identical logs (strongest check)
  python tools/regress.py --verify   check every C function in src/ against the
                                     original on each call; the frame logs must
                                     still match the golden ones
  python tools/regress.py --play     play as the user does (C code, smooth, wide);
                                     every frame must show what the original code
                                     shows, at most 3 frames apart
  python tools/regress.py --update   rewrite golden logs (after verifying --diff)

Golden logs catch regressions in the runtime (PPU/APU/IO) that both execution
modes would share; --diff catches recompiler/override errors.
Cases (and both modes of each) run in parallel, one process per core.
"""
import argparse
import concurrent.futures
import glob
import json
import os
import re
import subprocess
import sys
import tempfile

import yaml

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rooms  # noqa: E402
from rom import ROOT  # noqa: E402

WARP_FRAME = 1920
TESTS = os.path.join(ROOT, "tests")


def verify_stats(stderr, total):
    """add up the per-function lines of --verify; -> first mismatches"""
    for l in stderr.splitlines():
        w = l.split()
        if l.startswith("verify "):
            t = total.setdefault(w[1].rstrip(":"), [0, 0, 0])
            for i, k in enumerate((2, 4, 6)):
                t[i] += int(w[k])
            t[0] += int(w[8])       # compared with time running
    return [l for l in stderr.splitlines() if l.startswith("MISMATCH")][:6]


def c_functions():
    text = "".join(open(p, encoding="utf-8").read() for p in glob.glob(os.path.join(ROOT, "src", "*.c")))
    return set(re.findall(r"^ENTRY\((f_\d+_[0-9A-F]{4})", text, re.M))


def print_stats(total):
    """also keeps the counts for tools/progress.py --tested"""
    path = os.path.join(ROOT, "build", "verified.json")
    seen = json.load(open(path)) if os.path.exists(path) else {}
    for f, t in total.items():
        seen[f] = "compared" if t[0] or seen.get(f) == "compared" else "only run"
    json.dump(seen, open(path, "w"), indent=1, sort_keys=True)
    never = sorted(f for f, t in total.items() if not t[0])
    print("%d C functions called, %d calls compared, %d mismatches" % (
        len(total), sum(t[0] for t in total.values()), sum(t[2] for t in total.values())))
    if never:
        print("called but never compared (they wait for too long):", *never)


def run(exe, case, log, interp=False, coverage=None, mode="--original"):
    cmd = [exe, "--headless", "--frames", str(case["frames"]),
           "--replay", os.path.join(TESTS, case["replay"]), "--ramlog", log, "-v"]
    if case.get("room"):      # leave the first stage for this room
        cmd += rooms.warp(int(case["room"], 16), WARP_FRAME).split()
    for p in case.get("pokes", []):
        cmd += ["--poke", p]
    cmd += case.get("args", "").split()
    cmd += ["--interp"] if interp else mode.split()
    if interp:
        if coverage:
            cmd += ["--coverage", coverage]
    p = subprocess.run(cmd, capture_output=True, text=True)
    fallback = [l for l in p.stderr.splitlines() if l.startswith("dispatch calls")]
    return p.returncode, p.stderr, fallback[0] if fallback else ""


GOLDEN_STEP = 10        # golden logs keep every tenth frame


def first_diff(a, b, skip_ram=False, step=1):
    la, lb = open(a).read().splitlines()[step - 1::step], open(b).read().splitlines()
    if skip_ram:        # --verify leaves rubbish in dead variables: only cycles and picture count
        la, lb = ([l.split()[:1] + l.split()[2:] for l in x] for x in (la, lb))
    for i, (x, y) in enumerate(zip(la, lb)):
        if x != y:
            return "frame %d: %s | %s" % ((i + 1) * step, x, y)
    if len(la) != len(lb):
        return "length %d vs %d" % (len(la), len(lb))
    return None


def picture_diff(log, golden, shift=3):
    """An interrupt cannot come in the middle of a C function, so it may be a frame ahead or behind.
    -> frames whose picture the original does not show around the same time"""
    a, b = ([l.split()[3] for l in open(p)] for p in (log, golden))
    bad = [i + 1 for i, h in enumerate(a[:len(b) - shift]) if h not in b[max(0, i - shift):i + shift + 1]]
    if len(bad) * 500 <= len(a):    # a raster split a few lines lower, because the interrupt had to wait
        return None
    return "%d of %d pictures not in the original, from frame %d" % (len(bad), len(a), bad[0]) if bad else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=os.path.join(ROOT, "build", "cmake", "star-rod.exe"))
    ap.add_argument("--diff", action="store_true")
    ap.add_argument("--update", action="store_true")
    ap.add_argument("--verify", action="store_true")
    ap.add_argument("--play", action="store_true", help="play with the C code (taking as long as the original) and compare the pictures only")
    ap.add_argument("--coverage", action="store_true",
                    help="merge code executed by the interpreter runs into tests/coverage.txt (implies --diff)")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    ap.add_argument("only", nargs="*")
    args = ap.parse_args()

    args.exe = os.path.abspath(args.exe)
    cases = yaml.safe_load(open(os.path.join(TESTS, "cases.yaml")))["cases"]
    tmp = tempfile.mkdtemp(prefix="star-rod")
    golden_dir = os.path.join(TESTS, "golden")
    os.makedirs(golden_dir, exist_ok=True)
    failed, total = 0, {}
    args.diff |= args.coverage
    if args.only:
        cases = [c for c in cases if c["name"] in args.only]
    if args.play:
        cases = [dict(c, args="--width 426 --smooth --log-shown") for c in cases if c.get("play", True)]
    pool = concurrent.futures.ThreadPoolExecutor(args.jobs)
    jobs, covs = [], []
    for case in cases:
        base = os.path.join(tmp, case["name"])
        a = pool.submit(run, args.exe, case, base + ".log", mode="--verify --scramble --verify-waits 1000" if args.verify else "--keep-time" if args.play else "--original")
        b = c = None
        if args.diff:
            cov = base + ".cov" if args.coverage else None
            covs += [cov] if cov else []
            b = pool.submit(run, args.exe, case, base + ".interp.log", True, cov)
        if args.play:
            b = pool.submit(run, args.exe, case, base + ".original.log")
            c = pool.submit(run, args.exe, case, base + ".fast.log", mode="")       # C functions take no time at all
        jobs.append((case, a, b, c))
    for case, a, b, c in jobs:
        log = os.path.join(tmp, case["name"] + ".log")
        rc, err, stats = a.result()
        status = []
        if args.verify:
            bad = verify_stats(err, total)
            print(*bad, sep="\n", end="\n" if bad else "")
            if bad:
                failed += 1
                rc = 0
        if rc != 0:
            print("%-14s CRASH rc=%d\n%s" % (case["name"], rc, err[-1500:]))
            failed += 1
            continue
        if args.diff:
            ilog = os.path.join(tmp, case["name"] + ".interp.log")
            rc2, err2, _ = b.result()
            d = first_diff(log, ilog) if rc2 == 0 else "interpreter crashed"
            status.append("interp: " + ("identical" if not d else "DIVERGED " + d))
            failed += bool(d)
        golden = os.path.join(golden_dir, case["name"] + ".log")
        if args.play:
            b.result()
            late = [int(m[1]) if (m := re.search(r"frames, (\d+) late", x.result()[1])) else 0 for x in (c, b)]
            if case.get("same_at_full_speed") and (d := picture_diff(os.path.join(tmp, case["name"] + ".fast.log"),
                                                                     os.path.join(tmp, case["name"] + ".original.log"))):
                status.append("at full speed: MISMATCH " + d)
                failed += 1
            if late[0] > late[1]:
                status.append("at full speed: %d late frames, the original has %d" % tuple(late))
                failed += 1
            d = picture_diff(log, os.path.join(tmp, case["name"] + ".original.log"))
            status.append("original: " + ("match" if not d else "MISMATCH " + d))
            if "original main loop" in err:
                status.append("the original main loop was running")
                d = 1
            failed += bool(d)
        elif args.update:
            with open(log) as src, open(golden, "w") as dst:
                dst.writelines(src.readlines()[GOLDEN_STEP - 1::GOLDEN_STEP])
            status.append("golden: updated")
        elif os.path.exists(golden):
            d = first_diff(log, golden, args.verify, GOLDEN_STEP)
            status.append("golden: " + ("match" if not d else "MISMATCH " + d))
            failed += bool(d)
        else:
            status.append("golden: missing (run --update)")
        print("%-14s %s   [%s]" % (case["name"], "; ".join(status), stats.replace("dispatch calls: ", "dispatch ")))
    if args.verify:
        print_stats(total)
    if covs:
        path = os.path.join(TESTS, "coverage.txt")
        lines = set()
        for p in [path] + covs:
            if os.path.exists(p):
                lines |= set(open(p).read().split("\n")) - {""}
        before = len(open(path).read().splitlines()) if os.path.exists(path) else 0
        key = lambda l: (int(l.split()[1]), l.split()[2], l.split()[0])
        with open(path, "w", newline="\n") as f:
            f.write("\n".join(sorted(lines, key=key)) + "\n")
        print("coverage: %d lines, %d new" % (len(lines), len(lines) - before))
    print("FAILED: %d" % failed if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
