/* Save states.
 *
 * A state is captured at an instruction boundary (inside sync(), with the
 * address of the next instruction). Restoring loads CPU/RAM/PPU/APU/IO state
 * and restarts execution from the top level at that address with an empty
 * shadow stack: the C frames of the original run do not exist any more, so
 * every later RTS into them is taken as a computed jump, which the runtime
 * already handles. 6502-visible behaviour (RAM, cycles) is unchanged.
 */
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "runtime.h"
#include "wide.h"

#define MAGIC "SRSTATE1"

static size_t cpu_state(uint8_t *buf, int save, uint16_t *pc) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, rA);
    STATE_FIELD(buf, o, save, rX);
    STATE_FIELD(buf, o, save, rY);
    STATE_FIELD(buf, o, save, rS);
    STATE_FIELD(buf, o, save, fC);
    STATE_FIELD(buf, o, save, fZ);
    STATE_FIELD(buf, o, save, fN);
    STATE_FIELD(buf, o, save, fV);
    STATE_FIELD(buf, o, save, fI);
    STATE_FIELD(buf, o, save, fD);
    STATE_FIELD(buf, o, save, ram);
    STATE_FIELD(buf, o, save, cycles);
    STATE_FIELD(buf, o, save, wram);
    STATE_FIELD(buf, o, save, *pc);
    return o;
}

static size_t all_state(uint8_t *buf, int save, uint16_t *pc) {
    size_t o = 8;
    if (buf && save) memcpy(buf, MAGIC, 8);
    o += cpu_state(buf ? buf + o : NULL, save, pc);
    o += ppu_state(buf ? buf + o : NULL, save);
    o += apu_state(buf ? buf + o : NULL, save);
    o += mapper_state(buf ? buf + o : NULL, save);
    o += io_state(buf ? buf + o : NULL, save);
    o += wide_state(buf ? buf + o : NULL, save);
    return o;
}

/* for trial runs: no time passes, so picture and sound stay as they are */
size_t trial_state(uint8_t *buf, int save) {
    size_t o = 0;
    uint16_t pc = 0;
    o += cpu_state(buf, save, &pc);
    o += ppu_regs_state(buf ? buf + o : NULL, save);
    o += mapper_state(buf ? buf + o : NULL, save);
    o += io_state(buf ? buf + o : NULL, save);
    o += wide_trial_state(buf ? buf + o : NULL, save);
    return o;
}

size_t state_size(void) {
    uint16_t pc = 0;
    return all_state(NULL, 1, &pc);
}

void state_capture(uint8_t *buf, uint16_t pc) {
    all_state(buf, 1, &pc);
}

void state_apply(const uint8_t *buf) {
    uint16_t pc = 0;
    all_state((uint8_t *)buf, 0, &pc);
}

void state_restore(const uint8_t *buf) {
    if (memcmp(buf, MAGIC, 8) != 0) fatal("not a save state");
    uint16_t pc = 0;
    all_state((uint8_t *)buf, 0, &pc);
    irq_ready = 0;
    next_event = 0;  /* run sync() before the first instruction (pending NMI etc.) */
    boost_end = 0;
    top_resume = pc;
    longjmp(top_jmp, 1);
}

int state_save_file(const char *path, uint16_t pc) {
    size_t n = state_size();
    uint8_t *buf = malloc(n);
    state_capture(buf, pc);
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(buf, 1, n, f) == n;
    if (f) fclose(f);
    free(buf);
    return ok;
}

uint8_t *state_load_file(const char *path) {
    size_t n = state_size();
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = malloc(n);
    size_t got = fread(buf, 1, n, f);
    fclose(f);
    if (got != n || memcmp(buf, MAGIC, 8) != 0) { free(buf); return NULL; }
    return buf;
}
