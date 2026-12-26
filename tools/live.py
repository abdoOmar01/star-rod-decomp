"""Which results of a 6502 function can its callers still read?

  python tools/live.py            check every ENTRY in src/ (exit code 1 if one
                                  misses a register or calls a live variable scratch)
  python tools/live.py 30:FD33    show one function

Static liveness analysis over the whole program: registers, flags and zero page.
It covers code that no test reaches, where --verify cannot help. A comment "callers
checked:" above an ENTRY says that a person has read them instead. Unknown
indirect calls are assumed to reach any function without a known caller, so the
answer errs on the side of "live".
"""
import glob
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import recomp  # noqa: E402
from disasm import FIXED, BRANCHES, parse_loc, region  # noqa: E402
from rom import ROOT, Rom  # noqa: E402

REGS = ("A", "X", "Y", "CARRY", "ZERO", "NEGATIVE", "OVERFLOW_FLAG")
A, X, Y, C, Z, N, V = (1 << i for i in range(7))
NZ, ALLREG = N | Z, 127
FAR_CALL = (FIXED, 0xFDF3)
NMI_TEMPS = range(0xC0, 0xD0)       # used by nothing but the frame interrupt, set before read
READS = {"LDA", "LDX", "LDY", "ORA", "AND", "EOR", "ADC", "SBC", "CMP", "CPX", "CPY", "BIT",
         "ASL", "LSR", "ROL", "ROR", "INC", "DEC"}
STORES = {"STA": A, "STX": X, "STY": Y}
RMW = {"ASL", "LSR", "ROL", "ROR", "INC", "DEC"}
IMPLIED = {  # uses, kills
    "TAX": (A, X | NZ), "TXA": (X, A | NZ), "TAY": (A, Y | NZ), "TYA": (Y, A | NZ), "TSX": (0, X | NZ), "TXS": (X, 0),
    "INX": (X, NZ), "DEX": (X, NZ), "INY": (Y, NZ), "DEY": (Y, NZ), "PHA": (A, 0), "PLA": (0, A | NZ),
    "PHP": (C | NZ, 0), "PLP": (0, C | NZ | V), "CLC": (0, C), "SEC": (0, C), "CLV": (0, V)}
# V is tested only right after BIT in this game, so a saved V is never read
REGOP = {  # registers read, flags/registers written
    "LDA": (0, A | NZ), "LDX": (0, X | NZ), "LDY": (0, Y | NZ), "ORA": (A, A | NZ), "AND": (A, A | NZ), "EOR": (A, A | NZ),
    "ADC": (A | C, A | NZ | C | V), "SBC": (A | C, A | NZ | C | V), "CMP": (A, NZ | C), "CPX": (X, NZ | C), "CPY": (Y, NZ | C),
    "BIT": (A, NZ | V), "ASL": (0, NZ | C), "LSR": (0, NZ | C), "ROL": (C, NZ | C), "ROR": (C, NZ | C), "INC": (0, NZ), "DEC": (0, NZ)}
BRANCH_USE = {"BPL": N, "BMI": N, "BVC": V, "BVS": V, "BCC": C, "BCS": C, "BNE": Z, "BEQ": Z}


# code that the game copies to work RAM -> registers and variables it reads
RAM_CODE = {0x6000: (A,), 0x601E: (X,), 0x6029: (X,), 0x6041: (A,),
            0x6286: (), 0x629B: (Y, 0x60, 0x61, 0x63), 0x62B5: (0x63, 0x64, 0x65)}
# instructions that read a variable without needing its old value
HARMLESS = {(FIXED, a) for a in (0xF2F2, 0xF2F5, 0xF2F8, 0xF2FB, 0xF2FE, 0xF301)} | {   # saved and restored
    (0, 0x8BD0),        # F161 has just filled it
    (FIXED, 0xDCE9), (FIXED, 0xDCEC), (FIXED, 0xDCEF),      # masked away
    (19, 0xBCBC), (19, 0xBCC7), (19, 0xBCDB)}       # only if $6B is not 0, then the caller has set it
# functions that put registers on the stack first and restore them at the end
SAVES = {(FIXED, 0xF239): A | X, (FIXED, 0xF247): A | X, (FIXED, 0xF4CE): X | Y, (FIXED, 0xF5E5): A | X | Y}
# indirect jumps through a variable that only ever holds these addresses
POINTERS = {(FIXED, 0x7C): (0xC84F, 0xC881),        # text: go on with the next character
            (FIXED, 0x62): ()}                      # F2AE: the tables after each call are known


def zp(a):
    return 1 << 7 + (a & 0xFF)


def effect(ins):
    """-> (uses, kills) as bit sets"""
    mn, mode, op = ins.mn, ins.mode, ins.operand
    if mn in IMPLIED:
        return IMPLIED[mn]
    if mn in BRANCH_USE:
        return BRANCH_USE[mn], 0
    use, kill = REGOP.get(mn, (STORES.get(mn, 0), 0))
    mem = 0
    if mode == "acc":
        return use | A, kill | A
    if mode in ("zp", "abs") and op is not None and op < 0x100:
        mem = zp(op)
        if mn in STORES or mn in RMW:
            kill |= mem
    elif mode in ("zpx", "zpy", "izx"):
        use |= X if mode != "zpy" else Y
        for i in range(8 if mode != "izx" else 16):
            mem |= zp(op + i)
    elif mode == "izy":
        use |= Y | zp(op) | zp(op + 1)
    elif mode == "abx":
        use |= X
    elif mode == "aby":
        use |= Y
    if mn in READS:
        use |= mem
    return use, kill


class Live:
    """only_6502: of the replaced functions count only the registers their C version reads"""
    def __init__(self, an, replaced=(), only_6502=False):
        self.an = an
        self.only_6502 = only_6502
        self.c_reads = c_registers()
        self.replaced = set(replaced)       # their callees are only called from C
        self.fun = {}           # function -> [(loc, ins, successors in body, calls, tail targets, returns)]
        self.known_target = set()
        self.owner = {}
        for f in an.funcs.values():
            for a in f.body:
                self.owner[(f.loc[0], a)] = f.loc
        by_addr = {}
        for l in an.funcs:
            by_addr.setdefault(l[1], []).append(l)
        table_at = {}
        for t in [t for t in an.tables if t["site"] not in {j["site"] for j in an.cfg["jump_tables"]}] + an.cfg["jump_tables"]:
            table_at.setdefault(parse_loc(t["site"]), []).append(t)
        for f in an.funcs.values():
            self.fun[f.loc] = self.scan(f, by_addr, table_at)
        for f in an.funcs.values():         # part of a longer function
            self.known_target |= {(f.loc[0], a) for a in f.body if a != f.loc[1]}
        self.orphans = [l for l in an.funcs if l not in self.known_target]
        self.pool = {}
        for l in self.fun:
            self.pool[l] = [o for o in self.orphans if o[0] == l[0]] or self.orphans     # of its own bank
        self.solve()

    def scan(self, f, by_addr, table_at):
        an, bank, body = self.an, f.loc[0], set(f.body)
        callee = {}
        for site, loc, op in ((c[0], c[1], c[2]) for c in f.calls):
            callee[site] = [loc] if loc else by_addr.get(op, [])
        out = []
        for a in f.body:
            ins = an.decode((bank, a))
            if ins is None:
                continue
            use = kill = None
            succ, tails, calls, ret, wild, far = [], [], None, False, False, False
            nxt = a + ins.size

            def go(t):
                if t in body and region(t) == region(a):
                    succ.append(t)
                elif region(t) == region(a) or t >= 0xC000:
                    tails.append((bank if region(t) == region(a) else FIXED, t))
                else:
                    tails.extend(by_addr.get(t, []))

            if ins.mn == "JSR":
                calls = callee.get(a, by_addr.get(ins.operand, []))
                if ins.operand == FAR_CALL[1]:
                    calls, far = self.far_target(bank, f.body, a, by_addr), True
                if (bank, nxt) in table_at:
                    calls = None        # inline table: the call never returns
                    use, kill = A, X | Y | NZ | C
                    wild = not self.table_targets(table_at[(bank, nxt)], bank, by_addr, tails)
                elif 0x6000 <= ins.operand < 0x8000:
                    calls = None
                    use = 0
                    for r in RAM_CODE[ins.operand]:
                        use |= zp(r) if r > 7 else r
                    go(nxt)
                else:
                    go(nxt)
            elif ins.mn in BRANCHES:
                go(ins.target)
                go(nxt)
            elif ins.mn == "JMP" and ins.mode == "abs":
                go(ins.operand)
            elif ins.mn == "JMP" and (bank, ins.operand) in POINTERS:
                for t in POINTERS[(bank, ins.operand)]:
                    tails.append((bank, t))
            elif ins.mn == "JMP":
                wild = not self.table_targets(table_at.get((bank, a), []), bank, by_addr, tails)
            elif ins.mn == "RTS":
                ret = not any(e[0] == a and e[1] == "rts-table" for e in f.exits)
                wild = not ret and not self.table_targets(table_at.get((bank, a), []), bank, by_addr, tails)
            elif ins.mn in ("RTI", "BRK"):
                pass
            else:
                go(nxt)
            tails = [t for t in tails if t in an.funcs]
            self.known_target |= set(tails) | set(calls or [])
            if use is None:
                use, kill = effect(ins)
            kill = kill or 0
            if f.loc in SAVES and a - f.loc[1] < 8 and ins.mn in ("PHA", "TXA", "TYA"):
                use &= ~SAVES[f.loc]
            if ins.mn == "BIT" and self.only_n_v(bank, nxt):
                use &= ~A
            if (bank, a) in HARMLESS:
                use &= ALLREG
            if far:
                use, kill = A | X | Y, A | X | NZ       # the bank switch on the way back
            out.append((a, use, kill, succ, calls, tails, ret, wild))
        out.reverse()
        return out

    def only_n_v(self, bank, a):
        """BIT is followed by tests of memory bits 7 and 6, not of A & memory"""
        tests = 0
        while (ins := self.an.decode((bank, a))) and ins.mn in BRANCHES:
            if ins.mn in ("BEQ", "BNE"):
                return False
            tests, a = tests + 1, a + ins.size
        return tests > 0

    def table_targets(self, tables, bank, by_addr, out):
        n = len(out)
        for t in tables:
            lo, hi = int(str(t["lo"]), 16), int(str(t["hi"]), 16)
            for i in range(t["count"]):
                k = i * (t.get("stride") or (2 if hi == lo + 1 else 1))
                a = self.an.byte(t["bank"], lo + k) | self.an.byte(t["bank"], hi + k) << 8
                a = a + (1 if t["rts"] else 0) & 0xFFFF
                same = [l for l in by_addr.get(a, []) if l[0] in (bank, FIXED, t.get("target_bank"))]
                out.extend(same or by_addr.get(a, []))
        return len(out) > n

    def far_target(self, bank, body, site, by_addr):
        """X, Y = address - 1 are constants loaded just before; A = bank"""
        val = {}
        for a in body:
            ins = self.an.decode((bank, a))
            if site - 8 <= a < site and ins and ins.mode == "imm" and ins.mn in ("LDA", "LDX", "LDY"):
                val[ins.mn] = ins.operand
        t = (val["LDY"] << 8 | val["LDX"]) + 1
        locs = [(FIXED, t)] if t >= 0xC000 else by_addr.get(t, [])
        locs = [l for l in locs if val.get("LDA", l[0]) == l[0] or l[0] == FIXED]
        if not locs:
            print("far call at %d:%04X to unknown code %04X" % (bank, site, t))
        return locs

    def solve(self):
        full = (1 << 263) - 1
        F = list(self.fun)
        # registers and variables written on every path
        must = {l: full for l in F}
        changed = True
        while changed:
            changed = False
            for l in F:
                end = {}
                for _ in range(50):
                    again = False
                    for a, use, kill, succ, calls, tails, ret, wild in self.fun[l]:
                        after = full
                        for s in succ:
                            after &= end.get(s, full)
                        for t in tails:
                            after &= must[t]
                        if ret or wild:
                            after = 0
                        k = kill
                        if calls is not None:
                            m = full if calls else 0
                            for c in calls:
                                m &= must[c]
                            k |= m
                        v = after | k
                        if end.get(a) != v:
                            end[a] = v
                            again = True
                    if not again:
                        break
                v = end.get(l[1], 0) & ~SAVES.get(l, 0)
                if v != must[l]:
                    must[l] = v
                    changed = True
        self.must = must
        self.uses = dict.fromkeys(F, 0)         # read before written, by the function itself
        self.out = dict.fromkeys(F, 0)
        self.flow(self.uses, False)
        self.live = dict(self.uses)
        self.flow(self.live, True)

    def flow(self, live_in, with_out):
        changed = True
        while changed:
            changed = False
            wild_out = {}
            for l, code in self.fun.items():
                if with_out and l in self.replaced:
                    continue
                anyone = 0
                if any(c[7] or c[4] == [] for c in code):
                    for o in self.pool[l]:
                        anyone |= self.uses[o]
                at, wild_after = {}, 0
                for _ in range(50):
                    again = False
                    for a, use, kill, succ, calls, tails, ret, wild in code:
                        after = 0
                        for s in succ:
                            after |= at.get(s, 0)
                        for t in tails:
                            after |= live_in[t] if not with_out else self.uses[t] | (self.out[l] & ~self.must[t])
                        if ret and with_out:
                            after |= self.out[l]
                        if wild:
                            after |= anyone | (self.out[l] if with_out else 0)
                        if calls is not None:
                            after &= ~kill
                            if with_out:
                                for c in calls:
                                    if after & ~self.out[c]:
                                        self.out[c] |= after
                                        changed = True
                                if not calls:
                                    wild_after |= after
                            before, through = use, 0
                            for c in calls:
                                before |= self.uses[c]
                                through |= after & ~self.must[c]
                            if not calls:
                                through = after
                            if not calls:
                                before |= anyone | A | X | Y
                            v = before | through
                        else:
                            v = use | (after & ~kill)
                        if at.get(a) != v:
                            at[a] = v
                            again = True
                    if not again:
                        break
                if with_out:
                    for a, use, kill, succ, calls, tails, ret, wild in code:
                        for t in tails:
                            if self.out[l] & ~self.out[t]:
                                self.out[t] |= self.out[l]
                                changed = True
                        if wild:
                            wild_after |= self.out[l]
                    if wild_after:
                        for o in self.pool[l]:
                            wild_out[o] = wild_out.get(o, 0) | wild_after
                v = at.get(l[1], 0)
                if self.only_6502 and l in self.replaced:
                    v &= self.c_reads.get(l, 0)
                if v != live_in[l]:
                    live_in[l] = v
                    changed = True
            if with_out:
                for l, w in wild_out.items():
                    if w & ~self.out[l]:
                        self.out[l] |= w
                        changed = True


def show(bits):
    r = [n for i, n in enumerate(REGS) if bits >> i & 1]
    return " | ".join(r) or "0", ["%02X" % i for i in range(256) if bits >> 7 + i & 1]


def expand(text):
    """replace the lists of variables that src/ keeps in #defines"""
    header = open(os.path.join(ROOT, "src", "game.h"), encoding="utf-8").read()
    lists = dict(re.findall(r"^#define (\w+_TEMPS) (.*)$", (header + "\n" + text).replace("\\\n", " "), re.M))
    for _ in range(2):          # lists can contain lists
        text = re.sub(r"(?<!#define )\b\w+_TEMPS\b", lambda m: lists.get(m.group(0), m.group(0)), text)
    return text


def entries():
    for p in sorted(glob.glob(os.path.join(ROOT, "src", "*.c"))):
        text = expand(open(p, encoding="utf-8").read())
        for m in re.finditer(r"^ENTRY\(f_(\d+)_([0-9A-F]{4})([^{]*(?:\{[^}]*\})?[^{]*)\{", text, re.M):
            head = m.group(3)
            keeps = re.search(r"\.keeps\s*=\s*([A-Z_| ]+)", head)
            scratch = re.search(r"\.scratch\s*=\s*\{([^}]*)\}", head)
            yield (os.path.basename(p), (int(m.group(1)), int(m.group(2), 16)),
                   {k.strip() for k in keeps.group(1).split("|")} if keeps else set(),
                   [int(x, 16) for x in re.findall(r"0x([0-9A-F]+)", scratch.group(1))] if scratch else [],
                   ".interrupt" in head,
                   "callers checked:" in text[:m.start()].rsplit("\n\n", 1)[-1].rsplit("}", 1)[-1])


def c_registers():
    """registers that appear in the C version of a function"""
    names = {"rA": A, "rX": X, "rY": Y, "fC": C, "fZ": Z, "fN": N}
    out = {}
    for p in glob.glob(os.path.join(ROOT, "src", "*.c")):
        text = open(p, encoding="utf-8").read()
        for m in re.finditer(r"^ENTRY\(f_(\d+)_([0-9A-F]{4}).*?\)\s*\{(.*?)(?:\}\n(?=\n|ENTRY|ALSO|/|static)|\Z)", text, re.M | re.S):
            bits = 0
            for n in re.findall(r"\b(r[AXY]|f[CZN])\b(?!\s*=[^=])", m.group(3)):
                bits |= names[n]
            out[(int(m.group(1)), int(m.group(2), 16))] = bits
    return out


def replaced():
    """functions with a C version, and those named in ALSO(...)"""
    text = "\n".join(open(p, encoding="utf-8").read() for p in glob.glob(os.path.join(ROOT, "src", "*.c")))
    out = [(int(b), int(a, 16)) for b, a in re.findall(r"^ENTRY\(f_(\d+)_([0-9A-F]{4})", text, re.M)]
    for m in re.finditer(r"^ALSO\(([^)]*)\)", text, re.M):
        out += [(int(b), int(a, 16)) for b, a in re.findall(r"f_(\d+)_([0-9A-F]{4})", m.group(1))]
    return out


def main():
    an = recomp.Analyzer(Rom(), recomp.load_config()).run()
    lv = Live(an, replaced())
    if len(sys.argv) > 1 and sys.argv[1] != "-v":
        for s in sys.argv[1:]:
            l = parse_loc(s)
            r, z = show(lv.out[l])
            u, uz = show(lv.uses[l])
            print("%s results still read: %s; zero page: %s" % (s, r, " ".join(z)))
            print("     inputs: %s; zero page: %s" % (u, " ".join(uz)))
        return 0
    left = Live(an, replaced(), True)
    bad = 0
    nmi_uses = lv.uses[(FIXED, an.rom.vectors()["nmi"])]
    for file, l, keeps, scratch, interrupt, read in entries():
        if interrupt or read:
            continue
        out = lv.out[l]
        missing = [n for i, n in enumerate(REGS) if left.out[l] >> i & 1 and n not in keeps]
        dead = [n for i, n in enumerate(REGS) if not out >> i & 1 and n in keeps]
        alive = ["%02X" % a for a in scratch if (left.out[l] | nmi_uses) >> 7 + a & 1 and a not in NMI_TEMPS]
        in_c = ["%02X" % a for a in scratch if out >> 7 + a & 1 and "%02X" % a not in alive]
        if missing or alive:
            bad += 1
            print("%s %d:%04X:" % (file, *l), "callers may read " + ", ".join(missing) if missing else "",
                  "scratch is read later: " + " ".join(alive) if alive else "")
        if "-v" in sys.argv and in_c:
            print("%s %d:%04X: scratch that the original of another C function reads:" % (file, *l), *in_c)
        if "-v" in sys.argv and dead:
            print("%s %d:%04X: nobody reads" % (file, *l), *dead)
    print("%d C functions checked, %d to look at" % (len(list(entries())), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
