"""Quick look at code: python tools/look.py BANK ADDR [END|+COUNT]   (hex addresses, decimal bank)"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from disasm import Analyzer, load_config  # noqa: E402
from rom import Rom  # noqa: E402
from symbols import Symbols  # noqa: E402


def show(an, bank, addr, end):
    syms = Symbols(an.cfg)
    while addr < end and addr <= 0xFFFF:
        ins = an.decode((bank, addr))
        if ins is None:
            print("%04X  .db %02X" % (addr, an.byte(bank, addr)))
            addr += 1
            continue

        def label(x):
            if ins.mn in ("JSR", "JMP") or ins.mode == "rel":
                return an.names.get((62 if x >= 0xC000 else bank, x))
            return None if ins.mode in ("imm", "imp", "acc") else syms.lookup(x)
        extra = [an.byte(bank, addr + i) for i in range(len(ins.bytes), ins.size)]
        text = ins.fmt(label)
        if len(extra) == 3 and ins.mn == "JSR":
            text += "  -> %d:%04X" % (extra[2], extra[0] | extra[1] << 8)
        elif extra:
            text += "  : " + " ".join("%02X" % x for x in extra)
        print("%04X  %s" % (addr, text))
        if ins.mn in ("RTS", "JMP", "RTI"):
            print()
        addr += ins.size


if __name__ == "__main__":
    bank, addr = int(sys.argv[1]), int(sys.argv[2], 16)
    end = sys.argv[3] if len(sys.argv) > 3 else "+60"
    show(Analyzer(Rom(), load_config()), bank, addr, addr + int(end[1:], 16) if end[0] == "+" else int(end, 16))
