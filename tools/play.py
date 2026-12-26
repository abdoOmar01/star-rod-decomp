"""Extend a replay step by step from a save state, for scripting playthroughs.

  python tools/play.py NAME [--from OTHER] [--every K] [--extra "..."] "10 L" "5 A" "60 ."

Appends the inputs to tests/replays/NAME.txt, runs only the new part (from
build/play/NAME.state) and writes a contact sheet to build/play/NAME.png.
--undo drops the previous step first. --from starts NAME as a copy of OTHER.
A step "*8 5 A,55 ." repeats a group.
"""
import argparse
import glob
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PLAY = os.path.join(ROOT, "build", "play")
EXE = os.path.join(ROOT, "build", "cmake", "star-rod.exe")


def frames(lines):
    return sum(int(l.split()[0]) for l in lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("name")
    ap.add_argument("--from", dest="src")
    ap.add_argument("--every", type=int, default=0)
    ap.add_argument("--cols", default="6")
    ap.add_argument("--undo", action="store_true")
    ap.add_argument("--peek", default="", help="comma separated hex addresses to print at the end")
    ap.add_argument("--extra", default="", help="more options for the game")
    ap.add_argument("steps", nargs="*")
    a = ap.parse_args()
    os.makedirs(PLAY, exist_ok=True)
    rp = os.path.join(ROOT, "tests", "replays", a.name + ".txt")
    st = os.path.join(PLAY, a.name + ".state")
    if a.src:
        shutil.copy(os.path.join(ROOT, "tests", "replays", a.src + ".txt"), rp)
        for p in (st, st + ".prev", rp + ".prev"):
            if os.path.exists(p):
                os.remove(p)
        if os.path.exists(os.path.join(PLAY, a.src + ".state")):
            shutil.copy(os.path.join(PLAY, a.src + ".state"), st)
    if a.undo:
        shutil.copy(st + ".prev", st)
        shutil.copy(os.path.join(PLAY, a.name + ".prev.txt"), rp)
    if not os.path.exists(rp):
        open(rp, "w").close()
    old = [l for l in open(rp).read().splitlines() if l.strip()]
    new = []
    for s in a.steps:
        n = 1
        if s.startswith("*"):
            k, s = s[1:].split(None, 1)
            n = int(k)
        new += [x.strip() for x in s.split(",")] * n
    start, end = frames(old), frames(old) + frames(new)
    have = os.path.exists(st)
    if have:
        shutil.copy(st, st + ".prev")
    shutil.copy(rp, os.path.join(PLAY, a.name + ".prev.txt"))
    with open(rp, "w", newline="\n") as f:
        f.write("\n".join(old + new) + "\n")
    shots = os.path.join(PLAY, a.name)
    shutil.rmtree(shots, ignore_errors=True)
    os.makedirs(shots)
    span = end - start if have else end
    every = a.every or max(1, span // 11)
    dump = os.path.join(PLAY, a.name + ".ram")
    cmd = [EXE, "--headless", "--frames", str(end + 1), "--replay", rp, "--shots", shots, str(every),
           "--save-at", str(end), st, "--ramdump", dump] + (["--load", st + ".prev"] if have else []) + a.extra.split()
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=100)
    if p.returncode:
        sys.exit("rc %d\n%s" % (p.returncode, p.stderr[-2000:]))
    files = sorted(glob.glob(os.path.join(shots, "*.bmp")))[-24:]
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "sheet.py"), os.path.join(PLAY, a.name + ".png"),
                    "--cols", a.cols] + files, check=True)
    print("frames %d..%d" % (start, end))
    with open(dump, "rb") as f:
        f.seek(-0x2800, 2)
        ram = f.read()
    w = lambda a: ram[a if a < 0x800 else a - 0x6000 + 0x800]
    print("room %X%02X kirby at %d,%d camera %d,%d" % (
        w(0x55F), w(0x55E), w(0x82) | w(0x94) << 8, w(0xB8) | w(0xCA) << 8, w(0xDD) | w(0xDE) << 8, w(0xE0) | w(0xE1) << 8),
          *["%s=%02X" % (h, w(int(h, 16))) for h in a.peek.split(",") if h])


if __name__ == "__main__":
    main()
