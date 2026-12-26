/* MMC3 (mapper 4): PRG/CHR banking, mirroring, work RAM control, scanline IRQ. */
#include <string.h>
#include "nes.h"
#include "runtime.h"

uint8_t prg_bank[2];
const uint8_t *slot8_ptr, *slotA_ptr;
uint8_t wram[0x2000];
uint8_t wram_ctl;
const uint8_t *chr_ptr[8];
int mirror_horizontal;
int irq_line;
uint64_t irq_ready;     /* from this cycle on the CPU reacts to it */

static uint8_t bank_select, regs[8];
static uint8_t irq_latch, irq_counter, irq_reload, irq_enable;

static void update_prg(void) {
    if (bank_select & 0x40) fatal("MMC3 PRG mode 1 is not supported (the game never uses it)");
    prg_bank[0] = regs[6] & (PRG_BANKS - 1);
    prg_bank[1] = regs[7] & (PRG_BANKS - 1);
    slot8_ptr = prg_rom + prg_bank[0] * 0x2000;
    slotA_ptr = prg_rom + prg_bank[1] * 0x2000;
}

static void update_chr(void) {
    int inv = (bank_select & 0x80) ? 4 : 0;   /* swaps the two pattern tables */
    uint8_t b[8] = {regs[0] & 0xFE, regs[0] | 1, regs[1] & 0xFE, regs[1] | 1,
                    regs[2], regs[3], regs[4], regs[5]};
    for (int i = 0; i < 8; i++) chr_ptr[i ^ inv] = chr_rom + b[i] * 0x400;
}

void mapper_reset(void) {
    static const uint8_t init[8] = {0, 2, 4, 5, 6, 7, 0, 1};
    memcpy(regs, init, 8);
    bank_select = 0;
    wram_ctl = 0;
    mirror_horizontal = 1;
    irq_latch = irq_counter = irq_reload = irq_enable = 0;
    irq_line = 0;
    update_prg();
    update_chr();
}

void mapper_write(uint16_t a, uint8_t v) {
    if ((a & 0xE001) == 0xA001) { wram_ctl = v; return; }
    ppu_catchup();   /* everything drawn so far used the old settings */
    switch (a & 0xE001) {
    case 0x8000:
        if ((bank_select ^ v) & 0xC0) { bank_select = v; update_prg(); update_chr(); }
        bank_select = v;
        break;
    case 0x8001: {
        int r = bank_select & 7;
        regs[r] = v;
        if (r >= 6) update_prg(); else update_chr();
        break;
    }
    case 0xA000: mirror_horizontal = v & 1; break;
    case 0xC000: irq_latch = v; break;
    case 0xC001: irq_counter = 0; irq_reload = 1; break;
    case 0xE000: irq_enable = 0; irq_line = 0; break;
    case 0xE001: irq_enable = 1; break;
    }
}

/* cycle: when the PPU raised its address line 12 */
void mapper_clock(uint64_t cycle) {
    if (irq_counter == 0 || irq_reload) { irq_counter = irq_latch; irq_reload = 0; }
    else irq_counter--;
    if (irq_counter == 0 && irq_enable) {
        /* The CPU looks at the line before the last cycle of an instruction, so
         * it never reacts at once. Without this delay some raster splits come
         * one line too early. */
        if (!irq_line) irq_ready = cycle + 2;
        irq_line = 1;
        next_event = 0;
    }
}

size_t mapper_state(uint8_t *buf, int save) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, bank_select);
    STATE_FIELD(buf, o, save, regs);
    STATE_FIELD(buf, o, save, wram_ctl);
    STATE_FIELD(buf, o, save, mirror_horizontal);
    STATE_FIELD(buf, o, save, irq_latch);
    STATE_FIELD(buf, o, save, irq_counter);
    STATE_FIELD(buf, o, save, irq_reload);
    STATE_FIELD(buf, o, save, irq_enable);
    STATE_FIELD(buf, o, save, irq_line);
    if (buf && !save) { update_prg(); update_chr(); }
    return o;
}
