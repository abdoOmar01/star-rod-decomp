/* Waiting, bank switching, controllers, and small services for object scripts. */
#include "game.h"
#include "funcs.h"

/* ---- waiting ---- */
/* until the next frame begins; without the frame interrupt, by watching the picture */
void wait_frame(void) {
    if (ppu_ctrl & CTRL_NMI) {
        hook_waits();
        frame_begun = 0;
        while (!frame_begun) wait_for_interrupt();
    } else {
        while (rd(PPUSTATUS) & 0x80) {}
        while (!(rd(PPUSTATUS) & 0x80)) wait_for_interrupt();
    }
}

ENTRY(f_62_C067, .keeps = A | X | Y | CARRY, .waits = 1) { wait_frame(); }

static void set_nmi(u8 on) {
    ppu_ctrl = (ppu_ctrl & ~CTRL_NMI) | on;
    wr(PPUCTRL, ppu_ctrl);
}

ENTRY(f_62_C057, .keeps = A | X | Y | CARRY) { set_nmi(0); rA = ppu_ctrl; }
ENTRY(f_62_C061, .keeps = A | X | Y | CARRY) { set_nmi(CTRL_NMI); rA = ppu_ctrl; }

static void show_picture(u8 mask) {
    display_on = mask;
    wait_frame();
}

ENTRY(f_62_C082, .keeps = A | X | Y | CARRY, .waits = 1) { show_picture(rA = 0); }
ENTRY(f_62_C086, .keeps = A | X | Y | CARRY, .waits = 1) { show_picture(rA = 0xFF); }

/* ---- banks ---- */
static void select_bank(u8 slot, u8 bank) {
    bank_select = slot | CHR_SWAPPED;       /* the interrupt puts this back */
    wr(MMC3_SELECT, bank_select);
    wr(MMC3_BANK, bank);
}

void map_bank_8000(u8 bank) {
    select_bank(PRG_8000, bank_8000 = bank);
}

void map_bank_A000(u8 bank) {
    select_bank(PRG_A000, bank_A000 = bank);
}

ENTRY(f_62_D787, .keeps = A | X | Y | CARRY | ZERO | NEGATIVE) { map_bank_8000(rA); NZ(rA); }
ENTRY(f_62_D796, .keeps = A | X | Y | CARRY | ZERO | NEGATIVE) { map_bank_A000(rA); NZ(rA); }

/* in the frame interrupt */
static void set_chr_banks(void) {
    u8 interrupted = bank_select;
    for (int slot = 5; slot >= chr_bank_0_raster; slot--) select_bank(slot, chr_banks[slot]);
    bank_select = interrupted;
}

ENTRY(f_62_C401) { set_chr_banks(); }

static void set_mirroring(u8 m) {
    mirroring = m;
    wr(MMC3_MIRROR, m);
}

ENTRY(f_62_C42B, .keeps = A | X | Y | CARRY) { set_mirroring(rA = 0); }     /* two screens side by side */
ENTRY(f_62_C42F, .keeps = A | X | Y | CARRY) { set_mirroring(rA = 1); }     /* ...above each other */

/* ---- controllers ---- */
static u8 read_pad(int port) {
    u8 buttons = 0;
    wr(JOY1, 1);
    wr(JOY1, 0);
    for (int i = 0; i < 8; i++) buttons = buttons << 1 | ((rd(JOY1 + port) & 3) != 0);
    return buttons;
}

ENTRY(f_62_C301, .keeps = A | X, .scratch = {0x13}) { rA = read_pad(rX); }

static void read_controllers(void) {
    for (int port = 0; port < 2; port++) {
        u8 now = read_pad(port), before;
        do {                            /* the sound of drums can disturb it */
            before = now;
            now = read_pad(port);
        } while (now != before);
        if ((now & (UP | DOWN)) == (UP | DOWN)) now &= ~(UP | DOWN);
        if ((now & (LEFT | RIGHT)) == (LEFT | RIGHT)) now &= ~(LEFT | RIGHT);
        held[port] = now;
    }
}

ENTRY(f_62_C2C2, .scratch = {0x13, 0x14}) { read_controllers(); }

static void find_pressed(int port) {
    pressed[port] = held[port] & ~held_before[port];
    held_before[port] = held[port];
}

ENTRY(f_62_C32C) { find_pressed(0); find_pressed(1); }
ENTRY(f_62_C332, .keeps = X) { find_pressed(rX); }

/* ---- scripts of the objects ---- */
/* script_place points to the byte before the next one */
ENTRY(f_62_D7B1, .keeps = A | X | Y | CARRY) {
    rA = rd(script_place + 1);
    script_place++;
    rY = 1;
}
ENTRY(f_62_D7BC, .keeps = X | Y) { script_place += rA; }
/* callers checked: they do not use what is left */
ENTRY(f_62_E265, .keeps = X | Y) { script_place += 2; }
