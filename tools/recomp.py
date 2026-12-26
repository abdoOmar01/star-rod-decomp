"""Static recompiler: 6502 functions found by disasm.py -> C (gen/).

Every function becomes `void f_<bank>_<ADDR>(void)`. Instructions keep exact
6502 semantics and cycle counts (identical to the interpreter in
runtime/cpu.c) so the recompiled build and the reference interpreter can be
compared frame by frame.

A function defined by hand in src/*.c (same name) overrides the generated one.
"""
import glob
import io
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from disasm import Analyzer, FIXED, load_config, region  # noqa: E402
from m6502 import BRANCHES  # noqa: E402
from rom import Rom, ROOT, DEFAULT_ROM  # noqa: E402
from symbols import Symbols  # noqa: E402

SYMS = None  # set in main()
CODE_FROM = 18      # the banks before hold only rooms and other data; matches CMakeLists.txt


class GenFile(io.StringIO):
    """Output file that is only touched if its content changed (keeps rebuilds small)."""

    def __init__(self, path):
        super().__init__(newline="\n")
        self.path = path

    def __exit__(self, exc_type, *rest):
        if exc_type is None:
            new = self.getvalue()
            old = open(self.path, newline="").read() if os.path.exists(self.path) else None
            if new != old:
                with open(self.path, "w", newline="") as f:
                    f.write(new)
        return super().__exit__(exc_type, *rest)


def sym(addr, fmt):
    """C expression for a RAM/IO address: symbol if known, else hex."""
    s = SYMS.lookup(addr) if SYMS else None
    return s.replace("+", " + ") if s else fmt % addr

READ_PENALTY = {"LDA", "LDX", "LDY", "ADC", "SBC", "AND", "ORA", "EOR", "CMP"}
BRANCH_COND = {
    "BPL": "!fN", "BMI": "fN", "BVC": "!fV", "BVS": "fV",
    "BCC": "!fC", "BCS": "fC", "BNE": "!fZ", "BEQ": "fZ",
}


def fname(loc):
    return "f_%d_%04X" % loc


def find_overrides(srcdir):
    pat = re.compile(r"^ENTRY\(f_(\d+)_([0-9A-F]{4})\b", re.M)
    found = set()
    for p in glob.glob(os.path.join(srcdir, "*.c")):
        for m in pat.finditer(open(p).read()):
            found.add((int(m.group(1)), int(m.group(2), 16)))
    return found


class Mem:
    """C expressions for a memory operand."""

    def __init__(self, ins, read):
        m, op = ins.mode, ins.operand
        self.pre = ""
        self.kind = None
        self.ea = None
        pen = read and ins.mn in READ_PENALTY
        if m == "zp":
            self.kind, self.ea = "ram", sym(op, "0x%02X")
        elif m in ("zpx", "zpy"):
            r = "rX" if m == "zpx" else "rY"
            self.kind, self.ea = "ram", "(uint8_t)(%s + %s)" % (sym(op, "0x%02X"), r)
        elif m == "abs":
            self.kind, self.ea = self.classify_const(op)
        elif m in ("abx", "aby"):
            r = "rX" if m == "abx" else "rY"
            if pen:
                self.pre = "PX(0x%04X, %s); " % (op, r)
            last = op + 0xFF
            if last < 0x2000:
                self.kind, self.ea = "ram", "(%s + %s) & 0x7FF" % (sym(op, "0x%04X"), r)
            elif op >= 0xC000 and last <= 0xFFFF:
                self.kind, self.ea = "fixed", "0x%04X + %s" % (op - 0xC000, r)
            elif region(op) in (0, 1) and region(last) == region(op):
                self.kind, self.ea = "slot" + "8A"[region(op)], "0x%04X + %s" % (op & 0x1FFF, r)
            elif op >= 0x6000 and last < 0x8000:
                self.kind, self.ea = "wram", "0x%04X + %s" % (op, r)
            else:
                self.kind, self.ea = "generic", "(uint16_t)(0x%04X + %s)" % (op, r)
        elif m == "izx":
            self.pre = "ea = rd16zp((uint8_t)(0x%02X + rX)); " % op
            self.kind, self.ea = "generic", "ea"
        elif m == "izy":
            if pen:
                self.pre = "ea = rd16zp(0x%02X); PX(ea, rY); ea += rY; " % op
            else:
                self.pre = "ea = rd16zp(0x%02X) + rY; " % op
            self.kind, self.ea = "generic", "ea"
        else:
            raise ValueError(m)

    @staticmethod
    def classify_const(a):
        if a < 0x2000:
            return "ram", sym(a & 0x7FF, "0x%03X")
        if a >= 0xC000:
            return "fixed", "0x%04X" % (a - 0xC000)
        if a >= 0x8000:
            return "slot" + "8A"[region(a)], "0x%04X" % (a & 0x1FFF)
        if a >= 0x6000:
            return "wram", sym(a, "0x%04X")
        return "io", sym(a, "0x%04X")

    def read(self):
        k = self.kind
        if k == "ram":
            return "ram[%s]" % self.ea
        if k == "fixed":
            return "FIXED_PTR[%s]" % self.ea
        if k in ("slot8", "slotA"):
            return "%s_ptr[%s]" % (k, self.ea)
        if k == "wram":
            return "wram_rd(%s)" % self.ea
        if k == "io":
            return "io_read(%s)" % self.ea
        return "rd(%s)" % self.ea

    def write(self, v):
        k = self.kind
        if k == "ram":
            return "ram[%s] = %s;" % (self.ea, v)
        if k == "io":
            return "io_write(%s, %s);" % (self.ea, v)
        if k == "fixed":
            return "mapper_write(0x%04X + %s, %s);" % (0xC000, self.ea, v)
        if k in ("slot8", "slotA"):
            return "mapper_write(0x%s000 + %s, %s);" % (k[-1], self.ea, v)
        if k == "wram":
            return "wram_wr(%s, %s);" % (self.ea, v)
        return "wr(%s, %s);" % (self.ea, v)


class FuncGen:
    def __init__(self, an, f, known, replaced=False):
        self.replaced = replaced  # src/ has a C version
        self.an = an
        self.f = f
        self.bank = f.loc[0]
        self.known = known        # set of locs with a C function
        self.body = set(f.body)

    def target_fn(self, t):
        """C name for a static jump/call target from this function, or None."""
        if region(t) != region(self.f.loc[1]):
            if t >= 0xC000:
                loc = (FIXED, t)
                return fname(loc) if loc in self.known else None
            return None  # another slot, or RAM: decided at run time
        loc = (self.bank, t)
        return fname(loc) if loc in self.known else None

    def goto_or_jump(self, t):
        same = region(t) == region(self.f.loc[1])
        if same and t in self.body and t != -1:
            return "goto L_%04X;" % t
        fn = self.target_fn(t)
        if fn:
            return "JUMP_FN(%s);" % fn
        return "JUMP_ADDR(0x%04X);" % t

    def gen(self):
        an, f = self.an, self.f
        insns = []
        for a in f.body:
            insns.append((a, an.decode((self.bank, a))))
        labels = {f.loc[1]}
        for a, ins in insns:
            if ins is None:
                continue
            nxt = a + ins.size
            if ins.mn in BRANCHES:
                labels.add(ins.target)
                labels.add(nxt)
            elif ins.mn == "JMP" and ins.mode == "abs":
                labels.add(ins.operand)
            else:
                labels.add(nxt)
        out = []
        name = an.names.get(f.loc)
        out.append("/* %s%s  [%s] */" % (fname(f.loc), " = " + name if name else "", an.entries[f.loc]))
        out.append("%s%s(void) {" % ("static void orig_" if self.replaced else "void ", fname(f.loc)))
        out.append("    uint16_t ea; uint8_t m; (void)ea; (void)m;")
        if insns and insns[0][0] != f.loc[1]:
            out.append("    goto L_%04X;" % f.loc[1])
        prev_falls_to = None
        for i, (a, ins) in enumerate(insns):
            if prev_falls_to is not None and prev_falls_to != a:
                out.append("    " + self.goto_or_jump(prev_falls_to))
            prev_falls_to = None
            if a in labels:
                out.append("L_%04X:" % a)
            hook = an.cfg.get("hooks", {}).get("%d:%04X" % (self.bank, a))
            if hook:
                out.append("    %s();" % hook)
            if ins is None:
                out.append("    bad_opcode(0x%04X); return;" % a)
                continue
            code, falls = self.insn(a, ins)
            out.append("    SYNC(0x%04X); CYC(%d); %s  /* %s */" % (a, ins.cycles, code, self.comment(ins)))
            if falls:
                prev_falls_to = a + ins.size
        if prev_falls_to is not None:
            out.append("    " + self.goto_or_jump(prev_falls_to))
        out.append("}")
        # keep only labels that something jumps to
        used = set(re.findall(r"goto (L_[0-9A-F]{4});", "\n".join(out)))
        out = [l for l in out if not (l.startswith("L_") and l[:-1] not in used)]
        return "\n".join(out)

    def comment(self, ins):
        an = self.an

        def label(x):
            if ins.mode == "rel" or (ins.mn in ("JMP", "JSR") and ins.mode == "abs"):
                same = region(x) == region(self.f.loc[1])
                loc = (FIXED, x) if x >= 0xC000 else (self.bank, x) if same else None
                if loc and loc in an.names:
                    return an.names[loc]
                return None
            if ins.mode in ("imm", "imp", "acc"):
                return None
            return SYMS.lookup(x) if SYMS else None
        return ins.fmt(label).replace("*/", "* /")

    def insn(self, a, ins):
        """Returns (C code, falls_through)."""
        mn, mode, op = ins.mn, ins.mode, ins.operand
        nxt = a + ins.size

        def src():
            if mode == "imm":
                return "", "0x%02X" % op
            m = Mem(ins, True)
            return m.pre, m.read()

        if mn in ("LDA", "LDX", "LDY"):
            r = {"LDA": "rA", "LDX": "rX", "LDY": "rY"}[mn]
            pre, v = src()
            return "%s%s = %s; NZ(%s);" % (pre, r, v, r), True
        if mn in ("STA", "STX", "STY"):
            r = {"STA": "rA", "STX": "rX", "STY": "rY"}[mn]
            m = Mem(ins, False)
            return m.pre + m.write(r), True
        if mn in ("ORA", "AND", "EOR"):
            o = {"ORA": "|", "AND": "&", "EOR": "^"}[mn]
            pre, v = src()
            return "%srA %s= %s; NZ(rA);" % (pre, o, v), True
        if mn in ("ADC", "SBC"):
            pre, v = src()
            return "%sop_%s(%s);" % (pre, mn.lower(), v), True
        if mn in ("CMP", "CPX", "CPY"):
            r = {"CMP": "rA", "CPX": "rX", "CPY": "rY"}[mn]
            pre, v = src()
            return "%sop_cmp(%s, %s);" % (pre, r, v), True
        if mn == "BIT":
            pre, v = src()
            return "%sop_bit(%s);" % (pre, v), True
        if mn in ("ASL", "LSR", "ROL", "ROR", "INC", "DEC"):
            fn = "op_" + mn.lower()
            if mode == "acc":
                return "rA = %s(rA);" % fn, True
            m = Mem(ins, False)
            if m.kind == "ram":
                return "%sram[%s] = %s(ram[%s]);" % (m.pre, m.ea, fn, m.ea), True
            if m.kind == "generic" and m.ea != "ea":
                return "ea = %s; m = rd(ea); m = %s(m); wr(ea, m);" % (m.ea, fn), True
            return "%sm = %s; m = %s(m); %s" % (m.pre, m.read(), fn, m.write("m")), True
        simple = {
            "INX": "rX++; NZ(rX);", "DEX": "rX--; NZ(rX);",
            "INY": "rY++; NZ(rY);", "DEY": "rY--; NZ(rY);",
            "TAX": "rX = rA; NZ(rX);", "TXA": "rA = rX; NZ(rA);",
            "TAY": "rY = rA; NZ(rY);", "TYA": "rA = rY; NZ(rA);",
            "TSX": "rX = rS; NZ(rX);",
            "PHA": "push(rA);", "PHP": "push(get_p(1));",
            "PLA": "rA = pull(); NZ(rA);", "PLP": "set_p(pull()); IRQ_CHECK();",
            "CLC": "fC = 0;", "SEC": "fC = 1;", "CLI": "fI = 0; IRQ_CHECK();", "SEI": "fI = 1;",
            "CLV": "fV = 0;", "CLD": "fD = 0;", "SED": "fD = 1;", "NOP": "",
        }
        if mn in simple:
            return simple[mn], True
        if mn == "TXS":
            return "rS = rX; txs_check(0x%04X);" % nxt, True
        if mn in BRANCHES:
            t = ins.target
            pen = 1 + (1 if (nxt ^ t) >> 8 else 0)
            return "if (%s) { CYC(%d); %s }" % (BRANCH_COND[mn], pen, self.goto_or_jump(t)), True
        if mn == "JMP" and mode == "abs":
            return self.goto_or_jump(op), False
        if mn == "JMP" and mode == "ind":
            hi = (op & 0xFF00) | ((op + 1) & 0xFF)
            if op < 0x2000 and hi < 0x2000:
                return "JUMP_ADDR(ram[0x%03X] | (ram[0x%03X] << 8));" % (op & 0x7FF, hi & 0x7FF), False
            return "JUMP_ADDR(rd(0x%04X) | (rd(0x%04X) << 8));" % (op, hi), False
        if mn == "JSR":
            fn = self.target_fn(op)
            call = "%s()" % fn if fn else "dispatch(0x%04X)" % op
            callee = (FIXED if op >= 0xC000 else self.bank, op)
            own = region(self.f.loc[1])
            check = "" if own == 2 else " BANK_CHECK(%d, %d, 0x%04X);" % (own, self.bank, nxt)
            if callee in self.an.inline_args:
                return "JSR_INLINE(0x%04X, 0x%04X, %s);%s" % (a + 3, nxt, call, check), True
            if callee in self.an.inline_lists:
                return "JSR_CALL(0x%04X, %s); JUMP_ADDR(0x%04X);" % (a + 3, call, nxt), False
            if callee in self.an.inline_table_fns:
                # inline jump table follows; the callee never returns here
                return "JSR_CALL(0x%04X, %s); JUMP_ADDR(0x%04X);" % (nxt, call, nxt), False
            return "JSR_CALL(0x%04X, %s);%s" % (nxt, call, check), True
        if mn == "RTS":
            return "RTS();", False
        if mn == "RTI":
            return "RTI();", False
        if mn == "BRK":
            return "bad_opcode(0x%04X); return;" % a, False
        raise ValueError(mn)


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--rom", default=DEFAULT_ROM)
    ap.add_argument("--out", default=os.path.join(ROOT, "gen"))
    ap.add_argument("--src", default=os.path.join(ROOT, "src"))
    ap.add_argument("--no-coverage", action="store_true", help="ignore runtime coverage files")
    args = ap.parse_args()

    rom = Rom(args.rom)
    rom.check()
    cfg = load_config()
    if args.no_coverage:
        cfg["coverage"] = []
    an = Analyzer(rom, cfg).run()
    global SYMS
    SYMS = Symbols(cfg)
    overrides = find_overrides(args.src)
    os.makedirs(args.out, exist_ok=True)

    known = set(an.funcs)
    with GenFile(os.path.join(args.out, "symbols.h")) as h:
        h.write("/* generated by tools/recomp.py from config/star-rod.yaml */\n#pragma once\n")
        for name, (addr, size) in sorted(SYMS.defs.items(), key=lambda kv: kv[1]):
            h.write("#define %-16s 0x%04X%s\n" % (name, addr, "  /* %d bytes */" % size if size > 1 else ""))
    with GenFile(os.path.join(args.out, "vars.h")) as h:
        h.write("/* generated by tools/recomp.py from ram_names in config/star-rod.yaml */\n#pragma once\n#include \"nes.h\"\n")
        h.write("typedef uint16_t __attribute__((may_alias, aligned(1))) u16_t;\n\n")
        for name, (addr, size) in sorted(SYMS.defs.items(), key=lambda kv: kv[1]):
            if 0x2000 <= addr < 0x6000:
                continue
            at = "ram[0x%03X]" % addr if addr < 0x2000 else "wram[0x%04X]" % (addr - 0x6000)
            text = at if size == 1 else "(*(u16_t *)&%s)" % at if size == 2 and name not in SYMS.arrays else "(&%s)" % at
            h.write("#define %-20s %s%s\n" % (name, text, "  /* %d bytes */" % size if size > 2 else ""))
    code_banks = list(range(CODE_FROM, FIXED + 1))
    unknown = overrides - known
    if unknown:
        sys.exit("src/ replaces unknown functions: " + " ".join(fname(l) for l in sorted(unknown)))
    skipped = sorted(l for l in known if l[0] not in code_banks)
    if skipped:
        print("warning: ignoring code in data banks:", *["%d:%04X" % l for l in skipped])
        known -= set(skipped)
    with GenFile(os.path.join(args.out, "funcs.h")) as h:
        h.write("/* C functions called before an instruction, see `hooks` in the config */\n")
        for fn in sorted(set(cfg.get("hooks", {}).values())):
            h.write("void %s(void);\n" % fn)
        h.write("/* generated by tools/recomp.py */\n#pragma once\n")
        for loc in sorted(known):
            h.write("void %s(void);\n" % fname(loc))

    for bank in code_banks:
        with GenFile(os.path.join(args.out, "bank%d.c" % bank)) as out:
            out.write("/* generated by tools/recomp.py from the user's ROM - do not commit */\n")
            out.write('#include "nes.h"\n#include "decomp.h"\n#include "funcs.h"\n#include "symbols.h"\n\n')
            for loc in sorted(known):
                if loc[0] != bank:
                    continue
                if loc in overrides:
                    n = fname(loc)
                    out.write(FuncGen(an, an.funcs[loc], known, True).gen())
                    out.write("\nextern const entry_t %s_entry;\n" % n)
                    out.write("void %s(void) { decompiled(&%s_entry, 0x%04X, orig_%s); }\n\n" % (n, n, loc[1], n))
                    continue
                out.write(FuncGen(an, an.funcs[loc], known).gen())
                out.write("\n\n")

    hooks = sorted(cfg.get("hooks", {}).items())
    for loc, _ in hooks:
        b, a = loc.split(":")
        if not any(f.loc[0] == int(b) and int(a, 16) in f.body for f in an.funcs.values()):
            sys.exit("hook %s is not at an instruction" % loc)
    with GenFile(os.path.join(args.out, "dispatch.c")) as d:
        d.write("/* generated by tools/recomp.py */\n#include \"nes.h\"\n#include \"funcs.h\"\n\n")
        d.write("typedef struct { uint16_t addr; fn_t fn; } code_t;\n")
        for bank in range(FIXED + 1):
            locs = sorted(l for l in known if l[0] == bank)
            d.write("static const code_t tab%d[] = {\n" % bank)
            for l in locs:
                d.write("    {0x%04X, %s},\n" % (l[1], fname(l)))
            d.write("    {0, 0}\n};\n")
            d.write("#define N%d %d\n" % (bank, len(locs)))
        d.write("static const code_t *const tabs[] = {%s};\n" % ", ".join("tab%d" % b for b in range(FIXED + 1)))
        d.write("static const int ntabs[] = {%s};\n" % ", ".join("N%d" % b for b in range(FIXED + 1)))
        d.write("""
fn_t lookup_fn(int bank, uint16_t addr) {
    if (bank < 0 || bank > FIXED_BANK) return 0;   /* code in RAM: interpreter */
    const code_t *t = tabs[bank];
    int lo = 0, hi = ntabs[bank] - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (t[mid].addr == addr) return t[mid].fn;
        if (t[mid].addr < addr) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}
""")
        d.write("const hook_t hook_table[] = {\n")
        for loc, fn in hooks:
            b, a = loc.split(":")
            d.write("    {%d, 0x%s, %s},\n" % (int(b), a, fn))
        d.write("    {0, 0, 0}\n};\n")
    st = an.stats()
    print("recompiled %d functions (%d overridden), %d code bytes" %
          (len(known) - len(overrides & known), len(overrides & known), st["code_bytes_total"]))


if __name__ == "__main__":
    main()
