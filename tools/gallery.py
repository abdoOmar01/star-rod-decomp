"""Pictures of all rooms to compare by eye: the NES picture and the wide one of the same moment.

  python tools/gallery.py OUT [--width 426] [--frames 90]

Writes one or more sheets per level. Needs Pillow, the console build and build/play/stage.state
(see README).
"""
import argparse
import collections
import concurrent.futures
import glob
import os
import subprocess
import sys
import tempfile

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rooms  # noqa: E402
from rom import ROOT  # noqa: E402

START = 1920
LEVELS = ["Vegetable Valley", "Ice Cream Island", "Butter Building", "Grape Garden", "Yogurt Yard", "Orange Ocean",
          "Rainbow Resort"]
COLS, ROWS = 2, 9


def stages():
    """room: (level, stage), following the doors from the seven level maps"""
    every, found, todo = rooms.all_rooms(), {}, collections.deque()
    for level in range(7):
        found[level] = level, 0
        for d in every[level].doors:
            if 1 <= d[0] >> 4 <= 7 and not d[3] & 0x70:
                todo.append((d[2] | (d[3] & 0x80) << 1, (level, d[0] >> 4)))
    while todo:
        room, place = todo.popleft()
        if room in found or room >= rooms.COUNT:
            continue
        found[room] = place
        for d in every[room].doors:
            if not (d[0] >> 4 | d[3] & 0x70):
                todo.append((d[2] | (d[3] & 0x80) << 1, place))
    return found


def shoot(room, width, frames, folder):
    out = []
    for name, mode in (("nes", ["--original"]), ("wide", ["--smooth", "--width", str(width)])):
        path = os.path.join(folder, "%03X_%s.bmp" % (room, name))
        subprocess.run([os.path.join(ROOT, "build", "cmake", "star-rod.exe"), "--headless", "--load",
                        os.path.join(ROOT, "build", "play", "stage.state"), "--frames", str(START + frames)] + mode +
                       rooms.warp(room, START).split() + ["--shot", str(START + frames), path], capture_output=True)
        out.append(Image.open(path).convert("RGB") if os.path.exists(path) else None)
    return room, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--width", type=int, default=426)
    ap.add_argument("--frames", type=int, default=90)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    place = stages()
    groups = collections.defaultdict(list)
    for r in range(rooms.COUNT):
        groups[place[r][0] if r in place else 7].append(r)
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(max(1, os.cpu_count() - 1)) as pool:
        shots = dict(pool.map(lambda r: shoot(r, a.width, a.frames, folder), range(rooms.COUNT)))
    font = ImageFont.load_default(16)
    cell_w, cell_h = 256 + 6 + a.width + 18, 240 + 26
    for g, members in sorted(groups.items()):
        members.sort(key=lambda r: (place.get(r, (7, 0)), r))
        for page in range(0, len(members), COLS * ROWS):
            part = members[page:page + COLS * ROWS]
            sheet = Image.new("RGB", (COLS * cell_w, -(-len(part) // COLS) * cell_h), (30, 30, 34))
            draw = ImageDraw.Draw(sheet)
            for i, r in enumerate(part):
                x, y = i % COLS * cell_w, i // COLS * cell_h
                s = place.get(r)
                where = "" if not s else "level map" if not s[1] else "stage %d" % s[1]
                w = rooms.all_rooms()[r]
                draw.text((x + 4, y + 3), "room %03X  %s  (%dx%d screens)" % (r, where, w.width, w.height), fill="white", font=font)
                for im, at in zip(shots[r], (0, 262)):
                    if im:
                        sheet.paste(im, (x + at, y + 24))
            name = "level%d" % (g + 1) if g < 7 else "other"
            sheet.save(os.path.join(a.out, "%s_%d.png" % (name, page // (COLS * ROWS) + 1)), optimize=True)
        print(LEVELS[g] if g < 7 else "other", len(members), "rooms")


if __name__ == "__main__":
    main()
