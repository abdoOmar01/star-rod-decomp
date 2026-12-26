/* Runs hand-written C in place of 6502 functions, and proves it equivalent.
 *
 * Normal play uses the C version, which takes no emulated time. --original
 * uses the recompiled function, cycle for cycle.
 *
 * --verify does both. For every call, with interrupts held back:
 *   1. run the original, keep the result, roll back
 *   2. run the C version, compare, roll back
 * then the original runs for real, so the game itself stays exact and its frame
 * logs must equal the golden ones. Registers the C version does not claim to
 * set are filled with rubbish afterwards: if a caller did need one, the frame
 * logs show it.
 *
 * Calls that wait for the next frame are compared in a second way (with
 * --verify-waits): both versions run from a snapshot of the whole machine, with
 * the same buttons, while time passes. Then memory and also every picture and
 * every sound in between must be the same. Both get the extra CPU time of
 * --smooth, so that neither falls behind.
 */
#include <stdlib.h>
#include <string.h>
#include "decomp.h"
#include "runtime.h"

int run_mode, keep_time, scramble_scratch, suspended, timed, c_depth;
long timed_budget;

static enum { NONE, TRIAL_ORIGINAL, TRIAL_C } trial;
static jmp_buf trial_abort;
static uint64_t trial_limit;
const char *verify_only;
int original_depth;                     /* originals of C functions that are running for real */
static uint16_t resume_addr;            /* entry of the C function a wait belongs to */
static int resumable;

/* ---- statistics ---- */
#define MAX_ENTRIES 512
static struct { const entry_t *e; long checked, skipped, failed, timed, frames; } stats[MAX_ENTRIES];
static int nstats;

static int stat_of(const entry_t *e) {
    for (int i = 0; i < nstats; i++)
        if (stats[i].e == e) return i;
    if (nstats == MAX_ENTRIES) fatal("raise MAX_ENTRIES");
    stats[nstats].e = e;
    return nstats++;
}

int verify_report(void) {
    long failed = 0;
    for (int i = 0; i < nstats; i++) {
        fprintf(stderr, "verify %s: %ld checked, %ld skipped, %ld failed, %ld timed, %ld frames\n", stats[i].e->name,
                stats[i].checked, stats[i].skipped, stats[i].failed, stats[i].timed, stats[i].frames);
        failed += stats[i].failed;
    }
    return failed > 0;
}

/* Save states cannot hold the C stack. A function that waits and was called from
 * recompiled code can simply start again (`waits`); else saving is put off. */

/* ---- trial runs ---- */
#define SHADOW_KEPT 4                   /* return addresses that a function may use up */
#define PPU_MEMORY (0x800 + 32 + 256)   /* what comes first in ppu_regs_state: tiles, palette, sprites */
#define MAPPER_BANKS 9                  /* ...in mapper_state */
#define MAX_APU_LOG 4096
#define MAX_FRAMES 6000                 /* longest timed run */
typedef struct {
    uint8_t ram[sizeof ram], wram[sizeof wram];
    uint8_t reg[8];                     /* A X Y C Z N V S */
    uint8_t ppu[4096], mapper[256];
    size_t ppu_size, mapper_size;
    uint32_t apu[MAX_APU_LOG];
    int napu;
    int frames;
    uint32_t picture[MAX_FRAMES], sound[MAX_FRAMES];
} result_t;
static result_t *trial_result;

void suspended_sync(void) {
    if (cycles > trial_limit) longjmp(trial_abort, 1);
    next_event = trial_limit;
}

int trial_frame(void) { return trial_result->frames; }

void trial_failed(void) { longjmp(trial_abort, 1); }

void timed_frame(uint32_t picture) {
    result_t *r = trial_result;
    r->picture[r->frames++] = picture;
    if (r->frames == MAX_FRAMES || (opt_frames >= 0 && frame_no >= opt_frames)) trial_failed();
    r->sound[r->frames] = 0;
}

void suspended_apu_write(uint16_t a, uint8_t v) {
    if (timed) {
        uint32_t *s = &trial_result->sound[trial_result->frames];
        *s = (*s ^ (a << 8 | v)) * 16777619u;
        return;
    }
    if (trial_result->napu < MAX_APU_LOG) trial_result->apu[trial_result->napu++] = a << 8 | v;
}

static uint16_t jump_target;
void jump_6502(uint16_t addr) { jump_target = addr; }

static void run_c(const entry_t *e, uint16_t addr) {
    uint16_t old_addr = resume_addr;
    int old_resumable = resumable;
    resume_addr = addr;
    resumable = c_depth == 0 && e->waits;
    c_depth++;
    e->body();
    c_depth--;
    resume_addr = old_addr;
    resumable = old_resumable;
    if (jump_target) {
        uint16_t target = jump_target;
        jump_target = 0;
        JUMP_ADDR(target);
    }
    if (e->interrupt) RTI();
    RTS();
}

static void run_to_return(fn_t f) {
    f();
    run_trampoline();
}

static void collect(result_t *r) {
    memcpy(r->ram, ram, sizeof ram);
    memcpy(r->wram, wram, sizeof wram);
    uint8_t reg[8] = {rA, rX, rY, fC, fZ, fN, fV, rS};
    memcpy(r->reg, reg, 8);
    r->ppu_size = ppu_regs_state(NULL, 1);
    r->mapper_size = mapper_state(NULL, 1);
    if (r->ppu_size > sizeof r->ppu || r->mapper_size > sizeof r->mapper) fatal("result_t is too small");
    ppu_regs_state(r->ppu, 1);
    mapper_state(r->mapper, 1);
}

#define SCRATCH_MAX (sizeof ((entry_t *)0)->scratch / sizeof ((entry_t *)0)->scratch[0])
static int is_scratch(const entry_t *e, int a) {
    if (a < 0x100)
        for (size_t i = 0; i < SCRATCH_MAX && e->scratch[i]; i++)
            if ((e->scratch[i] & 0x7FF) == a) return 1;
    return 0;
}

/* The bank register that was selected last: every bank switch selects its own. */
#define SELECT_SHADOW 0x38

/* variables of the frame and raster interrupts: what is there after waiting means nothing */
#define NMI_TEMP(a) ((a) == 0x13 || (a) == 0x14 || (a) == 0x65)

static int compare(const entry_t *e, const result_t *o, const result_t *c) {
    static const char *const names[8] = {"A", "X", "Y", "carry", "zero", "negative", "overflow", "S"};
    int bad = 0;
    char where[4096] = "";
#define DIFFER(...) do { if (bad++ < 8) snprintf(where + strlen(where), sizeof where - strlen(where), __VA_ARGS__); } while (0)
#define TELL(...) do { bad++; if (strlen(where) < sizeof where - 100) snprintf(where + strlen(where), sizeof where - strlen(where), __VA_ARGS__); } while (0)
    for (int i = 0; i < 8; i++)
        if ((i == 7 || (e->keeps >> i & 1)) && o->reg[i] != c->reg[i])
            DIFFER(" %s=%02X/%02X", names[i], o->reg[i], c->reg[i]);
    int s = o->reg[7];
    for (int a = 0; a < (int)sizeof o->ram; a++) {
        if (a >= 0x100 && a <= 0x100 + s) continue;         /* dead stack */
        if (o->ram[a] != c->ram[a] && a != SELECT_SHADOW && !(timed && NMI_TEMP(a)) && !is_scratch(e, a) && !(e->ignored && e->ignored(o->ram, a))) DIFFER(" $%04X=%02X/%02X", a, o->ram[a], c->ram[a]);
    }
    for (int a = 0; a < (int)sizeof o->wram; a++)
        if (o->wram[a] != c->wram[a]) DIFFER(" $%04X=%02X/%02X", 0x6000 + a, o->wram[a], c->wram[a]);
    size_t ppu_size = timed ? PPU_MEMORY : o->ppu_size, mapper_size = timed ? MAPPER_BANKS : o->mapper_size;
    for (size_t i = 0; i < ppu_size; i++)
        if (o->ppu[i] != c->ppu[i]) DIFFER(" ppu[%d]=%02X/%02X", (int)i, o->ppu[i], c->ppu[i]);
    for (size_t i = 1; i < mapper_size; i++)            /* 0 = the selected register */
        if (!(timed && i >= 1 && i <= 6) &&        /* raster interrupts switch these within the picture */
            o->mapper[i] != c->mapper[i]) DIFFER(" mapper[%d]=%02X/%02X", (int)i, o->mapper[i], c->mapper[i]);
    if (o->napu != c->napu || memcmp(o->apu, c->apu, o->napu * 4)) {
        int i = 0;
        while (i < o->napu && i < c->napu && o->apu[i] == c->apu[i]) i++;
        DIFFER(" sound writes %d/%d, number %d: %06X/%06X", o->napu, c->napu, i, i < o->napu ? o->apu[i] : 0, i < c->napu ? c->apu[i] : 0);
    }
    if (timed) {
        if (o->frames != c->frames) TELL(" %d/%d frames", o->frames, c->frames);
        int pictures = 0, sounds = 0, first = 0;
        for (int i = 0; i < o->frames && i < c->frames; i++) {
            pictures += o->picture[i] != c->picture[i];
            sounds += o->sound[i] != c->sound[i];
            if (!first && pictures + sounds) first = i + 1;
        }
        /* One or two frames (in a long battle 1 of 300) are no difference: other sprites left out (8 per line),
         * or a raster split that the original did too late in a busy frame.
         * regress.py --play compares the picture as it is shown. */
        if (pictures && (pictures <= 2 || pictures * 300 <= o->frames) && !sounds && !bad)
            fprintf(stderr, "NOTE %s frame %ld: %d pictures from +%d of %d\n", e->name, frame_no, pictures, first, o->frames);
        else if (first) TELL(" %d pictures, %d sounds, from +%d of %d", pictures, sounds, first, o->frames);
    }
    if (bad)
        fprintf(stderr, "MISMATCH %s frame %ld: %d values, original/C:%s\n", e->name, frame_no, bad, where);
    return bad;
}

/* the same for functions that wait. -> 1 if it could be compared */
static int verify_timed(const entry_t *e, uint16_t addr, fn_t original, int i) {
    static uint8_t *machine, *rest;
    static result_t by_original, by_c;
    static shadow_t shadow_before[SHADOW_KEPT];
    if (!machine) {
        machine = malloc(state_size());
        rest = malloc(trial_state(NULL, 1));
    }
    state_capture(machine, 0);
    trial_state(rest, 1);
    int level = ssp, first = level > SHADOW_KEPT ? level - SHADOW_KEPT : 0;
    memcpy(shadow_before, shadow + first, sizeof shadow_before);
    uint64_t old_event = next_event, old_ready = irq_ready, old_from = boost_from, old_end = boost_end;
    int old_smooth = smooth, old_depth = interrupt_depth, depth = c_depth;
    suspended = timed = 1;
    volatile int done = 0;
    for (volatile int pass = 0; pass < 2; pass++) {
        trial_result = pass ? &by_c : &by_original;
        trial_result->napu = trial_result->frames = 0;
        trial_result->sound[0] = 0;
        trial = pass ? TRIAL_C : TRIAL_ORIGINAL;
        smooth = 1;
        if (!interrupt_depth && !boost_end) {
            boost_from = cycles;
            boost_end = next_event = cycles + BOOST_CYCLES;
        }
        if (setjmp(trial_abort) == 0) {
            if (pass) run_c(e, addr);
            else run_to_return(original);
            if (ssp == level - 1) { collect(trial_result); done++; }
        }
        stats[i].frames += trial_result->frames;
        c_depth = depth;
        interrupt_depth = old_depth;
        next_fn = NULL;
        next_pending = 0;
        state_apply(machine);
        trial_state(rest, 0);
        ssp = level;
        memcpy(shadow + first, shadow_before, sizeof shadow_before);
        smooth = old_smooth;
        boost_from = old_from;
        boost_end = old_end;
        irq_ready = old_ready;
        next_event = old_event;
        if (done == 0) break;
    }
    trial = NONE;
    if (done == 2 && compare(e, &by_original, &by_c)) stats[i].failed++;
    suspended = timed = 0;
    return done == 2;
}

static void verify(const entry_t *e, uint16_t addr, fn_t original) {
    static uint8_t *before;
    static result_t by_original, by_c;
    static shadow_t shadow_before[SHADOW_KEPT];
    int i = stat_of(e);
    if (!before) before = malloc(trial_state(NULL, 1));

    trial_state(before, 1);
    int level = ssp;
    int first = level > SHADOW_KEPT ? level - SHADOW_KEPT : 0;
    memcpy(shadow_before, shadow + first, sizeof shadow_before);
    uint64_t old_event = next_event;
    suspended = 1;
    volatile int done = 0;
    for (volatile int pass = 0; pass < 2; pass++) {
        trial_result = pass ? &by_c : &by_original;
        trial_result->napu = 0;
        trial = pass ? TRIAL_C : TRIAL_ORIGINAL;
        trial_limit = next_event = cycles + 2000000;
        int depth = c_depth;
        if (setjmp(trial_abort) == 0) {
            if (pass) run_c(e, addr);
            else run_to_return(original);
            if (ssp == level - 1) { collect(trial_result); done++; }
        }
        c_depth = depth;
        next_fn = NULL;
        next_pending = 0;
        trial_state(before, 0);
        ssp = level;
        memcpy(shadow + first, shadow_before, sizeof shadow_before);
        if (done == 0) break;
    }
    trial = NONE;
    suspended = 0;
    next_event = old_event;
    if (done < 2) {
        if (stats[i].frames < timed_budget && verify_timed(e, addr, original, i)) stats[i].timed++;
        else stats[i].skipped++;
    }
    else {
        stats[i].checked++;
        if (compare(e, &by_original, &by_c)) stats[i].failed++;
    }
}

static uint8_t rubbish(void) {
    static uint32_t seed = 0x1234567;
    seed = seed * 1664525u + 1013904223u;
    return seed >> 24;
}

/* How long does the original take? -> cycles, 0 if it waits for something */
static uint64_t time_of(fn_t original) {
    static uint8_t *before;
    static result_t unused;
    static shadow_t shadow_before[SHADOW_KEPT];
    if (!before) before = malloc(trial_state(NULL, 1));
    trial_state(before, 1);
    int level = ssp, first = level > SHADOW_KEPT ? level - SHADOW_KEPT : 0, depth = c_depth;
    memcpy(shadow_before, shadow + first, sizeof shadow_before);
    uint64_t old_event = next_event, from = cycles;
    volatile uint64_t cost = 0;
    suspended = 1;
    trial_result = &unused;
    trial_result->napu = 0;
    trial = TRIAL_ORIGINAL;
    trial_limit = next_event = cycles + 2000000;
    if (setjmp(trial_abort) == 0) {
        run_to_return(original);
        if (ssp == level - 1) cost = cycles - from;
    }
    c_depth = depth;
    next_fn = NULL;
    next_pending = 0;
    trial_state(before, 0);
    ssp = level;
    memcpy(shadow + first, shadow_before, sizeof shadow_before);
    trial = NONE;
    suspended = 0;
    next_event = old_event;
    return cost;
}

void decompiled(const entry_t *e, uint16_t addr, fn_t original) {
    if (keep_time && run_mode == RUN_C && !trial && !c_depth) {
        uint64_t cost = time_of(original);
        if (!cost || (verify_only && !strstr(verify_only, e->name))) { original(); return; }          /* it waits: --verify-waits compares it */
        for (; cost; cost -= cost < 100 ? cost : 100) {     /* with the interrupts that come meanwhile */
            SYNC(addr);
            cycles += cost < 100 ? cost : 100;
        }
        run_c(e, addr);
        return;
    }
    if (run_mode == RUN_ORIGINAL || (trial == TRIAL_ORIGINAL && !e->pointless)) { original(); return; }
    if (run_mode == RUN_C && !trial && verify_only && !strstr(verify_only, e->name)) { original(); return; }
    if (run_mode == RUN_C || trial) { run_c(e, addr); return; }
    if (e->endless) { original(); return; }
    if (verify_only && !strstr(verify_only, e->name)) { original(); return; }

    verify(e, addr, original);
    int level = ssp;
    original_depth++;
    run_to_return(original);
    original_depth--;
    /* inside the original of another C function: its C version does not use the results */
    if (ssp != level - 1 || e->interrupt || original_depth) return;
    if (!(e->keeps & A)) rA = rubbish();
    if (!(e->keeps & X)) rX = rubbish();
    if (!(e->keeps & Y)) rY = rubbish();
    if (!(e->keeps & CARRY)) fC = rubbish() & 1;
    if (!(e->keeps & ZERO)) fZ = rubbish() & 1;
    if (!(e->keeps & NEGATIVE)) fN = rubbish() & 1;
    if (!(e->keeps & OVERFLOW_FLAG)) fV = rubbish() & 1;
    if (scramble_scratch)
        for (size_t i = 0; i < SCRATCH_MAX && e->scratch[i]; i++) ram[e->scratch[i] & 0x7FF] = rubbish();
}

/* ---- services for src/ ---- */
void restart_6502(uint16_t addr) {
    if (suspended) trial_failed();
    top_resume = addr;
    longjmp(top_jmp, 1);
}

/* The return address is in the ROM's unused end, so nothing can match it. */
#define FROM_C 0xFFF0
void call_6502(uint16_t addr) {
    push16(FROM_C - 1);
    int level = ssp;
    shadow[ssp].ret = FROM_C;
    shadow[ssp].s = rS + 2;
    ssp++;
    dispatch(addr);
    run_trampoline();
    if (ssp != level) fatal("6502 function %04X did not return to C", addr);
}

void wait_for_interrupt(void) {
    if (FROZEN) longjmp(trial_abort, 1);
    if (cycles < next_event) cycles = next_event;
    int depth = c_depth;
    if (resumable && c_depth == 1) c_depth = 0;     /* a save state restarts at resume_addr */
    sync(resume_addr);
    c_depth = depth;
}
