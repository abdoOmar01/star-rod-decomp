"""Which results of a 6502 function can its callers still read?

  python tools/live.py            check every ENTRY in src/ (exit code 1 if one
                                  misses a register or calls a live variable scratch)
  python tools/live.py 62:C8DD    show one function
  python tools/live.py 62:C8DD/X  who reads this register or address afterwards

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
FAR_CALL = (FIXED, 0xD805)          # address and bank follow the call
NMI_TEMPS = (0x13, 0x14)            # used by nothing but the frame interrupt, set before read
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


# instructions that read a variable without needing its old value
HARMLESS = {(56, a) for a in (0xAB45, 0xAB4C, 0xAB58)}      # filled by EF90
# loops that fill variables: address -> what is filled when they end
FILLS = {(19, 0xA0E7): range(1, 6)}
# data in bank 18 that a wrong guess of the bank made look like code
GHOSTS = {(18, a) for a in (0x805B, 0x84DF, 0x851C, 0x851E, 0x8520, 0x90D6, 0x93FE, 0x9458, 0x97AF, 0x97EF, 0x987D, 0x9D01, 0x9E67)}


# Code whose caller is unknown (handlers of objects, found through tables) gets registers from
# it at most, never flags or temporaries: those hold what the object before it has left there.
HANDED_ON = A | X | Y
SAVES = {(FIXED, 0xC067): A, (FIXED, 0xC8DD): X, (FIXED, 0xF826): X | Y, (FIXED, 0xF862): X | Y}     # restored, but not as the last thing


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
    if mn in STORES and op in (0xC001, 0xE000, 0xE001):
        return 0, 0             # the mapper ignores the value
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


def saved_registers(an, f):
    """registers that a function puts on the stack first and takes back just before each return"""
    def mnemonics(at, n):
        out = []
        while len(out) < n and (ins := an.decode((f.loc[0], at))):
            out.append(ins.mn)
            at += ins.size
        return out
    head, regs, last = mnemonics(f.loc[1], 6), [], "PHA"
    for i, mn in enumerate(head):
        if mn == "PHA":
            regs.append({"TXA": X, "TYA": Y}.get(last, A))
        elif mn not in ("TXA", "TYA") or last != "PHA":
            break
        last = mn
    tail = {A: ["PLA"], X: ["PLA", "TAX"], Y: ["PLA", "TAY"]}
    while regs:
        want = [mn for r in reversed(regs) for mn in tail[r]] + ["RTS"]
        ends = [a for a in f.body if (ins := an.decode((f.loc[0], a))) and ins.mn == "RTS"]
        starts = {a for a in f.body if mnemonics(a, len(want)) == want}
        if ends and len(starts) == len(ends) and not any(e[1] in ("jump", "branch", "fall") for e in f.exits):
            return sum(regs)
        regs.pop()
    return 0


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
        self.saves = {l: r for l, f in an.funcs.items() if (r := saved_registers(an, f))} | SAVES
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
        if f.loc == FAR_CALL or f.loc in GHOSTS:            # callers of a far call call the target instead
            return [(f.loc[1], 0, 0, [], None, [], True, False)]
        callee = {}
        for site, loc, op in ((c[0], c[1], c[2]) for c in f.calls):
            callee[site] = [loc] if loc else by_addr.get(op, [])
            if op < 0xC000 and loc and an.entries[loc] in ("jsr", "xregion"):
                # never seen running: the bank was a guess, so prefer code there that has run
                callee[site] = [l for l in by_addr.get(op, []) if an.entries[l] == "coverage"] or callee[site]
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
                    calls, far = self.far_target(bank, a), True
                if (bank, nxt) in table_at:
                    calls = None        # inline table: the call never returns
                    use, kill = A, X | Y | NZ | C
                    wild = not self.table_targets(table_at[(bank, nxt)], bank, by_addr, tails)
                else:
                    go(nxt)
            elif ins.mn in BRANCHES:
                go(ins.target)
                go(nxt)
            elif ins.mn == "JMP" and ins.mode == "abs":
                go(ins.operand)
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
            if f.loc in self.saves and a - f.loc[1] < 8 and ins.mn in ("PHA", "TXA", "TYA"):
                use &= ~self.saves[f.loc]
            if ins.mn == "BIT" and self.only_n_v(bank, nxt):
                use &= ~A
            for z in FILLS.get((bank, a), ()):
                kill |= zp(z)
            if (bank, a) in HARMLESS:
                use &= ALLREG
            if far:
                use, kill = 0, A | NZ           # the bank switch on the way back
                for t in (0x10, 0x12, 0x16, 0x17):
                    kill |= zp(t)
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

    def far_target(self, bank, site):
        t = self.an.byte(bank, site + 3) | self.an.byte(bank, site + 4) << 8
        l = (FIXED if t >= 0xC000 else self.an.byte(bank, site + 5), t)
        if l not in self.an.funcs:
            print("far call at %d:%04X to unknown code %04X" % (bank, site, t))
            return []
        return [l]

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
                v = end.get(l[1], 0) & ~self.saves.get(l, 0)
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
                        anyone |= self.uses[o] & HANDED_ON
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
                                before |= anyone | HANDED_ON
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


    def why(self, loc, bit, known_only=False):
        """a way from the end of a function to an instruction that reads this register or variable"""
        start = {l: {c[0]: c for c in code} for l, code in self.fun.items()}
        self.pool = {l: set(p) for l, p in self.pool.items()}
        callers = {}
        wild_calls = []
        for l, code in self.fun.items():
            for a, use, kill, succ, calls, tails, ret, wild in code:
                for c in calls or []:
                    callers.setdefault(c, []).append((l, a, succ, kill))
                if (calls == [] or wild) and not known_only:
                    wild_calls.append((l, a, succ, kill))
                for t in tails:
                    callers.setdefault(t, []).append((l, a, None, 0))
        todo, seen, came = [("end", loc)], {("end", loc)}, {}

        def add(state, before):
            if state not in seen:
                seen.add(state)
                came[state] = before
                todo.append(state)
        def reader(l, depth=0):
            """the instruction in or below a function that reads it"""
            todo, seen = [(l, l[1])], set()
            while todo:
                l, a = todo.pop(0)
                if (l, a) in seen or a not in start[l]:
                    continue
                seen.add((l, a))
                _, use, kill, succ, calls, tails, ret, wild = start[l][a]
                if use & bit:
                    return "%d:%04X" % (l[0], a)
                for c in (calls or []) + ([] if kill & bit else tails):
                    if self.uses[c] & bit:
                        todo.append((c, c[1]))
                if calls and all(self.must[c] & bit for c in calls) or kill & bit:
                    continue
                if wild and any(self.uses[o] & bit & HANDED_ON for o in self.pool[l]):
                    return "%d:%04X (unknown target)" % (l[0], a)
                if calls == []:
                    return "%d:%04X (unknown target)" % (l[0], a)
                todo += [(l, t) for t in succ]
            return "?"
        while todo:
            s = todo.pop(0)
            if s[0] == "end":
                l = s[1]
                for o, a, succ, kill in callers.get(l, []) + [w for w in wild_calls if l in self.pool[w[0]]]:
                    if kill & bit:
                        continue
                    if not succ:
                        add(("end", o), s)
                    else:
                        for t in succ:
                            add((o, t), s)
                continue
            l, a = s
            if a not in start[l]:
                continue
            _, use, kill, succ, calls, tails, ret, wild = start[l][a]
            inner = [c for c in (calls or []) + ([] if kill & bit else tails) if self.uses[c] & bit]
            if use & bit or inner:
                chain = [("in", inner[0]), s] if inner else [s]
                while chain[-1] in came:
                    chain.append(came[chain[-1]])
                return (reader(inner[0]) + " " if inner else "") + " <- ".join("%s %d:%04X" % ((c[0] if c[0] == "in" else "end of",) + c[1] if c[0] in ("in", "end") else ("at",) + (c[0][0], c[1])) for c in chain)
            if calls:
                if all(self.must[c] & bit for c in calls):
                    continue
            if kill & bit:
                continue
            for t in succ:
                add((l, t), s)
            if not kill & bit and (ret or any(not self.must[t] & bit for t in tails)):
                add(("end", l), s)
            if wild:
                for o in self.pool[l] if not known_only else ():
                    if self.uses[o] & bit & HANDED_ON:
                        add((o, o[1]), s)
        return "nobody"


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
            l = parse_loc(s.split("/")[0])
            if ":" in s and "/" in s:       # 62:C0DA/X or 62:C0DA/16
                n = s.split("/")[1]
                print("%s: %s" % (s, lv.why(l, 1 << REGS.index(n) if n in REGS else zp(int(n, 16)))))
                continue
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
