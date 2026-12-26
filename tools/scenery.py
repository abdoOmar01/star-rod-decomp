"""Scenery beside rooms that are narrower than a wide picture.

  python tools/scenery.py OUT.c            tables for the game (run by the build)
  python tools/scenery.py --sheet DIR [ROOM ...]     pictures of the rooms with their scenery

The game has nothing there, so columns of blocks are made up. For every look (block
set and graphics) all rooms of the game tell which blocks stand beside and on top of
each other; each new column is the one that fits best (dynamic programming over its
rows) to the two before it. config/scenery.yaml changes single rooms.
"""
import collections
import functools
import math
import multiprocessing
import os
import sys

import yaml

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rooms  # noqa: E402
from rom import ROOT, Rom  # noqa: E402

COLUMNS = 12            # per side: (640 - 256) / 2 / 16
BLOCKS = 224            # the rest are stars, switches...
WIDEST = 640


class Look:
    """what the rooms with the same blocks and graphics have in common"""

    def __init__(self, rom, tileset, tiles):
        b = lambda a: rom.byte(rooms.TABLES, a + tileset)
        d = rooms.unpack(rom, b(0x89ED) & 0x3F, b(0x8A1E) << 8 | b(0x8A4F))
        self.corners = [d[i:1024:4] for i in range(4)]          # upper left, upper right, lower left, lower right
        self.palette = [d[1024 + b // 4] >> (6 - b % 4 * 2) & 3 for b in range(256)]
        self.kind = d[1088:1344]
        self.beside = collections.Counter()
        self.beside2 = collections.Counter()
        self.above = collections.Counter()
        self.count = collections.Counter()

    def learn(self, grid, weight):
        """grid: rows of blocks"""
        for y, row in enumerate(grid):
            for x, b in enumerate(row):
                self.count[b] += weight
                if x:
                    self.beside[row[x - 1], b] += weight
                if x > 1:
                    self.beside2[row[x - 2], row[x - 1], b] += weight
                if y:
                    self.above[grid[y - 1][x], b] += weight


def grid_of(room):
    return [[room.block(x, y) for x in range(room.width * 16)] for y in range(room.height * 12)]


DOOR = 0x28             # kind of block


def rare(look, b):
    """belongs to the game, not to the landscape: nobody can go there to use it"""
    if b >= BLOCKS or look.kind[b] == DOOR:
        return True
    under = {c: n for (a, c), n in look.above.items() if a == b}        # the upper half of a door
    return sum(n for c, n in under.items() if look.kind[c] == DOOR) * 2 > sum(under.values())


def grow(look, grid, right, columns, own):
    """columns of blocks beyond one edge, nearest first. own = counts of this room alone"""
    height = len(grid)
    col = lambda i: [row[-1 - i] if right else row[i] for row in grid]
    near, far = col(0), col(1)
    usable = {b for b in look.count if not rare(look, b)}
    after = collections.defaultdict(set)        # what can stand beside a block
    for a, b in look.beside:
        a, b = (a, b) if right else (b, a)
        if b in usable:
            after[a].add(b)
    common = max(usable, key=lambda b: own.count[b])
    pair = (lambda a, b: (a, b)) if right else (lambda a, b: (b, a))
    three = (lambda a, b, c: (a, b, c)) if right else (lambda a, b, c: (c, b, a))
    out = []
    for _ in range(columns):
        cost, back = [], []
        for y in range(height):
            here = {}
            for b in after[near[y]] | ({near[y]} & usable) or {common}:
                n2 = own.beside2[three(far[y], near[y], b)] * 6 + look.beside2[three(far[y], near[y], b)]
                n1 = own.beside[pair(near[y], b)] * 6 + look.beside[pair(near[y], b)]
                if n2:
                    c = -math.log(n2 / (n2 + 4)) * 1.5
                elif n1:
                    c = 3 - math.log(n1 / (n1 + 4))
                else:
                    c = 14 if b != near[y] else 7
                here[b] = c
            if y == 0:
                cost.append(here)
                back.append({})
                continue
            up, new, frm = cost[-1], {}, {}
            floor = min(up, key=up.get)
            for b, c in here.items():
                if c > 12:
                    continue
                best, src = up[floor] + 12, floor
                for a, ca in up.items():
                    n = own.above[a, b] * 6 + look.above[a, b]
                    if n and ca + 4 / (n + 1) < best:
                        best, src = ca + 4 / (n + 1), a
                new[b], frm[b] = best + c, src
            if not new:
                b = near[y]
                new[b], frm[b] = up[floor] + 12, floor
            cost.append(new)
            back.append(frm)
        b = min(cost[-1], key=cost[-1].get)
        column = [b]
        for y in range(height - 1, 0, -1):
            b = back[y][b]
            column.append(b)
        column.reverse()
        out.append(column)
        near, far = column, near
    return out


def all_looks(rom):
    looks = {}
    for r in rooms.all_rooms():
        k = r.tileset, r.tiles
        if k not in looks:
            looks[k] = Look(rom, *k)
        looks[k].learn(grid_of(r), 1)
    return looks


def looks_once():
    global LOOKS
    if "LOOKS" not in globals():
        LOOKS = all_looks(Rom())
    return LOOKS


@functools.lru_cache(None)
def config():
    return yaml.safe_load(open(os.path.join(ROOT, "config", "scenery.yaml")))


def one_room(number):
    r = rooms.all_rooms()[number]
    look, own, grid = looks_once()[r.tileset, r.tiles], Look(Rom(), r.tileset, r.tiles), grid_of(r)
    own.learn(grid, 1)
    if "%03X" % number in config()["repeat"]:
        return tuple([[row[-right] for row in grid]] * COLUMNS for right in (0, 1))
    return tuple(grow(look, grid, right, COLUMNS, own) for right in (0, 1))


def scenery(wanted=None):
    """{room number: (left columns, right columns)}, nearest first"""
    numbers = [r.number for r in rooms.all_rooms() if r.width * 256 < WIDEST and (not wanted or r.number in wanted)]
    with multiprocessing.Pool(min(8, os.cpu_count() or 1)) as pool:
        return dict(zip(numbers, pool.map(one_room, numbers, 8)))


# ---- pictures ----
def draw(rom, room, look, sides, path):
    from PIL import Image
    pal = [rom.byte(0, 0x8000 + 0x100 * i + room.palette) for i in range(10)]
    back = pal[0]
    pals = [[back] + pal[1 + i * 3:4 + i * 3] for i in range(3)] + [[back, 0x37, 0x27, 0x07]]
    if room.number in range(0x9A, 0xA3):
        pals[3] = [back, 0x20, 0x10, 0x00]
    chr_ = [0] + [rom.byte(5, a + room.tiles) for a in (0x9418, 0x9518, 0x9618)]
    grid = grid_of(room)
    left, right = sides
    rows = [[left[i][y] for i in reversed(range(len(left)))] + row + [c[y] for c in right] for y, row in enumerate(grid)]
    im = Image.new("RGB", (len(rows[0]) * 16, len(rows) * 16))
    px = im.load()

    @functools.lru_cache(None)
    def block(b):
        p, data = pals[look.palette[b]], bytearray(768)
        for c in range(4):
            t = look.corners[c][b]
            at = chr_[t >> 6] * 0x400 + (t & 63) * 16
            for ty in range(8):
                lo, hi = rom.chr[at + ty], rom.chr[at + ty + 8]
                for tx in range(8):
                    o = (((c >> 1) * 8 + ty) * 16 + (c & 1) * 8 + tx) * 3
                    data[o:o + 3] = bytes(RGB[p[(lo >> (7 - tx) & 1) | (hi >> (7 - tx) & 1) << 1] & 63])
        return Image.frombytes("RGB", (16, 16), bytes(data))

    for y, row in enumerate(rows):
        for x, b in enumerate(row):
            im.paste(block(b), (x * 16, y * 16))
    for y in range(im.height):
        if y & 4:
            px[len(left) * 16, y] = px[im.width - len(right) * 16 - 1, y] = (255, 0, 255)
    im.save(path)


def nes_colors():
    import re
    text = open(os.path.join(ROOT, "runtime", "ppu.c")).read()
    text = text[text.index("nes_rgb[64]"):]
    v = [int(x, 16) for x in re.findall(r"0x(\w{6})", text)[:64]]
    return [(c >> 16, c >> 8 & 255, c & 255) for c in v]


def main():
    rom = Rom()
    if sys.argv[1] == "--sheet":
        global RGB
        RGB = nes_colors()
        os.makedirs(sys.argv[2], exist_ok=True)
        looks, found = looks_once(), scenery({int(x, 16) for x in sys.argv[3:]})
        for n, sides in found.items():
            r = rooms.all_rooms()[n]
            draw(rom, r, looks[r.tileset, r.tiles], sides, os.path.join(sys.argv[2], "%03X.png" % n))
        return
    found = scenery()
    with open(sys.argv[1], "w", newline="\n") as f:
        f.write("/* made by tools/scenery.py */\n#include <stdint.h>\n#include <stddef.h>\n")
        for n, sides in sorted(found.items()):
            f.write("static const uint8_t r%03X[] = {%s};\n" % (n, ",".join(str(b) for b in [len(sides[0][0])] + [b for s in sides for c in s for b in c])))
        f.write("/* per room: height in blocks; left, then right side; %d columns each, nearest first; blocks from top to bottom */\n" % COLUMNS)
        f.write("const uint8_t *const scenery[%d] = {\n" % rooms.COUNT)
        for n in range(rooms.COUNT):
            f.write("    %s,\n" % ("r%03X" % n if n in found else "NULL"))
        f.write("};\n")


if __name__ == "__main__":
    main()
