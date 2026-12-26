/* CPU state, control-flow runtime and the fallback 6502 interpreter. */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "runtime.h"
#include "wide.h"
#include "decomp.h"

uint8_t rA, rX, rY, rS = 0xFD;
uint8_t fC, fZ, fN, fV, fI = 1, fD;
uint8_t ram[0x800];
uint64_t cycles;
uint64_t next_event;

#define SHADOW_MAX 4096
shadow_t shadow[SHADOW_MAX];
int ssp;
uint16_t next_addr;
int next_pending;
fn_t next_fn;

int verbose;
int force_interp;
uint64_t stat_interp_calls, stat_interp_insns, stat_dispatch, stat_irqs;

/* interpreter fallbacks taken while running recompiled code: (bank, addr) */
#define MISS_MAX 4096
static uint32_t misses[MISS_MAX];
static int nmisses;

static void note_miss(int bank, uint16_t addr) {
    uint32_t key = ((bank & 0xFF) << 16) | addr;
    for (int i = 0; i < nmisses; i++)
        if (misses[i] == key) return;
    if (nmisses < MISS_MAX) misses[nmisses++] = key;
    if (verbose) fprintf(stderr, "interpreter fallback at %d:%04X\n", bank, addr);
}

void runtime_stats(void) {
    fprintf(stderr, "dispatch calls: %llu, interpreter entries: %llu, interpreted insns: %llu, distinct fallback sites: %d\n",
            (unsigned long long)stat_dispatch, (unsigned long long)stat_interp_calls,
            (unsigned long long)stat_interp_insns, nmisses);
    fprintf(stderr, "raster IRQs: %llu\n", (unsigned long long)stat_irqs);
    for (int i = 0; i < nmisses && i < 50; i++)
        fprintf(stderr, "  fallback %d:%04X\n", misses[i] >> 16, misses[i] & 0xFFFF);
}

/* ---- coverage: instructions executed by the interpreter ---- */
static uint8_t cov_exec[PRG_BANKS][0x4000];   /* 1 = instruction start executed */
static uint8_t cov_entry[PRG_BANKS][0x4000];  /* 1 = entered via call/jump/dispatch */
static int cov_dirty;

static void cov_mark_entry(uint16_t a) {
    if (a < 0x8000) return;
    cov_entry[bank_of(a)][a & 0x3FFF] = 1;
    cov_dirty = 1;
}

void coverage_write(const char *path) {
    if (!cov_dirty) return;
    /* merge with existing file content */
    static uint8_t old_exec[PRG_BANKS][0x4000], old_entry[PRG_BANKS][0x4000];
    FILE *f = fopen(path, "r");
    if (f) {
        char kind; int b; unsigned a;
        while (fscanf(f, " %c %d %x", &kind, &b, &a) == 3) {
            if (b < 0 || b >= PRG_BANKS) continue;
            if (kind == 'X') old_exec[b][a & 0x3FFF] = 1;
            else if (kind == 'E') old_entry[b][a & 0x3FFF] = 1;
        }
        fclose(f);
    }
    f = fopen(path, "w");
    if (!f) return;
    for (int b = 0; b < PRG_BANKS; b++) {
        uint16_t base = b == FIXED_BANK ? 0xC000 : 0x8000;
        for (int i = 0; i < 0x4000; i++) {
            if (cov_entry[b][i] || old_entry[b][i]) fprintf(f, "E %d %04X\n", b, base + i);
            if (cov_exec[b][i] || old_exec[b][i]) fprintf(f, "X %d %04X\n", b, base + i);
        }
    }
    fclose(f);
}

/* the last instructions of the interpreter, for crash reports */
static struct { uint16_t pc; uint8_t bank, a, x, y, s; } trail[256];
static uint8_t trail_at;

void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "fatal: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n  A=%02X X=%02X Y=%02X S=%02X banks=%d,%d ssp=%d cycles=%llu\n",
            rA, rX, rY, rS, prg_bank[0], prg_bank[1], ssp, (unsigned long long)cycles);
    va_end(ap);
    if (verbose && force_interp)
        for (int i = 256 - 160; i < 256; i++) {
            uint8_t k = trail_at + i;
            fprintf(stderr, "%s%d:%04X A%02X X%02X Y%02X S%02X", i % 5 ? "  " : "\n  ", trail[k].bank, trail[k].pc, trail[k].a, trail[k].x, trail[k].y, trail[k].s);
        }
    fputc('\n', stderr);
    runtime_shutdown();
    va_start(ap, fmt);
    show_fatal(fmt, ap);
    va_end(ap);
    exit(1);
}

/* ---- control flow ---- */
void rts_slow(uint16_t resume) {
    for (int k = ssp - 2; k >= 0; k--) {
        if (shadow[k].ret == resume && shadow[k].s == rS) { ssp = k; return; }  /* unwind */
    }
    /* RTS used as a computed jump */
    next_addr = resume;
    next_pending = 1;
}

void rti_slow(uint16_t resume) { rts_slow(resume); }

jmp_buf top_jmp;
uint16_t top_resume;

void txs_check(uint16_t next_pc) {
    int old = ssp, n = 0;
    while (n < ssp && rS < shadow[n].s) n++;
    ssp = n;
    if (n == 0 && old > 0) {
        /* stack reset: every live C frame is dead, restart from top level */
        if (suspended) trial_failed();
        top_resume = next_pc;
        longjmp(top_jmp, 1);
    }
}

void run_trampoline(void) {
    while (next_fn || next_pending) {
        if (ssp > 0 && shadow[ssp - 1].s <= rS) { ssp--; return; }     /* our caller goes on with the jump */
        if (next_fn) {
            fn_t f = next_fn;
            next_fn = 0;
            f();
        } else {
            next_pending = 0;
            dispatch(next_addr);
        }
    }
}

void dispatch(uint16_t addr) {
    stat_dispatch++;
    fn_t f = force_interp ? NULL : lookup_fn(bank_of(addr), addr);
    if (f) f();
    else {
        if (!force_interp) note_miss(bank_of(addr), addr);
        interp(addr);
    }
}

static void interrupt(uint16_t pc, uint16_t vector) {
    push16(pc);
    push(get_p(0));
    fI = 1;
    CYC(7);
    int lvl = ssp;
    shadow[ssp].ret = pc;
    shadow[ssp].s = rS + 3;
    ssp++;
    uint16_t vec = rd(vector) | (rd(vector + 1) << 8);
    dispatch(vec);
    run_trampoline();
    if (ssp != lvl) fatal("interrupt handler did not return normally (ssp %d, expected %d)", ssp, lvl);
}

int interrupt_depth;

void do_nmi(uint16_t pc) {
    interrupt_depth++;
    interrupt(pc, 0xFFFA);
    interrupt_depth--;
    wide_nmi_done();
}

void do_irq(uint16_t pc) {
    stat_irqs++;
    interrupt_depth++;
    interrupt(pc, 0xFFFE);
    interrupt_depth--;
}

void bad_opcode(uint16_t pc) {
    fatal("illegal opcode $%02X at %04X (bank %d)", rd(pc), pc, bank_of(pc));
}

/* ---- interpreter ---- */

/* Call compiled code from the interpreter. Returns 1 if the interpreter must
 * return to its caller, else sets *pc to the resume address. */
static int interp_callout(fn_t f, int base, uint16_t *pc) {
    f();
    run_trampoline();
    while (next_fn || next_pending) {       /* the frame was dead */
        if (ssp <= base) return 1;
        run_trampoline();
    }
    if (ssp < base) return 1;
    *pc = shadow[ssp].ret;
    return 0;
}

/* The interpreter jumps to pc. -> 1 if it must return to the trampoline that
 * called it: compiled code goes on there, or the frame is dead. */
static int interp_jump(int base, uint16_t pc) {
    while (ssp > base && shadow[ssp - 1].s <= rS) ssp--;
    if (ssp > base) return 0;
    fn_t f = force_interp ? NULL : lookup_fn(bank_of(pc), pc);
    if (!f && !(base > 0 && shadow[base - 1].s <= rS)) return 0;
    if (f) next_fn = f;
    else { next_addr = pc; next_pending = 1; }
    return 1;
}

static uint8_t hook_at[0x2000];      /* bitmap: some bank has a hook at this address */

void hooks_init(void) {
    for (const hook_t *h = hook_table; h->fn; h++) hook_at[h->addr >> 3] |= 1 << (h->addr & 7);
}

static void run_hooks(uint16_t pc) {
    for (const hook_t *h = hook_table; h->fn; h++)
        if (h->addr == pc && h->bank == bank_of(pc)) h->fn();
}

void interp(uint16_t pc) {
    int base = ssp;
    cov_mark_entry(pc);
    stat_interp_calls++;
    for (;;) {
        if (hook_at[pc >> 3] >> (pc & 7) & 1) run_hooks(pc);
        SYNC(pc);
        stat_interp_insns++;
        trail[trail_at].pc = pc; trail[trail_at].bank = bank_of(pc); trail[trail_at].a = rA; trail[trail_at].x = rX; trail[trail_at].y = rY; trail[trail_at++].s = rS;
        uint8_t op = rd(pc);
        if (pc >= 0x8000) { cov_exec[bank_of(pc)][pc & 0x3FFF] = 1; cov_dirty = 1; }
        uint8_t b1 = rd(pc + 1);
        uint16_t w = b1 | (rd(pc + 2) << 8);
        uint16_t ea;
        uint8_t m;

#define ZP      (ea = b1)
#define ZPX     (ea = (uint8_t)(b1 + rX))
#define ZPY     (ea = (uint8_t)(b1 + rY))
#define ABS     (ea = w)
#define ABX     (ea = w + rX)
#define ABY     (ea = w + rY)
#define ABXR    (PX(w, rX), ea = w + rX)
#define ABYR    (PX(w, rY), ea = w + rY)
#define IZX     (ea = rd16zp((uint8_t)(b1 + rX)))
#define IZY     (ea = rd16zp(b1) + rY)
#define IZYR    (PX(rd16zp(b1), rY), ea = rd16zp(b1) + rY)
#define LOAD(r, mode, c, len) { CYC(c); mode; r = rd(ea); NZ(r); pc += len; break; }
#define STORE(r, mode, c, len) { CYC(c); mode; wr(ea, r); pc += len; break; }
#define ALU(fn, mode, c, len) { CYC(c); mode; fn(rd(ea)); pc += len; break; }
#define RMW(fn, mode, c, len) { CYC(c); mode; m = rd(ea); m = fn(m); wr(ea, m); pc += len; break; }
#define BRANCH(cond) { CYC(2); if (cond) { uint16_t t = pc + 2 + (int8_t)b1; \
        CYC(1 + (((pc + 2) ^ t) >> 8 != 0)); pc = t; } else pc += 2; break; }

        switch (op) {
        /* loads */
        case 0xA9: CYC(2); rA = b1; NZ(rA); pc += 2; break;
        case 0xA5: LOAD(rA, ZP, 3, 2)
        case 0xB5: LOAD(rA, ZPX, 4, 2)
        case 0xAD: LOAD(rA, ABS, 4, 3)
        case 0xBD: LOAD(rA, ABXR, 4, 3)
        case 0xB9: LOAD(rA, ABYR, 4, 3)
        case 0xA1: LOAD(rA, IZX, 6, 2)
        case 0xB1: LOAD(rA, IZYR, 5, 2)
        case 0xA2: CYC(2); rX = b1; NZ(rX); pc += 2; break;
        case 0xA6: LOAD(rX, ZP, 3, 2)
        case 0xB6: LOAD(rX, ZPY, 4, 2)
        case 0xAE: LOAD(rX, ABS, 4, 3)
        case 0xBE: LOAD(rX, ABYR, 4, 3)
        case 0xA0: CYC(2); rY = b1; NZ(rY); pc += 2; break;
        case 0xA4: LOAD(rY, ZP, 3, 2)
        case 0xB4: LOAD(rY, ZPX, 4, 2)
        case 0xAC: LOAD(rY, ABS, 4, 3)
        case 0xBC: LOAD(rY, ABXR, 4, 3)
        /* stores */
        case 0x85: STORE(rA, ZP, 3, 2)
        case 0x95: STORE(rA, ZPX, 4, 2)
        case 0x8D: STORE(rA, ABS, 4, 3)
        case 0x9D: STORE(rA, ABX, 5, 3)
        case 0x99: STORE(rA, ABY, 5, 3)
        case 0x81: STORE(rA, IZX, 6, 2)
        case 0x91: STORE(rA, IZY, 6, 2)
        case 0x86: STORE(rX, ZP, 3, 2)
        case 0x96: STORE(rX, ZPY, 4, 2)
        case 0x8E: STORE(rX, ABS, 4, 3)
        case 0x84: STORE(rY, ZP, 3, 2)
        case 0x94: STORE(rY, ZPX, 4, 2)
        case 0x8C: STORE(rY, ABS, 4, 3)
        /* ALU */
#define ALUGROUP(base, fn) \
        case base + 0x09: CYC(2); fn(b1); pc += 2; break; \
        case base + 0x05: ALU(fn, ZP, 3, 2) \
        case base + 0x15: ALU(fn, ZPX, 4, 2) \
        case base + 0x0D: ALU(fn, ABS, 4, 3) \
        case base + 0x1D: ALU(fn, ABXR, 4, 3) \
        case base + 0x19: ALU(fn, ABYR, 4, 3) \
        case base + 0x01: ALU(fn, IZX, 6, 2) \
        case base + 0x11: ALU(fn, IZYR, 5, 2)
#define F_ORA(v) (rA |= (v), NZ(rA))
#define F_AND(v) (rA &= (v), NZ(rA))
#define F_EOR(v) (rA ^= (v), NZ(rA))
#define F_CMP(v) op_cmp(rA, (v))
        ALUGROUP(0x00, F_ORA)
        ALUGROUP(0x20, F_AND)
        ALUGROUP(0x40, F_EOR)
        ALUGROUP(0x60, op_adc)
        ALUGROUP(0xC0, F_CMP)
        ALUGROUP(0xE0, op_sbc)
        case 0xE0: CYC(2); op_cmp(rX, b1); pc += 2; break;
        case 0xE4: CYC(3); op_cmp(rX, rd(b1)); pc += 2; break;
        case 0xEC: CYC(4); op_cmp(rX, rd(w)); pc += 3; break;
        case 0xC0: CYC(2); op_cmp(rY, b1); pc += 2; break;
        case 0xC4: CYC(3); op_cmp(rY, rd(b1)); pc += 2; break;
        case 0xCC: CYC(4); op_cmp(rY, rd(w)); pc += 3; break;
        case 0x24: CYC(3); op_bit(rd(b1)); pc += 2; break;
        case 0x2C: CYC(4); op_bit(rd(w)); pc += 3; break;
        /* shifts / inc / dec */
#define RMWGROUP(base, fn) \
        case base + 0x06: RMW(fn, ZP, 5, 2) \
        case base + 0x16: RMW(fn, ZPX, 6, 2) \
        case base + 0x0E: RMW(fn, ABS, 6, 3) \
        case base + 0x1E: RMW(fn, ABX, 7, 3)
        RMWGROUP(0x00, op_asl)
        RMWGROUP(0x20, op_rol)
        RMWGROUP(0x40, op_lsr)
        RMWGROUP(0x60, op_ror)
        RMWGROUP(0xC0, op_dec)
        RMWGROUP(0xE0, op_inc)
        case 0x0A: CYC(2); rA = op_asl(rA); pc += 1; break;
        case 0x2A: CYC(2); rA = op_rol(rA); pc += 1; break;
        case 0x4A: CYC(2); rA = op_lsr(rA); pc += 1; break;
        case 0x6A: CYC(2); rA = op_ror(rA); pc += 1; break;
        case 0xE8: CYC(2); rX++; NZ(rX); pc += 1; break;
        case 0xCA: CYC(2); rX--; NZ(rX); pc += 1; break;
        case 0xC8: CYC(2); rY++; NZ(rY); pc += 1; break;
        case 0x88: CYC(2); rY--; NZ(rY); pc += 1; break;
        /* transfers */
        case 0xAA: CYC(2); rX = rA; NZ(rX); pc += 1; break;
        case 0x8A: CYC(2); rA = rX; NZ(rA); pc += 1; break;
        case 0xA8: CYC(2); rY = rA; NZ(rY); pc += 1; break;
        case 0x98: CYC(2); rA = rY; NZ(rA); pc += 1; break;
        case 0xBA: CYC(2); rX = rS; NZ(rX); pc += 1; break;
        case 0x9A: CYC(2); rS = rX; pc += 1; txs_check(pc); if (ssp < base) {
                /* our own frame is dead; keep running, unwinding will sort it out */ }
            break;
        /* stack */
        case 0x48: CYC(3); push(rA); pc += 1; break;
        case 0x08: CYC(3); push(get_p(1)); pc += 1; break;
        case 0x68: CYC(4); rA = pull(); NZ(rA); pc += 1; break;
        case 0x28: CYC(4); set_p(pull()); IRQ_CHECK(); pc += 1; break;
        /* flags */
        case 0x18: CYC(2); fC = 0; pc += 1; break;
        case 0x38: CYC(2); fC = 1; pc += 1; break;
        case 0x58: CYC(2); fI = 0; IRQ_CHECK(); pc += 1; break;
        case 0x78: CYC(2); fI = 1; pc += 1; break;
        case 0xB8: CYC(2); fV = 0; pc += 1; break;
        case 0xD8: CYC(2); fD = 0; pc += 1; break;
        case 0xF8: CYC(2); fD = 1; pc += 1; break;
        case 0xEA: CYC(2); pc += 1; break;
        /* branches */
        case 0x10: BRANCH(!fN)
        case 0x30: BRANCH(fN)
        case 0x50: BRANCH(!fV)
        case 0x70: BRANCH(fV)
        case 0x90: BRANCH(!fC)
        case 0xB0: BRANCH(fC)
        case 0xD0: BRANCH(!fZ)
        case 0xF0: BRANCH(fZ)
        /* jumps */
        case 0x4C: {
            CYC(3);
            if (bank_of(pc) != bank_of(w)) cov_mark_entry(w);   /* static analysis may not know the bank */
            pc = w;
            if (interp_jump(base, pc)) return;
            fn_t f = force_interp ? NULL : lookup_fn(bank_of(pc), pc);
            if (f) { if (interp_callout(f, base, &pc)) return; }
            break;
        }
        case 0x6C: {
            CYC(5);
            /* 6502 page-wrap bug */
            uint16_t hi = (w & 0xFF00) | ((w + 1) & 0xFF);
            pc = rd(w) | (rd(hi) << 8);
            cov_mark_entry(pc);
            if (interp_jump(base, pc)) return;
            fn_t f = force_interp ? NULL : lookup_fn(bank_of(pc), pc);
            if (f) { if (interp_callout(f, base, &pc)) return; }
            break;
        }
        case 0x20: {
            CYC(6);
            uint16_t resume = pc + 3;
            /* frames whose return address was taken from the stack will never return */
            while (ssp > base && shadow[ssp - 1].s <= rS) ssp--;
            push16(pc + 2);
            shadow[ssp].ret = resume;
            shadow[ssp].s = rS + 2;
            ssp++;
            pc = w;
            cov_mark_entry(pc);
            fn_t f = force_interp ? NULL : lookup_fn(bank_of(pc), pc);
            if (f) { if (interp_callout(f, base, &pc)) return; }
            break;
        }
        case 0x60: case 0x40: {
            uint16_t resume;
            if (op == 0x60) { CYC(6); resume = pull16() + 1; }
            else { CYC(6); set_p(pull()); IRQ_CHECK(); resume = pull16(); }
            int k;
            for (k = ssp - 1; k >= 0; k--)
                if (shadow[k].ret == resume && shadow[k].s == rS) break;
            pc = resume;
            if (k >= 0) {
                ssp = k;
                if (k < base) return;
            } else {
                cov_mark_entry(pc);  /* computed jump target */
                if (interp_jump(base, pc)) return;
            }
            break;
        }
        case 0x00:
            fatal("BRK at %04X", pc);
            break;
        default:
            bad_opcode(pc);
        }
    }
}
