/* Shared declarations of the decompiled game.
 *
 * Variables of the original live in emulated RAM, because code that is not
 * decompiled yet uses them too. Their names come from ram_names in
 * config/star-rod.yaml (generated into gen/vars.h). */
#ifndef GAME_H
#define GAME_H
#include <stddef.h>
#include <stdint.h>
#include "nes.h"
#include "decomp.h"
#include "vars.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef int8_t s8;
typedef int16_t s16;

/* ---- objects ---- */
#define OBJECTS 18              /* slots */
#define KIRBY 1                 /* (0 is the stage itself; 2-8 are his attacks) */
#define FACES_LEFT 0x80

/* ---- hardware ---- */
enum {
    PPUCTRL = 0x2000, PPUMASK = 0x2001, PPUSTATUS = 0x2002, OAMADDR = 0x2003,
    PPUSCROLL = 0x2005, PPUADDR = 0x2006, PPUDATA = 0x2007,
    OAMDMA = 0x4014, JOY1 = 0x4016,
    MMC3_SELECT = 0x8000, MMC3_BANK = 0x8001, MMC3_MIRROR = 0xA000,
};
#define CTRL_NMI 0x80
#define CTRL_DOWN 0x04          /* PPUDATA goes to the next row, not the next column */
#define CTRL_PAGE 0x03
enum { BUTTON_A = 0x80, BUTTON_B = 0x40, SELECT = 0x20, START = 0x10, UP = 8, DOWN = 4, LEFT = 2, RIGHT = 1 };

/* MMC3 bank registers: 0-5 pictures, 6 = code at $8000, 7 = code at $A000 */
enum { PRG_8000 = 6, PRG_A000 = 7 };
#define CHR_SWAPPED 0x80        /* 0 and 1 are for the second half of the tiles */

/* Parameters and temporaries that most routines share */
#define temp ram                /* $00-$05, $10-$14 */
#define source (*(u16_t *)&ram[0x16])
#define target (*(u16_t *)&ram[0x18])

/* ---- system.c ---- */
void wait_frame(void);
void map_bank_8000(u8 bank);
void map_bank_A000(u8 bank);

/* ---- math.c ---- */
u16 multiply(u8 a, u8 b);
u8 random_below(u8 n);

/* ---- unpack.c ---- */
u16 unpack(u16 from, u16 to);

/* ---- picture.c ---- */
u16 tile_address(u8 column, u8 row);
void draw_row(u16 to, u16 from, u8 count, int fill);
void draw_block(u16 block);

#endif
