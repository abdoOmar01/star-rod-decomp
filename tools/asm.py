"""Minimal two-pass assembler for the listings written by disasm.py.

Verifies the disassembly: writes it to build/asm with disasm.py (unless a folder
is given) and assembles it again, which must give the PRG ROM byte for byte.  Usage: python tools/asm.py [asm_dir]
"""
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m6502 import OPS, MODE_LEN  # noqa: E402
from rom import Rom, ROOT  # noqa: E402

OPCODE = {(mn, mode): op for op, (mn, mode, _c) in OPS.items()}
EQU = re.compile(r"^\s*([A-Za-z_]\w*)\s*=\s*\$([0-9A-Fa-f]+)")
LINE = re.compile(r"^\s*(?:([A-Za-z_][\w]*):)?\s*([^;]*?)\s*(?:;.*)?$")


def parse_operand(mn, text, labels):
    """-> (mode, value-or-symbol)."""
    t = text.strip()
    if t == "":
        return ("imp", None)
    if t == "A":
        return ("acc", None)
    if t.startswith("#"):
        return ("imm", t[1:])
    m = re.match(r"^\((.+),X\)$", t)
    if m:
        return ("izx", m.group(1))
    m = re.match(r"^\((.+)\),Y$", t)
    if m:
        return ("izy", m.group(1))
    m = re.match(r"^\((.+)\)$", t)
    if m:
        return ("ind", m.group(1))
    idx = None
    m = re.match(r"^(.+),([XY])$", t)
    if m:
        t, idx = m.group(1), m.group(2)
    if t.startswith("a:"):
        t, short = t[2:], False
    elif t.startswith("$"):
        short = re.fullmatch(r"\$[0-9A-Fa-f]{2}", t) is not None
    else:
        base = t.split("+")[0]
        short = base in labels and value(t, labels) < 0x100 and labels.get("__equ_" + base, False)
    if mn in ("BPL", "BMI", "BVC", "BVS", "BCC", "BCS", "BNE", "BEQ"):
        return ("rel", t)
    if idx is None:
        return ("zp" if short else "abs", t)
    if idx == "X":
        return ("zpx" if short else "abx", t)
    return ("zpy" if short else "aby", t)


def value(sym, labels):
    if sym.startswith("$"):
        return int(sym[1:], 16)
    if "+" in sym:
        b, off = sym.split("+", 1)
        return value(b, labels) + int(off)
    if sym in labels:
        return labels[sym]
    raise KeyError("unknown symbol %s" % sym)


def assemble_all(asm_dir):
    files = sorted(f for f in os.listdir(asm_dir) if re.fullmatch(r"bank\d+\.asm", f))
    parsed = {}
    labels = {}
    # pass 1: addresses of labels
    for fn in files:
        bank = int(fn[4:-4])
        pc = None
        items = []
        for ln in open(os.path.join(asm_dir, fn)):
            e = EQU.match(ln)
            if e:
                labels[e.group(1)] = int(e.group(2), 16)
                labels["__equ_" + e.group(1)] = True
                continue
            m = LINE.match(ln.rstrip("\n"))
            if not m:
                continue
            lab, body = m.group(1), m.group(2)
            if lab:
                if lab in labels and labels[lab] != pc:
                    raise ValueError("duplicate label %s" % lab)
                labels[lab] = pc
            if not body:
                continue
            parts = body.split(None, 1)
            mn = parts[0].upper()
            arg = parts[1] if len(parts) > 1 else ""
            if mn == ".BANK":
                continue
            if mn == ".ORG":
                pc = int(arg.strip()[1:], 16)
                continue
            if mn == ".DB":
                vals = [int(x.strip()[1:], 16) for x in arg.split(",")]
                items.append((pc, "db", vals))
                pc += len(vals)
                continue
            mode, sym = parse_operand(mn, arg, labels)
            if (mn, mode) not in OPCODE:
                raise ValueError("%s: bad instruction %r" % (fn, body))
            items.append((pc, "ins", (mn, mode, sym)))
            pc += 1 + MODE_LEN[mode]
        parsed[bank] = items
    # pass 2: bytes
    out = {}
    for bank, items in parsed.items():
        buf = bytearray()
        for pc, kind, data in items:
            if kind == "db":
                buf += bytes(data)
                continue
            mn, mode, sym = data
            buf.append(OPCODE[(mn, mode)])
            n = MODE_LEN[mode]
            if n == 0:
                continue
            v = value(sym, labels)
            if mode == "rel":
                off = v - (pc + 2)
                if not -128 <= off <= 127:
                    raise ValueError("branch out of range at %04X" % pc)
                buf.append(off & 0xFF)
            elif n == 1:
                buf.append(v & 0xFF)
            else:
                buf += bytes((v & 0xFF, v >> 8))
        out[bank] = bytes(buf)
    return out


def main():
    asm_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "asm")
    rom = Rom()
    if len(sys.argv) < 2:
        subprocess.run([sys.executable, os.path.join(ROOT, "tools", "disasm.py")], check=True, stdout=subprocess.DEVNULL)
    banks = assemble_all(asm_dir)
    ok = True
    good = 0
    for b in range(63):
        got = banks.get(b, b"")
        want = rom.banks[b] + (rom.banks[63] if b == 62 else b"")   # $C000-$FFFF is one listing
        if got != want:
            ok = False
            first = next((i for i in range(min(len(got), len(want))) if got[i] != want[i]),
                         min(len(got), len(want)))
            print("bank %d: MISMATCH (len %d vs %d, first diff at offset %04X)" % (b, len(got), len(want), first))
        else:
            good += 1
    print("%d of 63 listings match" % good)
    print("reassembly", "matches ROM" if ok else "FAILED")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
