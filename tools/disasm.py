"""Recursive-descent disassembler / control-flow analyzer for Kirby's Adventure (MMC3).

Locations are (bank, addr) with 8 KB banks: bank 62 for $C000-$FFFF (banks 62
and 63 are hard-wired there), the switchable bank number for $8000-$BFFF. The
address says which slot ($8000 or $A000) the bank is mapped in.

Analysis
--------
* Entries (function starts) come from vectors, JSR targets, jump tables,
  config hints, runtime coverage, cross-region transfers and TXS resume points.
* A function body is everything reachable from its entry through fallthrough,
  branches and JMP abs, without crossing into another entry or into the other
  ROM region ($8000 slot, $A000 slot, fixed).
* Which banks are mapped is tracked per slot by constant propagation (A/X/Y at
  calls to the bank select routines) and per-function summaries ("keeps
  bank" / "sets bank n"), so calls into another slot resolve to a bank. The
  `call_banks` hints in the config settle the rest.
* Some routines take parameters from the bytes after the call and return behind
  them (`inline_args`, `inline_lists` in the config): those bytes belong to the
  call instruction.
* Code shared by several bodies is split off into its own entry, so in the end
  every instruction belongs to exactly one function.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m6502 import Insn, OPS, MODE_LEN, BRANCHES  # noqa: E402
from rom import Rom, ROOT  # noqa: E402
from symbols import Symbols  # noqa: E402

try:
    import yaml
except ImportError:  # pragma: no cover
    yaml = None

FIXED = 62
# routines that map bank A -> slot (0: $8000, 1: $A000)
BANK_SELECT = {(FIXED, 0xD787): 0, (FIXED, 0xD796): 1, (FIXED, 0xF025): 0, (FIXED, 0xF02C): 0,
               (FIXED, 0xF04B): 1, (FIXED, 0xF052): 1}
FAR_CALL = (FIXED, 0xD805)      # followed by address and bank
UNSET = "unset"     # lattice bottom for bank entry state
ENTRY = "entry"     # symbolic: bank unchanged since function entry


def parse_loc(s):
    b, a = s.split(":")
    return (int(b), int(a, 16))


def fmt_loc(loc):
    return "%d:%04X" % loc


def region(addr):
    """0: $8000 slot, 1: $A000 slot, 2: fixed, None: not ROM."""
    if addr >= 0xC000:
        return 2
    if addr >= 0x8000:
        return (addr >> 13) & 1
    return None


def region_bank(ctx, addr):
    """Bank of an address given ctx = (bank at $8000, bank at $A000); None = unknown."""
    r = region(addr)
    if r is None:
        return None
    return FIXED if r == 2 else ctx[r]


def load_config(path=None):
    path = path or os.path.join(ROOT, "config", "star-rod.yaml")
    with open(path) as f:
        cfg = yaml.safe_load(f) or {}
    for k in ("entries", "coverage", "jump_tables", "data", "keeps_banks"):
        cfg[k] = cfg.get(k) or []
    cfg["names"] = cfg.get("names") or {}
    cfg["call_banks"] = cfg.get("call_banks") or {}
    return cfg


def load_coverage(paths):
    entries, executed = set(), set()
    for p in paths:
        p = p if os.path.isabs(p) else os.path.join(ROOT, p)
        if not os.path.exists(p):
            continue
        for line in open(p):
            parts = line.split()
            if len(parts) != 3:
                continue
            loc = (int(parts[1]), int(parts[2], 16))
            (entries if parts[0] == "E" else executed).add(loc)
    return entries, executed


def join2(a, b):
    return (join(a[0], b[0]), join(a[1], b[1]))


def join(a, b):
    if a == UNSET:
        return b
    if b == UNSET:
        return a
    return a if a == b else None


class State:
    """Abstract state for the bank-tracking dataflow."""
    __slots__ = ("a", "x", "y", "bank", "srca", "zp", "stack")

    def __init__(self, bank):
        self.a = self.x = self.y = None
        self.bank = bank
        self.srca = None    # ('tbl', base, idxreg) if A came from a table
        self.zp = {}        # zp addr -> src
        self.stack = ()     # abstract pushes (srcs)

    def copy(self):
        s = State(self.bank)
        s.a, s.x, s.y, s.srca = self.a, self.x, self.y, self.srca
        s.zp = dict(self.zp)
        s.stack = self.stack
        return s

    def key(self):
        return (self.a, self.x, self.y, self.bank, self.srca,
                tuple(sorted(self.zp.items())), self.stack)

    def join(self, o):
        s = State(tuple(x if x == y else None for x, y in zip(self.bank, o.bank)))
        s.a = self.a if self.a == o.a else None
        s.x = self.x if self.x == o.x else None
        s.y = self.y if self.y == o.y else None
        s.srca = self.srca if self.srca == o.srca else None
        s.zp = {k: v for k, v in self.zp.items() if o.zp.get(k) == v}
        s.stack = self.stack if self.stack == o.stack else ()
        return s


class Function:
    def __init__(self, loc):
        self.loc = loc
        self.body = []          # sorted list of instruction addresses
        self.entry_bank = (UNSET, UNSET)  # banks mapped on entry, per slot
        self.summary = (UNSET, UNSET)     # per slot: 'keep' | ('set', n) | None(top)
        self.calls = []          # (site_addr, callee_loc or None, target)
        self.exits = []          # (site_addr, kind, target_loc)
        self.unresolved = []     # (site_addr, text)
        self.jump_states = []    # (target loc, banks mapped at the jump)
        self.tables = []
        self.deps = None         # inputs of the last exploration


class Analyzer:
    def __init__(self, rom=None, cfg=None):
        self.rom = rom or Rom()
        self.cfg = cfg or load_config()
        self.cov_entries, self.cov_exec = load_coverage(self.cfg["coverage"])
        self.icache = {}
        self.widen = False
        self.entries = {}       # loc -> reason
        self.funcs = {}
        self.tables = []        # discovered jump tables (for the listing)
        self.names = {parse_loc(k): v for k, v in self.cfg["names"].items()}
        # routines called as `JSR routine` followed by an inline table of code
        # pointers (they pop the return address and JMP through the table)
        self.keeps = {parse_loc(x) for x in self.cfg["keeps_banks"]}
        self.call_banks = {parse_loc(k): tuple(v) for k, v in self.cfg["call_banks"].items()}
        self.inline_args = {parse_loc(k): v for k, v in (self.cfg.get("inline_args") or {}).items()}
        # ...followed by a count and that many entries of 3 bytes; the code goes on by a jump behind them
        self.inline_lists = {parse_loc(x) for x in self.cfg.get("inline_lists") or []}
        self.inline_table_fns = {parse_loc(x) for x in self.cfg.get("inline_table_routines") or []}

    # ---------- decoding ----------
    def byte(self, bank, addr):
        """Byte at addr, `bank` being the bank mapped in that address's slot."""
        return self.rom.byte(bank, addr)

    def decode(self, loc):
        if loc in self.icache:
            return self.icache[loc]
        bank, addr = loc
        try:
            data = bytes(self.byte(bank, (addr + i) & 0xFFFF) if addr + i <= 0xFFFF else 0
                         for i in range(3))
            ins = Insn(addr, data)
            if ins.mn == "JSR" and ins.operand >= 0xC000:
                callee = (FIXED, ins.operand)
                if callee in self.inline_args:
                    ins.size += self.inline_args[callee]
                elif callee in self.inline_lists:
                    ins.size += 1 + 3 * self.byte(bank, addr + 3)
            # do not let an instruction straddle a slot boundary
            if region(addr) != region(min(addr + ins.size - 1, 0xFFFF)):
                ins = None
        except ValueError:
            ins = None
        self.icache[loc] = ins
        return ins

    def valid_code(self, loc, n=4):
        """Heuristic: n instructions decode cleanly (or end in a terminator)."""
        bank, addr = loc
        if addr < 0x8000 or bank is None:
            return False
        for _ in range(n):
            ins = self.decode((bank, addr))
            if ins is None or ins.mn == "BRK":
                return False
            if ins.mn in ("RTS", "RTI", "JMP") or ins.mn == "JSR" and (FIXED, ins.operand) in self.inline_table_fns:
                return True
            addr += ins.size
            if addr > 0xFFFF:
                return False
        return True

    # ---------- entries ----------
    def add_entry(self, loc, reason):
        if loc[0] is None or loc[1] < 0x8000:
            return False
        if self.decode(loc) is None:
            return False
        if loc not in self.entries:
            self.entries[loc] = reason
            self.funcs[loc] = Function(loc)
            return True
        return False

    def seed(self):
        v = self.rom.vectors()
        self.add_entry((FIXED, v["reset"]), "reset")
        self.add_entry((FIXED, v["nmi"]), "nmi")
        self.add_entry((FIXED, v["irq"]), "irq")
        for e in self.cfg["entries"]:
            self.add_entry(parse_loc(e), "config")
        for loc in self.cov_entries:
            self.add_entry(loc, "coverage")
        for jt in self.cfg["jump_tables"]:
            bank = jt["bank"]
            lo, hi = int(str(jt["lo"]), 16), int(str(jt["hi"]), 16)
            stride = jt.get("stride") or (2 if hi == lo + 1 else 1)
            for i in range(jt["count"]):
                t = self.byte(bank, lo + i * stride) | (self.byte(bank, hi + i * stride) << 8)
                if jt.get("rts"):
                    t = (t + 1) & 0xFFFF
                r = region(t)
                if r is None:
                    continue
                tb = FIXED if r == 2 else bank if r == region(lo) else jt.get("target_bank", bank)
                self.add_entry((tb, t), "table")

    # ---------- body exploration + dataflow ----------
    def same_region(self, a, b):
        return region(a) == region(b)

    def explore(self, f):
        """explore_now(), skipped when nothing it depends on has changed."""
        if f.deps is not None and f.deps == self.dependencies(f):
            self.tables.extend(f.tables)
            return
        n = len(self.tables)
        self.explore_now(f)
        f.tables = self.tables[n:]
        f.deps = self.dependencies(f)

    def dependencies(self, f):
        """Everything outside f that explore_now(f) reads."""
        callees = {c[1] for c in f.calls} | {e[2] for e in f.exits}
        bank = f.loc[0]
        near = set(f.body)
        for a in f.body:          # addresses a body can continue to
            ins = self.decode((bank, a))
            if ins:
                near.add(a + ins.size)
                if ins.target is not None:
                    near.add(ins.target)
        return (f.entry_bank,
                {c: (self.funcs[c].summary if c in self.funcs else None, c in self.inline_table_fns)
                 for c in callees if c},
                {a for a in near if (bank, a) in self.entries})

    def explore_now(self, f):
        """Compute body and run bank dataflow. Returns set of new entries."""
        new = set()
        fbank, faddr = f.loc
        own = region(faddr)      # the slot this function's own bank sits in
        start = [ENTRY, ENTRY]
        if own != 2:
            start[own] = fbank
        states = {faddr: State(tuple(start))}
        work = [faddr]
        body = set()
        calls, exits, unresolved = [], [], []
        ret_banks = []
        jump_states = []         # (target loc, banks at the jump)
        tables = []

        def resolve(banks):
            return tuple((None if e == UNSET else e) if b == ENTRY else b
                         for b, e in zip(banks, f.entry_bank))

        def flow(addr, st):
            old = states.get(addr)
            if old is None:
                states[addr] = st
                work.append(addr)
            else:
                j = old.join(st)
                if j.key() != old.key():
                    states[addr] = j
                    work.append(addr)

        def transfer_target(st, target):
            """Bank a jump/call target is in, or None."""
            r = region(target)
            if r is None:
                return None
            if r == 2:
                return FIXED
            if r == own:
                return fbank
            return resolve(st.bank)[r]

        def apply_summary(st, callee):
            s = st.copy()
            s.a = s.x = s.y = None
            s.srca = None
            s.zp = {}
            s.stack = ()
            if callee in BANK_SELECT:
                b = list(s.bank)
                b[BANK_SELECT[callee]] = None if st.a is None else st.a & 63
                s.bank = tuple(b)
                return s
            summ = self.funcs[callee].summary if callee in self.funcs else (None, None)
            b = list(s.bank)
            for i in (0, 1):
                if summ[i] == UNSET or summ[i] == "keep":
                    pass  # optimistic until summary known
                elif isinstance(summ[i], tuple):
                    b[i] = summ[i][1]
                else:
                    b[i] = None
            s.bank = tuple(b)
            return s

        def tail(addr, st, kind, target_loc):
            exits.append((addr, kind, target_loc))
            jump_states.append((target_loc, resolve(st.bank)))
            if target_loc and target_loc in self.funcs:
                ret_banks.append(apply_summary(st, target_loc).bank)
            else:
                ret_banks.append((None, None))

        while work:
            addr = work.pop()
            st = states[addr]
            loc = (fbank, addr)
            ins = self.decode(loc)
            body.add(addr)
            if ins is None:
                continue
            s = st.copy()
            mn, mode, op = ins.mn, ins.mode, ins.operand
            nxt = addr + ins.size

            # ---- abstract effects ----
            if mn == "LDA":
                s.a = op if mode == "imm" else None
                s.srca = None
                if mode in ("abx", "aby") and op >= 0x8000:
                    s.srca = ("tbl", op, mode[2])
                elif mode == "abs" and op >= 0x8000:
                    s.srca = ("abs", op)
            elif mn == "LDX":
                s.x = op if mode == "imm" else None
            elif mn == "LDY":
                s.y = op if mode == "imm" else None
            elif mn == "TAX":
                s.x = s.a
            elif mn == "TAY":
                s.y = s.a
            elif mn == "TXA":
                s.a, s.srca = s.x, None
            elif mn == "TYA":
                s.a, s.srca = s.y, None
            elif mn == "INX":
                s.x = None if s.x is None else (s.x + 1) & 0xFF
            elif mn == "DEX":
                s.x = None if s.x is None else (s.x - 1) & 0xFF
            elif mn == "INY":
                s.y = None if s.y is None else (s.y + 1) & 0xFF
            elif mn == "DEY":
                s.y = None if s.y is None else (s.y - 1) & 0xFF
            elif mn == "PHA":
                s.stack = (s.stack + (s.srca if s.srca else ("val", s.a),))[-8:]
            elif mn in ("PLA",):
                s.stack = s.stack[:-1]
                s.a, s.srca = None, None
            elif mn in ("PHP",):
                s.stack = (s.stack + (("p",),))[-8:]
            elif mn in ("PLP",):
                s.stack = s.stack[:-1]
            elif mn in ("STA", "STX", "STY"):
                val = {"STA": s.a, "STX": s.x, "STY": s.y}[mn]
                if mode == "zp" and mn == "STA":
                    if s.srca:
                        s.zp[op] = s.srca
                    else:
                        s.zp.pop(op, None)
                elif mode == "zp":
                    s.zp.pop(op, None)
            elif mn in ("ADC", "SBC", "AND", "ORA", "EOR", "ASL", "LSR", "ROL", "ROR") and mode in ("imm", "zp", "zpx", "abs", "abx", "aby", "izx", "izy", "acc"):
                if mode == "acc" or mn in ("ADC", "SBC", "AND", "ORA", "EOR"):
                    s.a, s.srca = None, None
                if mode == "zp":
                    s.zp.pop(op, None)
            elif mn in ("INC", "DEC") and mode == "zp":
                s.zp.pop(op, None)
            elif mn == "TXS":
                if self.add_entry((fbank, nxt), "txs"):
                    new.add((fbank, nxt))

            # ---- control flow ----
            if mn == "JSR":
                tb = transfer_target(s, op)
                if tb is None:
                    unresolved.append((addr, "JSR $%04X with unknown bank" % op))
                    callee = None
                else:
                    callee = (tb, op)
                    if self.add_entry(callee, "jsr"):
                        new.add(callee)
                    if callee not in self.funcs:
                        callee = None
                calls.append((addr, callee, op, resolve(s.bank)))
                if callee == FAR_CALL:
                    t = self.byte(fbank, addr + 3) | self.byte(fbank, addr + 4) << 8
                    far = (FIXED if t >= 0xC000 else self.byte(fbank, addr + 5), t)
                    if far[0] <= FIXED and self.add_entry(far, "far"):
                        new.add(far)
                if callee in self.inline_lists:
                    if self.add_entry((fbank, nxt), "list"):
                        new.add((fbank, nxt))
                    exits.append((addr, "inline-list", None))
                    ret_banks.append((None, None))
                    continue
                if callee in self.inline_table_fns:
                    for t in self.inline_table(f, nxt, tables):
                        if self.add_entry(t, "table"):
                            new.add(t)
                    exits.append((addr, "inline-table", None))
                    ret_banks.append((None, None))
                    continue
                if callee:
                    after = apply_summary(s, callee)
                else:              # unknown callee: assume it keeps the banks
                    after = s.copy()
                    after.a = after.x = after.y = after.srca = None
                flow(nxt, after)
            elif mn in BRANCHES:
                for t in (ins.target, nxt):
                    if not self.same_region(t, addr) or (t != faddr and (fbank, t) in self.entries):
                        tl = (transfer_target(s, t), t)
                        if tl[0] is not None and self.add_entry(tl, "xregion"):
                            new.add(tl)
                        tail(addr, s, "branch", tl)
                    else:
                        flow(t, s.copy())
            elif mn == "JMP" and mode == "abs":
                t = op
                if not self.same_region(t, addr) or (t != faddr and (fbank, t) in self.entries):
                    tb = transfer_target(s, t)
                    tl = (tb, t)
                    if tb is None:
                        unresolved.append((addr, "JMP $%04X with unknown bank" % t))
                    elif self.add_entry(tl, "xregion"):
                        new.add(tl)
                    tail(addr, s, "jump", tl if tb is not None else None)
                else:
                    flow(t, s)
            elif mn == "JMP" and mode == "ind":
                tgt = self.jump_table_from_ptr(f, s, op, tables, addr)
                for t in tgt:
                    if self.add_entry(t, "table"):
                        new.add(t)
                exits.append((addr, "ind", None))
                ret_banks.append((None, None))
            elif mn == "RTS":
                if len(s.stack) >= 2 and s.stack[-1][0] == "tbl" and s.stack[-2][0] == "tbl":
                    tgt = self.rts_table(f, s, tables, addr)
                    for t in tgt:
                        if self.add_entry(t, "table"):
                            new.add(t)
                    exits.append((addr, "rts-table", None))
                    ret_banks.append((None, None))
                else:
                    ret_banks.append(s.bank)
            elif mn in ("RTI", "BRK"):
                pass
            else:
                if not self.same_region(nxt, addr) or (fbank, nxt) in self.entries and nxt != faddr:
                    tl = (fbank, nxt)
                    if self.same_region(nxt, addr) and tl in self.entries:
                        tail(addr, s, "fall", tl)
                    else:
                        tail(addr, s, "fall", None)
                else:
                    flow(nxt, s)

        f.body = sorted(body)
        f.calls = calls
        f.exits = exits
        f.unresolved = unresolved
        # summary
        summ = [UNSET, UNSET]
        for banks in ret_banks:
            for i, b in enumerate(banks):
                v = "keep" if b == ENTRY else None if b is None else ("set", b)
                if summ[i] == UNSET:
                    summ[i] = v
                elif summ[i] != v:
                    summ[i] = None
        if own != 2:
            summ[own] = "keep"   # code cannot return through a slot it unmapped
        if f.loc in self.keeps:
            summ = ["keep", "keep"]
        if self.widen:           # late rounds: a value that still changes is unknown
            summ = [n if o in (UNSET, n) else None for o, n in zip(f.summary, summ)]
        f.summary = tuple(summ)
        f.jump_states = jump_states
        self.tables.extend(tables)
        return new

    def _table_targets(self, f, bank_ctx, lo, hi, idx_stride, rts, tables, site):
        """Enumerate a table of code pointers. Returns list of locs."""
        out = []
        if hi == lo + 1:
            stride, count = 2, 128
        else:
            stride = 1
            count = hi - lo if 0 < hi - lo <= 128 else 32
        limit = 0x10000
        r = region(lo)
        for i in range(count):
            a_lo, a_hi = lo + i * stride, hi + i * stride
            if a_hi > 0xFFFF or a_lo < 0x8000 or a_hi >= limit:
                break
            if region(a_lo) != r or region(a_hi) != r:
                break
            tb = region_bank(bank_ctx, a_lo)
            if tb is None:
                break
            t = self.byte(tb, a_lo) | (self.byte(tb, a_hi) << 8)
            if rts:
                t = (t + 1) & 0xFFFF
            ttb = region_bank(bank_ctx, t)
            if ttb is None or not self.valid_code((ttb, t)):
                break
            out.append((ttb, t))
            # a table usually ends where the first code it points to begins
            if t > lo and region(t) == r and ttb == tb:
                limit = min(limit, t)
        if out:
            tables.append({"site": fmt_loc((f.loc[0], site)), "lo": "%04X" % lo, "hi": "%04X" % hi,
                           "bank": region_bank(bank_ctx, lo), "count": len(out), "rts": rts})
        return out

    def inline_table(self, f, start, tables):
        """Word table right after a JSR; ends where the first target begins."""
        bank = f.loc[0]
        out = []
        pos, limit = start, start + 2 * (self.cfg.get("inline_table_sizes") or {}).get(fmt_loc((bank, start)), 64)
        while pos + 1 < limit and pos + 1 <= 0xFFFF:
            if region(pos) != region(start):
                break
            t = self.byte(bank, pos) | (self.byte(bank, pos + 1) << 8)
            tb = bank if region(t) == region(start) else FIXED if region(t) == 2 else None
            if tb is None or not self.valid_code((tb, t)):
                break
            out.append((tb, t))
            pos += 2
            if tb == bank:
                limit = min(limit, min(x[1] for x in out if x[0] == bank and x[1] >= start) if any(
                    x[0] == bank and x[1] >= start for x in out) else limit)
        if out:
            tables.append({"site": fmt_loc((bank, start)), "lo": "%04X" % start, "hi": "%04X" % (start + 1),
                           "bank": bank, "count": len(out), "rts": False, "inline": True})
        return out

    def detect_inline_table_fn(self, f):
        """Pops its return address (2 PLA before any push/call) and ends in JMP (ind)."""
        bank, addr = f.loc
        pulls = 0
        for _ in range(16):
            ins = self.decode((bank, addr))
            if ins is None:
                return False
            if ins.mn == "PLA":
                pulls += 1
            elif ins.mn in ("PHA", "PHP", "JSR", "RTS", "RTI", "BRK") or ins.mn in BRANCHES:
                break
            elif ins.mn == "JMP":
                return pulls >= 2 and ins.mode == "ind"
            addr += ins.size
        if pulls < 2:
            return False
        return any(self.decode((bank, a)) and self.decode((bank, a)).mn == "JMP" and
                   self.decode((bank, a)).mode == "ind" for a in f.body)

    def jump_table_from_ptr(self, f, s, ptr, tables, site):
        if ptr > 0xFE:
            return []
        lo_src, hi_src = s.zp.get(ptr), s.zp.get(ptr + 1)
        if not lo_src or not hi_src or lo_src[0] != "tbl" or hi_src[0] != "tbl":
            return []
        return self._table_targets(f, self.context(f, s), lo_src[1], hi_src[1], 1, False, tables, site)

    @staticmethod
    def context(f, s):
        """Banks mapped at a point in f, with entry banks filled in."""
        return tuple((None if e == UNSET else e) if b == ENTRY else b
                     for b, e in zip(s.bank, f.entry_bank))

    def rts_table(self, f, s, tables, site):
        hi_src, lo_src = s.stack[-2], s.stack[-1]
        return self._table_targets(f, self.context(f, s), lo_src[1], hi_src[1], 1, True, tables, site)

    # ---------- driver ----------
    def run(self, max_rounds=200):
        self.seed()
        for rnd in range(max_rounds):
            self.widen = rnd >= 12
            self.tables = []
            before = (len(self.entries),
                      tuple((k, self.funcs[k].summary, self.funcs[k].entry_bank) for k in sorted(self.funcs)))
            # banks mapped on entry = join over callers and jumps
            entry_banks = {}
            for f in list(self.funcs.values()):
                for (_site, callee, _t, banks) in f.calls:
                    if callee:
                        entry_banks[callee] = join2(entry_banks.get(callee, (UNSET, UNSET)), banks)
                for (tl, banks) in f.jump_states:
                    if tl:
                        entry_banks[tl] = join2(entry_banks.get(tl, (UNSET, UNSET)), banks)
            for loc, f in self.funcs.items():
                eb = entry_banks.get(loc, (UNSET, UNSET))
                if self.entries[loc] in ("reset", "nmi", "irq", "config", "txs"):
                    eb = (None, None)
                hint = self.call_banks.get(loc)
                if hint:
                    eb = tuple(e if h is None else h for h, e in zip(hint, eb))
                if self.widen:
                    eb = tuple(n if o in (UNSET, n) else None for o, n in zip(f.entry_bank, eb))
                f.entry_bank = eb
            for loc in sorted(self.funcs):
                self.explore(self.funcs[loc])
            for loc, fn in self.funcs.items():
                if fn.body and self.detect_inline_table_fn(fn):
                    self.inline_table_fns.add(loc)
            self.split_shared()
            after = (len(self.entries),
                     tuple((k, self.funcs[k].summary, self.funcs[k].entry_bank) for k in sorted(self.funcs)))
            if after == before:
                break
        else:
            raise RuntimeError("analysis did not converge in %d rounds" % max_rounds)
        self.rounds = rnd + 1
        # final exploration with the final entry set
        self.tables = []
        for loc in sorted(self.funcs):
            self.explore(self.funcs[loc])
        assert not self.split_shared(), "bodies still overlap"
        return self

    def split_shared(self):
        """Promote code reachable from several bodies to its own entry.

        The place to split is where control flow enters shared code: an edge
        whose target belongs to more functions than its source."""
        owners = {}
        for loc, f in self.funcs.items():
            for a in f.body:
                owners.setdefault((loc[0], a), set()).add(loc)
        shared = {k for k, v in owners.items() if len(v) > 1}
        if not shared:
            return False
        heads = set()
        for loc, f in self.funcs.items():
            bank = loc[0]
            for a in f.body:
                ins = self.decode((bank, a))
                if ins is None:
                    continue
                succ = []
                if ins.mn not in ("JMP", "RTS", "RTI", "BRK"):
                    succ.append(a + ins.size)
                if ins.target is not None and ins.mn != "JSR":
                    succ.append(ins.target)
                for t in succ:
                    if (bank, t) in shared and owners[(bank, t)] != owners[(bank, a)]:
                        heads.add((bank, t))
        changed = False
        for h in sorted(heads):
            changed |= self.add_entry(h, "shared")
        if not changed:
            for h in sorted(shared):
                if self.add_entry(h, "shared"):
                    return True
        return changed

    # ---------- reporting ----------
    def code_bytes(self):
        """Map (bank, addr) -> insn start covering bytes."""
        owner = {}
        for loc, f in self.funcs.items():
            for a in f.body:
                ins = self.decode((loc[0], a))
                if ins is None:
                    continue
                for i in range(ins.size):
                    owner.setdefault((loc[0], a + i), (loc[0], a))
        return owner

    def stats(self):
        owner = self.code_bytes()
        per_bank = [0] * (FIXED + 1)
        for (b, a) in owner:
            per_bank[b] += 1
        cov_missing = [loc for loc in self.cov_exec if loc not in owner]
        unresolved = [(fmt_loc((f.loc[0], s)), t) for f in self.funcs.values() for (s, t) in f.unresolved]
        return {
            "functions": len(self.funcs),
            "code_bytes_per_bank": per_bank,
            "code_bytes_total": sum(per_bank),
            "coverage_insns": len(self.cov_exec),
            "coverage_not_in_static_code": len(cov_missing),
            "unresolved": unresolved,
            "jump_tables": len(self.tables),
        }

    def name(self, loc):
        if loc in self.names:
            return self.names[loc]
        if loc in self.funcs:
            return "f_%d_%04X" % loc
        return None

    def to_json(self):
        return {
            "functions": [
                {
                    "loc": fmt_loc(loc),
                    "name": self.name(loc),
                    "reason": self.entries[loc],
                    "entry_bank": f.entry_bank,
                    "summary": f.summary,
                    "body": ["%04X" % a for a in f.body],
                }
                for loc, f in sorted(self.funcs.items())
            ],
            "jump_tables": self.tables,
        }


# ---------- listing ----------
def write_listing(an, outdir):
    os.makedirs(outdir, exist_ok=True)
    syms = Symbols(an.cfg)
    owner = an.code_bytes()
    starts = {}
    for loc, f in an.funcs.items():
        for a in f.body:
            ins = an.decode((loc[0], a))
            if ins:
                starts[(loc[0], a)] = ins
    # branch/jump targets get local labels
    targets = set()
    for (b, a), ins in starts.items():
        t = ins.target
        if t is not None and ins.mn != "JSR":
            tb = b if region(t) == region(a) else None
            if tb is not None:
                targets.add((tb, t))

    data_ranges = set()
    for r in an.cfg["data"]:
        b, rng = r.split(":")
        s0, e0 = (int(x, 16) for x in rng.split("-"))
        for a in range(s0, e0 + 1):
            data_ranges.add((int(b), a))
    emitted = {loc for loc, ins in starts.items()
               if loc not in data_ranges and all(owner.get((loc[0], loc[1] + i)) == loc for i in range(ins.size))}

    def label_for(loc):
        if loc not in emitted:
            return None
        n = an.name(loc)
        if n:
            return n
        if loc in targets:
            return "L_%d_%04X" % loc
        return None

    slots = {loc for loc in starts}
    for bank in range(FIXED + 1):
        # a bank is listed at the address its code runs at (data banks: $8000)
        base = 0xC000 if bank == FIXED else 0x8000
        if bank != FIXED:
            n8 = sum(1 for (b, a) in slots if b == bank and a < 0xA000)
            nA = sum(1 for (b, a) in slots if b == bank and a >= 0xA000)
            if nA > n8:
                base = 0xA000
        end = base + (0x4000 if bank == FIXED else 0x2000)
        lines = ["; Kirby's Adventure - bank %d ($%04X-$%04X)" % (bank, base, end - 1),
                 "; generated by tools/disasm.py", ""]
        for name, (addr, size) in sorted(syms.defs.items(), key=lambda kv: kv[1]):
            lines.append("%-16s = $%04X%s" % (name, addr, "  ; %d bytes" % size if size > 1 else ""))
        lines += ["", "        .bank %d" % bank, "        .org $%04X" % base, ""]
        a = base
        pending_data = []

        def flush():
            for i in range(0, len(pending_data), 16):
                chunk = pending_data[i:i + 16]
                lines.append("        .db " + ",".join("$%02X" % x for _, x in chunk) +
                             "  ; %04X" % chunk[0][0])
            pending_data.clear()

        while a < end:
            loc = (bank, a)
            ins = starts.get(loc)
            if ins and loc in emitted:
                flush()
                lab = label_for(loc)
                if lab:
                    if loc in an.funcs:
                        lines.append("")
                        lines.append("; ---- %s (%s) ----" % (lab, an.entries[loc]))
                    lines.append("%s:" % lab)

                def lab16(x, ins=ins, a=a):
                    if ins.mode in ("rel",) or (ins.mn in ("JMP", "JSR") and ins.mode == "abs"):
                        tb = FIXED if x >= 0xC000 else bank if region(x) == region(a) else None
                        if tb is not None:
                            return label_for((tb, x))
                    return None
                def operand_label(x, ins=ins):
                    if ins.mode == "rel" or (ins.mn in ("JMP", "JSR") and ins.mode == "abs"):
                        return lab16(x)
                    if ins.mode in ("imm", "imp", "acc"):
                        return None
                    sym = syms.lookup(x)
                    if sym and ins.mode in ("abs", "abx", "aby", "ind") and x < 0x100:
                        sym = "a:" + sym   # keep the absolute encoding
                    return sym
                text = ins.fmt(operand_label)
                cmt = "%04X: %s" % (a, ins.bytes.hex(" ").upper())
                if (ins.mn in ("JSR", "JMP") and ins.mode == "abs" and 0x8000 <= ins.operand < 0xC000
                        and region(ins.operand) != region(a)):
                    calls = [c for f in an.funcs.values() if f.loc[0] == bank for c in f.calls if c[0] == a]
                    if calls and calls[0][1]:
                        cmt += "  -> bank %d" % calls[0][1][0]
                    else:
                        cmt += "  -> bank ?"
                lines.append("        %-28s; %s" % (text, cmt))
                for i in range(len(ins.bytes), ins.size):
                    pending_data.append((a + i, an.byte(bank, a + i)))
                flush()
                a += ins.size
            else:
                pending_data.append((a, an.byte(bank, a)))
                a += 1
        flush()
        with open(os.path.join(outdir, "bank%d.asm" % bank), "w") as f:
            f.write("\n".join(lines) + "\n")


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--rom", default=None)
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "asm"))
    ap.add_argument("--json", default=os.path.join(ROOT, "build", "codemap.json"))
    args = ap.parse_args()
    rom = Rom(args.rom) if args.rom else Rom()
    rom.check()
    an = Analyzer(rom).run()
    write_listing(an, args.out)
    os.makedirs(os.path.dirname(args.json), exist_ok=True)
    with open(args.json, "w") as f:
        json.dump(an.to_json(), f, indent=1)
    st = an.stats()
    print("functions: %d, jump tables: %d, rounds: %d" % (st["functions"], st["jump_tables"], an.rounds))
    print("code bytes per bank:", {b: n for b, n in enumerate(st["code_bytes_per_bank"]) if n}, "total", st["code_bytes_total"],
          "(%.1f%% of PRG)" % (100.0 * st["code_bytes_total"] / 0x80000))
    print("runtime coverage insns: %d, not found statically: %d" % (st["coverage_insns"], st["coverage_not_in_static_code"]))
    print("unresolved transfers: %d" % len(st["unresolved"]))
    for u in st["unresolved"][:80]:
        print("  ", *u)


if __name__ == "__main__":
    main()
