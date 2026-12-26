"""Scenery beside rooms that are narrower than a wide picture.

  python tools/scenery.py OUT.c            tables for the game (run by the build)
  python tools/scenery.py --sheet DIR [ROOM ...]     pictures of the rooms with their scenery

The game has nothing there, so columns of blocks are made up. For every look (block
set and graphics) all rooms of the game tell which blocks stand beside and on top of
each other; each new column is the one that fits best (dynamic programming over its
rows) to the two before it. Blocks that never stand together are judged by the pixels
that would touch. Stars and other small things on an empty ground go on as crowded as
in the room. config/scenery.yaml changes single rooms.
"""
import collections
import functools
import itertools
import math
import multiprocessing
import os
import random
import sys

import numpy as np
import yaml

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rooms  # noqa: E402
from rom import ROOT, Rom  # noqa: E402

COLUMNS = 12            # per side: (640 - 256) / 2 / 16
BLOCKS = 224            # the rest are stars, switches...
WIDEST = 640
AIR = 0xFF              # kind of block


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
        self.run = collections.Counter()        # how often a block follows itself at most

    def learn(self, grid, weight):
        """grid: rows of blocks"""
        for y, row in enumerate(grid):
            for b, same in itertools.groupby(row):
                self.run[b] = max(self.run[b], len(list(same)))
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


def colors_of(rom, room):
    """the four palettes of the background"""
    pal = [rom.byte(0, 0x8000 + 0x100 * i + room.palette) for i in range(10)]
    pals = [[pal[0]] + pal[1 + i * 3:4 + i * 3] for i in range(3)] + [[pal[0], 0x37, 0x27, 0x07]]
    if room.number in range(0x9A, 0xA3):
        pals[3] = [pal[0], 0x20, 0x10, 0x00]
    return pals


def pixels_of(rom, room, look):
    """[block][y][x] = NES colour"""
    pals = np.array(colors_of(rom, room), np.uint8)
    chr_ = [0] + [rom.byte(5, a + room.tiles) for a in (0x9418, 0x9518, 0x9618)]
    data = np.frombuffer(bytes(rom.chr), np.uint8)
    out = np.zeros((256, 16, 16), np.uint8)
    for b in range(256):
        for c in range(4):
            t = look.corners[c][b]
            at = chr_[t >> 6] * 0x400 + (t & 63) * 16
            bits = np.unpackbits(data[at:at + 16].reshape(2, 8, 1), axis=2)
            out[b, (c >> 1) * 8:(c >> 1) * 8 + 8, (c & 1) * 8:(c & 1) * 8 + 8] = pals[look.palette[b]][bits[0] | bits[1] << 1]
    return out


def seams(pixels, right):
    """share of the touching pixels that differ: [near][new] beside each other, [upper][lower]"""
    a, b = (pixels[:, :, 15], pixels[:, :, 0]) if right else (pixels[:, :, 0], pixels[:, :, 15])
    return (a[:, None] != b[None]).mean(2), (pixels[:, 15][:, None] != pixels[:, 0][None]).mean(2)


def grow(look, grid, right, columns, own, pixels, level=False):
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
    side, stack = seams(pixels, right)
    total = sum(own.count.values())
    fits = {}                                   # near block: others whose pixels go on, and what they cost

    def fitting(a):
        if a not in fits:
            cost = {b: 5 + 18 * side[a, b] - .4 * math.log(own.count[b] / total) for b in usable if own.count[b]}
            fits[a] = dict(sorted(cost.items(), key=lambda i: i[1])[:10])
        return fits[a]
    pair = (lambda a, b: (a, b)) if right else (lambda a, b: (b, a))
    three = (lambda a, b, c: (a, b, c)) if right else (lambda a, b, c: (c, b, a))
    lines = [row[::-1] if right else row for row in grid]
    run = [len(list(next(itertools.groupby(line))[1])) for line in lines]
    plain = (pixels == pixels[:, :1, :1]).all((1, 2))
    floors = [n >= 8 for n in run]              # these may go on for ever
    flat = [level or n >= 3 for n in run]
    out = []
    for _ in range(columns):
        cost, back = [], []
        for y in range(height):
            here = {}
            for b in after[near[y]] | set(fitting(near[y])) or {common}:
                n2 = own.beside2[three(far[y], near[y], b)] * 6 + look.beside2[three(far[y], near[y], b)]
                n1 = own.beside[pair(near[y], b)] * 6 + look.beside[pair(near[y], b)]
                if n2:
                    c = -math.log(n2 / (n2 + 4)) * 1.5
                elif n1:
                    c = 3 - math.log(n1 / (n1 + 4))
                else:
                    c = fitting(near[y]).get(b, 14)
                if plain[b] and plain[near[y]] and side[near[y], b]:
                    c += 30
                if b == near[y] and not plain[b] and not floors[y] and run[y] >= max(own.run[b], 2):
                    c += 2 + run[y] - own.run[b]        # no endless straight edges
                here[b] = c
            if y == 0:
                cost.append(here)
                back.append({})
                continue
            up, new, frm = cost[-1], {}, {}
            for b, c in here.items():
                best, src = math.inf, None
                for a, ca in up.items():
                    n = own.above[a, b] * 6 + look.above[a, b]
                    n = 4 / (n + 1) if n else 3 + 40 * stack[a, b]
                    if plain[a] and plain[b] and a != b and a == near[y - 1] and b == near[y] \
                            and not (flat[y - 1] and flat[y]):
                        n += 10 * min(run[y - 1], run[y])       # a cloud is not a box
                    if ca + n < best:
                        best, src = ca + n, a
                new[b], frm[b] = best + c, src
            cost.append(new)
            back.append(frm)
        b = min(cost[-1], key=cost[-1].get)
        column = [b]
        for y in range(height - 1, 0, -1):
            b = back[y][b]
            column.append(b)
        column.reverse()
        out.append(column)
        run = [n + 1 if a == b else 1 for n, a, b in zip(run, column, near)]
        floors = [f and a == b for f, a, b in zip(floors, column, near)]
        flat = [f and (level or a == b) for f, a, b in zip(flat, column, near)]
        near, far = column, near
    return out


def scatter(look, grid, sides, own, number):
    """Stars, bubbles...: small things on an empty ground, spread over the new columns as in the room."""
    height, width = len(grid), len(grid[0])
    ground = max(own.count, key=lambda b: own.count[b])
    if own.count[ground] * 4 < height * width:
        return
    solid = look.kind[ground] != AIR
    things, seen = [], set()
    for y0 in range(height):
        for x0 in range(width):
            if grid[y0][x0] == ground or (x0, y0) in seen:
                continue
            part, todo = [], [(x0, y0)]
            seen.add((x0, y0))
            while todo:
                x, y = todo.pop()
                part.append((x, y))
                for x1, y1 in (x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1):
                    if 0 <= x1 < width and 0 <= y1 < height and grid[y1][x1] != ground and (x1, y1) not in seen:
                        seen.add((x1, y1))
                        todo.append((x1, y1))
            xs, ys = [x for x, _ in part], [y for _, y in part]
            if max(xs) - min(xs) > 5 or max(ys) - min(ys) > 2 or len(part) > 1 and (min(xs) == 0 or max(xs) == width - 1):
                continue
            blocks = tuple(sorted((x - min(xs), y - min(ys), grid[y][x]) for x, y in part))
            if any(rare(look, b) or solid and look.kind[b] != look.kind[ground] for _, _, b in blocks):
                continue
            things.append((min(ys), blocks))
    often = collections.Counter(blocks for _, blocks in things)
    things = [t for t in things if often[t[1]] > 1 or all(look.kind[b] == AIR for _, _, b in t[1]) or solid]
    if len(things) < 4:
        return
    rng = random.Random(number)
    empty = [sum(b == ground for b in row) for row in grid]
    for right, side in enumerate(sides):
        cells = [[column[y] for column in ([[row[-1] if right else row[0] for row in grid]] + side)] for y in range(height)]
        placed = []
        for top in range(0, height, 4):             # as many as the room has at this height
            rows = range(top, min(top + 4, height))
            here = [t for t in things if t[0] in range(top - 2, top + 6)]
            room = sum(empty[y] for y in range(max(top - 2, 0), min(top + 6, height)))
            free = sum(cells[y][x] == ground for y in rows for x in range(1, len(side) + 1))
            if not here or not room:
                continue
            many = len(here) * free / room
            for _ in range(int(many) + (rng.random() < many % 1)):
                best = None
                for _ in range(30):
                    blocks = rng.choice(here)[1]
                    wide = max(x for x, _, _ in blocks) + 1
                    x0, y0 = rng.randint(1, max(1, len(side) + 1 - wide)), rng.choice(rows)
                    spots = [(x0 + (x if right else wide - 1 - x), y0 + y, b) for x, y, b in blocks]
                    if any(not (y < height and x <= len(side)) for x, y, _ in spots):
                        continue
                    if any(cells[y1][x1] != ground for x, y, _ in spots for x1 in range(x - 1, min(x + 2, len(side) + 1))
                           for y1 in range(max(y - 1, 0), min(y + 2, height))):
                        continue
                    far = min([math.dist((x0, y0), p) for p in placed] or [99])
                    if not best or far > best[0]:
                        best = far, spots, (x0, y0)
                if best:
                    placed.append(best[2])
                    for x, y, b in best[1]:
                        cells[y][x] = side[x - 1][y] = b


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
    pixels = pixels_of(Rom(), r, look)
    level = "%03X" % number in config()["level"]
    sides = tuple(grow(look, grid, right, COLUMNS, own, pixels, level) for right in (0, 1))
    scatter(look, grid, sides, own, number)
    return sides


def scenery(wanted=None):
    """{room number: (left columns, right columns)}, nearest first"""
    numbers = [r.number for r in rooms.all_rooms() if r.width * 256 < WIDEST and (not wanted or r.number in wanted)
               and "%03X" % r.number not in config()["repeat"]]
    with multiprocessing.Pool(min(8, os.cpu_count() or 1)) as pool:
        return dict(zip(numbers, pool.map(one_room, numbers, 8)))


# ---- pictures ----
def draw(rom, room, look, sides, path):
    from PIL import Image
    colors = np.array(RGB, np.uint8)[pixels_of(rom, room, look) & 63]
    grid = grid_of(room)
    left, right = sides
    rows = [[left[i][y] for i in reversed(range(len(left)))] + row + [c[y] for c in right] for y, row in enumerate(grid)]
    im = Image.new("RGB", (len(rows[0]) * 16, len(rows) * 16))
    px = im.load()

    for y, row in enumerate(rows):
        for x, b in enumerate(row):
            im.paste(Image.fromarray(colors[b]), (x * 16, y * 16))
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
