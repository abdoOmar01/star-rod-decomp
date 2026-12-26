"""RAM and hardware register symbols shared by the listing, assembler and recompiler."""
HW = {
    0x2000: "PPUCTRL", 0x2001: "PPUMASK", 0x2002: "PPUSTATUS", 0x2003: "OAMADDR",
    0x2004: "OAMDATA", 0x2005: "PPUSCROLL", 0x2006: "PPUADDR", 0x2007: "PPUDATA",
    0x4000: "SQ1_VOL", 0x4001: "SQ1_SWEEP", 0x4002: "SQ1_LO", 0x4003: "SQ1_HI",
    0x4004: "SQ2_VOL", 0x4005: "SQ2_SWEEP", 0x4006: "SQ2_LO", 0x4007: "SQ2_HI",
    0x4008: "TRI_LINEAR", 0x400A: "TRI_LO", 0x400B: "TRI_HI",
    0x400C: "NOISE_VOL", 0x400E: "NOISE_LO", 0x400F: "NOISE_HI",
    0x4010: "DMC_FREQ", 0x4011: "DMC_RAW", 0x4012: "DMC_START", 0x4013: "DMC_LEN",
    0x4014: "OAMDMA", 0x4015: "APU_STATUS", 0x4016: "JOY1", 0x4017: "JOY2",
}


class Symbols:
    def __init__(self, cfg):
        self.ram = {}      # addr -> (name, base)
        self.defs = {}     # name -> (addr, size)
        self.arrays = set()     # names of 2-byte variables that are arrays, not numbers
        for k, v in (cfg.get("ram_names") or {}).items():
            a = int(str(k), 16)
            name, size = (v, 1) if isinstance(v, str) else (v[0], int(v[1]))
            self.defs[name] = (a, size)
            if not isinstance(v, str) and len(v) > 2:
                self.arrays.add(name)
            for i in range(size):
                self.ram.setdefault(a + i, (name, a))
        for a, n in HW.items():
            self.defs[n] = (a, 1)

    def lookup(self, addr):
        """'NAME' or 'NAME+3' for a RAM/IO address, else None."""
        if addr in HW:
            return HW[addr]
        if (addr < 0x800 or 0x6000 <= addr < 0x8000) and addr in self.ram:
            name, base = self.ram[addr]
            return name if addr == base else "%s+%d" % (name, addr - base)
        return None
