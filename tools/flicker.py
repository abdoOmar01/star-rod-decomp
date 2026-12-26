"""Does any object disappear for a moment? Plays rooms with random buttons and reads --sprite-log.

  python tools/flicker.py [--seed N] [--frames N] [--step N]     every Nth room

An object that is drawn, missing for 1-3 frames and drawn again counts as a gap: once for our
picture, once for what the NES (64 sprites, 8 per line) would have shown.
"""
import argparse
import collections
import concurrent.futures
import os
import random
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import explore  # noqa: E402
import rooms  # noqa: E402
from rom import ROOT  # noqa: E402

GAP = 3


def play(room, seed, frames, folder):
    base = os.path.join(folder, "%03X" % room)
    with open(base + ".txt", "w") as f:
        f.write(explore.buttons(random.Random(room * 1000 + seed), frames))
    cmd = [os.path.join(ROOT, "build", "cmake", "star-rod.exe"), "--headless", "--smooth", "--width", "426", "--load",
           os.path.join(ROOT, "build", "play", "stage.state"), "--frames", str(explore.START + frames), "--replay",
           base + ".txt", "--sprite-log", base + ".log"] + rooms.warp(room, explore.START + 14, seed).split()
    subprocess.run(cmd, capture_output=True)
    seen, ours, nes, n = {}, collections.Counter(), collections.Counter(), 0
    for line in open(base + ".log"):
        frame, *objects = line.split()
        n += 1
        for o in objects:
            slot, kind, counts = o.split(":")
            a, b = map(int, counts.split("/"))
            for which, drawn, gaps in (("ours", a, ours), ("nes", b < a, nes)):
                if which == "nes":
                    gaps[kind] += drawn             # frames with parts missing
                    continue
                old = seen.get(slot)                # type, last frame it existed, last frame it was drawn
                if not old or old[0] != kind or old[1] != n - 1:
                    old = kind, n, -99              # another object
                if drawn and 1 < n - old[2] <= GAP + 1:
                    gaps[kind] += 1
                seen[slot] = kind, n, n if drawn else old[2]
    os.remove(base + ".log")
    return room, n, ours, nes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=5)
    ap.add_argument("--frames", type=int, default=1200)
    ap.add_argument("--step", type=int, default=1)
    a = ap.parse_args()
    ours, nes, n, where = collections.Counter(), collections.Counter(), 0, collections.defaultdict(collections.Counter)
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(max(1, os.cpu_count() - 1)) as pool:
        for room, k, o, m in pool.map(lambda r: play(r, a.seed, a.frames, folder), range(0, rooms.COUNT, a.step)):
            ours += o
            nes += m
            n += k
            for t, c in o.items():
                where[t][room] += c
    print("%d frames. NES: %d times an object is missing parts" % (n, sum(nes.values())))
    print("ours: %d short gaps, by type of object:" % sum(ours.values()))
    for t, c in ours.most_common(25):
        print("  type %s: %d  rooms %s" % (t, c, " ".join("%03X:%d" % x for x in where[t].most_common(4))))


if __name__ == "__main__":
    main()
