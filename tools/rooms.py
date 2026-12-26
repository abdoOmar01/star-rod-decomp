"""Rooms of the game: sizes, doors, and options that make the game start in one.

  python tools/rooms.py             list all rooms
  python tools/rooms.py 2B [N]      options for star-rod that go to room 2B at frame N
                                    (from build/play/stage.state, a save state in the first level)

Tables in bank 18: rooms at $84D1/$875F/$88A6 (bank, high, low), doors at $8F82/$90CB.
"""
import functools
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rom import Rom  # noqa: E402

COUNT = 0x147
TABLES = 18
SCREEN_W, SCREEN_H = 16, 12     # blocks


def unpack(rom, bank, addr):
    """The game's packer, 62:C43A."""
    pos, out, prg = bank * 0x2000 + (addr & 0x1FFF), bytearray(), rom.prg
    while prg[pos] != 0xFF:
        c = prg[pos]
        cmd, n, pos = c >> 5, (c & 31) + 1, pos + 1
        if cmd == 7:
            cmd, n, pos = c >> 2 & 7, ((c & 3) << 8 | prg[pos]) + 1, pos + 1
        if cmd == 0:
            out += prg[pos:pos + n]
            pos += n
        elif cmd == 1:
            out += prg[pos:pos + 1] * n
            pos += 1
        elif cmd == 2:
            out += prg[pos:pos + 2] * n
            pos += 2
        elif cmd == 3:
            out += bytes(prg[pos] + i & 255 for i in range(n))
            pos += 1
        else:
            at = prg[pos] << 8 | prg[pos + 1]
            pos += 2
            for i in range(n):
                if cmd == 5:
                    out.append(int("{:08b}".format(out[at + i])[::-1], 2))
                else:
                    out.append(out[at - i if cmd == 6 else at + i])
    return bytes(out)


class Room:
    """header: width, height in screens; background tiles, palette; sprite tiles, palette; music; animation"""

    def __init__(self, rom, number):
        t = lambda a, i=number: rom.byte(TABLES, a + i)
        self.number = number
        self.bank = t(0x84D1)
        self.boss = self.bank >> 7
        self.tileset = t(0x8618)
        self.data = unpack(rom, self.bank & 0x3F, t(0x875F) << 8 | t(0x88A6))
        self.width, self.height, self.tiles, self.palette, self.sprite_tiles, self.sprite_palette, self.music, \
            self.animation = self.data[:8]
        self.order = self.data[8:24]
        self.sprites_at = (t(0x8A80), t(0x8BC7) << 8 | t(0x8D0E))
        a, b = (t(0x90CB, i) << 8 | t(0x8F82, i) for i in (number, number + 1))
        self.doors = [bytes(rom.byte(TABLES, p + k) for k in range(5)) for p in range(a, b, 5)]

    def block(self, x, y):
        if not (0 <= x < self.width * SCREEN_W and 0 <= y < self.height * SCREEN_H):
            return None
        s = self.order[y // SCREEN_H * self.width + x // SCREEN_W]
        return self.data[0xDA + s * 192 + y % SCREEN_H * 16 + x % 16]


@functools.lru_cache(None)
def all_rooms():
    rom = Rom()
    return [Room(rom, n) for n in range(COUNT)]


GOAL = 0x2A             # the game at the end of a stage, no door leads there


def entrances(number):
    """(screen, position) where doors lead into the room; position = x << 4 | y in blocks"""
    if number == GOAL:
        return [(5, 0x28)]
    found = []
    for r in all_rooms():
        for d in r.doors:
            if (d[0] >> 4 | d[3] & 0x70) == 0 and (d[2] | (d[3] & 0x80) << 1) == number:
                found.append((d[3] & 15, d[4]))
    return sorted(set(found)) or [(0, 0x28)]


def warp(number, frame, entrance=0):
    e = entrances(number)
    screen, pos = e[entrance % len(e)]
    sets = {0x55E: 0, 0x55F: 0xFF, 0x562: number & 255, 0x563: number >> 8, 0x564: screen, 0x565: pos, 0x56A: 1}
    return " ".join("--poke %X=%X@%d-%d" % (a, v, frame, frame) for a, v in sets.items())


if __name__ == "__main__":
    if len(sys.argv) > 1:
        print(warp(int(sys.argv[1], 16), int(sys.argv[2]) if len(sys.argv) > 2 else 1910))
    else:
        for r in all_rooms():
            print("%03X %2dx%-2d tileset %02X tiles %02X palette %02X music %02X anim %02X %s doors %d entrances %d" % (
                r.number, r.width, r.height, r.tileset, r.tiles, r.palette, r.music, r.animation, "boss" if r.boss else "    ",
                len(r.doors), len(entrances(r.number))))
