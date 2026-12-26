/* Glue between hand-written C (src/) and recompiled 6502 code, see decomp.c.
 *
 *   ENTRY(f_62_C067, .keeps = X | Y) { wait_frame(); }
 *
 * replaces the 6502 function at bank 62, $C067. The body passes registers
 * (rA, rX, rY, fC...) to a normal C function and stores its result back.
 * tools/recomp.py finds these lines and routes every call here. */
#ifndef DECOMP_H
#define DECOMP_H
#include "nes.h"

enum { A = 1, X = 2, Y = 4, CARRY = 8, ZERO = 16, NEGATIVE = 32, OVERFLOW_FLAG = 64 };

typedef struct {
    const char *name;
    uint16_t addr;
    void (*body)(void);
    int keeps;              /* registers and flags callers rely on: results, or left unchanged */
    int waits;              /* waits for the next frame; safe to start again from its entry */
    int interrupt;          /* ends with RTI */
    int endless;            /* never returns: not compared as a whole */
    int pointless;          /* only takes time: leave it out of trial runs too */
    int (*ignored)(const uint8_t *memory, int a);   /* this address may differ */
    uint16_t scratch[40];   /* zero page temporaries that callers do not read back; ZERO_PAGE_0 = $0000 */
} entry_t;

#define ZERO_PAGE_0 0x800       /* its mirror: a 0 ends the list */

#define ENTRY(fn, ...)                                                        \
    static void fn##_body(void);                                              \
    const entry_t fn##_entry = {.name = #fn, .body = fn##_body, __VA_ARGS__}; \
    static void fn##_body(void)

/* other 6502 functions that the C code above or below makes unnecessary */
#define ALSO(...)

enum { RUN_C, RUN_ORIGINAL, RUN_VERIFY };
extern int run_mode;
extern int keep_time;                   /* RUN_C, but every function takes as long as the original */
extern int scramble_scratch;            /* --verify: also destroy .scratch after each call */
extern int suspended;                   /* trial run: rolled back afterwards, nothing is shown or heard */
extern int timed;                       /* trial run in which time passes nevertheless */
#define FROZEN (suspended && !timed)    /* no time passes */
extern long timed_budget;               /* frames spent on each function that waits, 0 = do not compare them */
void timed_frame(uint32_t picture);     /* at the end of each frame of such a run */
extern const char *verify_only;          /* names of the functions to compare, NULL = all */
extern int original_depth;
extern int c_depth;                     /* C functions on the stack that a save state cannot capture */

void decompiled(const entry_t *e, uint16_t addr, fn_t original);   /* called by generated code */
void trial_failed(void) __attribute__((noreturn));     /* it cannot be compared */
void suspended_sync(void);
void suspended_apu_write(uint16_t a, uint8_t v);
int trial_frame(void);
int verify_report(void);                /* number of mismatches */

/* ---- for src/ ---- */
void call_6502(uint16_t addr);
void jump_6502(uint16_t addr);           /* go on there when the C function has returned */
void restart_6502(uint16_t addr) __attribute__((noreturn));    /* forget what is running and go on there */
void wait_for_interrupt(void);          /* let time pass until something may have changed */

#endif
