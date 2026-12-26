"""iNES ROM loader for Kirby's Adventure (USA) (Rev A), mapper 4 (MMC3).

Code locations are (bank, address). Banks are 8 KB; banks 62 and 63 are
hard-wired at $C000-$FFFF and treated as one 16 KB region called bank 62.
"""
import glob
import hashlib
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPECTED_SHA1 = "f324e7c8c3ad102ecdcca011ecc494f6f345d768"


def find_rom():
    """the right ROM in the project folder, whatever its name; else any"""
    files = sorted(glob.glob(os.path.join(glob.escape(ROOT), "*.nes")))
    for p in files:
        with open(p, "rb") as f:
            if hashlib.sha1(f.read()).hexdigest() == EXPECTED_SHA1:
                return p
    return files[0] if files else os.path.join(ROOT, "star-rod.nes")


DEFAULT_ROM = find_rom()

BANK_SIZE = 0x2000
FIXED_BANK = 62


class Rom:
    def __init__(self, path=DEFAULT_ROM):
        with open(path, "rb") as f:
            data = f.read()
        if data[:4] != b"NES\x1a":
            raise ValueError("not an iNES file")
        self.sha1 = hashlib.sha1(data).hexdigest()
        prg_size, chr_size = data[4] * 0x4000, data[5] * 0x2000
        self.mapper = (data[6] >> 4) | (data[7] & 0xF0)
        self.header = data[:16]
        self.prg_banks = prg_size // BANK_SIZE
        self.replace(data[16:16 + prg_size], data[16 + prg_size:16 + prg_size + chr_size])

    def replace(self, prg, chr_):
        self.prg, self.chr = bytes(prg[:self.prg_banks * BANK_SIZE]), bytes(chr_)
        self.banks = [self.prg[i * BANK_SIZE:(i + 1) * BANK_SIZE] for i in range(self.prg_banks)]

    def check(self):
        if self.sha1 != EXPECTED_SHA1:
            wrong = "\nThis is a different ROM (SHA-1 %s).\nOnly the one with SHA-1 %s works: all code addresses belong to it." % (
                self.sha1, EXPECTED_SHA1)
        else:
            wrong = ""
        if (self.mapper, len(self.prg), len(self.chr)) != (4, 0x80000, 0x40000):
            raise SystemExit("not a Kirby's Adventure ROM (need MMC3, 512 KB PRG, 256 KB CHR)" + wrong)
        if wrong:
            raise SystemExit(wrong.strip())

    def save(self, path):
        with open(path, "wb") as f:
            f.write(self.header + self.prg + self.chr)

    def byte(self, bank, addr):
        """Byte at a CPU address; `bank` is the 8 KB bank mapped at that address."""
        if addr >= 0xC000:
            return self.prg[FIXED_BANK * BANK_SIZE + addr - 0xC000]
        if addr >= 0x8000:
            return self.prg[bank * BANK_SIZE + (addr & 0x1FFF)]
        raise ValueError("not ROM: %04X" % addr)

    def word(self, bank, addr):
        return self.byte(bank, addr) | (self.byte(bank, addr + 1) << 8)

    def vectors(self):
        return {
            "nmi": self.word(FIXED_BANK, 0xFFFA),
            "reset": self.word(FIXED_BANK, 0xFFFC),
            "irq": self.word(FIXED_BANK, 0xFFFE),
        }


def emit_rom_c(rom, path):
    """Write PRG and CHR ROM as C arrays (generated at build time, never committed)."""
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f:
        f.write("/* generated from the user's ROM by tools/rom.py - do not commit */\n")
        f.write("#include <stdint.h>\n")
        for name, data in (("prg_rom", rom.prg), ("chr_rom", rom.chr)):
            f.write("const uint8_t %s[%d] = {\n" % (name, len(data)))
            for i in range(0, len(data), 32):
                f.write(",".join(str(b) for b in data[i:i + 32]) + ",\n")
            f.write("};\n")


if __name__ == "__main__":
    import sys
    r = Rom(sys.argv[2] if len(sys.argv) > 2 else DEFAULT_ROM)
    r.check()
    if len(sys.argv) > 1:
        emit_rom_c(r, sys.argv[1])
    else:
        print("sha1", r.sha1, "mapper", r.mapper, "prg banks", r.prg_banks)
        print({k: "%04X" % v for k, v in r.vectors().items()})
