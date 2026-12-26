/* Widescreen output, see wide.c. */
#ifndef WIDE_H
#define WIDE_H

#include <stdint.h>
#include <stdio.h>
#include "nes.h"
#include "runtime.h"

#define WIDE_MAX 640                /* pixels, must be even */
extern int wide_width;              /* output width, 256 = original picture */
extern uint32_t wide_fb[WIDE_MAX * NES_H];
extern int wide_in_room;            /* last frame showed a room */
extern int wide_no_sprites;             /* --no-sprites */
extern FILE *wide_sprite_log;       /* see --sprite-log */
extern long wide_checked, wide_mismatched, wide_frames, wide_late;

void wide_compose(int check);       /* build wide_fb from the frame just finished */
size_t wide_state(uint8_t *buf, int save);
size_t wide_trial_state(uint8_t *buf, int save);
void wide_nmi_done(void);
void wide_oam_dma(uint8_t page);

/* what the PPU used for the last frame */
typedef struct {
    uint8_t ctrl, mask;
    /* scroll used by each line: x 0..511; y 0..479, as if measured at line 0 */
    int16_t line_x[NES_H], line_y[NES_H];
    uint8_t bg[NES_W * NES_H];      /* background palette indexes, 0 = backdrop, left 8 pixels never blanked */
    uint8_t oam[256];
    uint8_t line_mask[NES_H], line_ctrl[NES_H];
    const uint8_t *line_chr[NES_H][8];
    uint8_t line_pal[NES_H][32];
    uint8_t beyond[NES_H][8];       /* the next pixels to the right; the last (scroll x & 7) are not known */
} ppu_frame_t;
const ppu_frame_t *ppu_frame(void);
void ppu_line_colors(int line, uint32_t out[32]);

/* tile and palette << 8 at a place of the 64x60 name tables, as they are now */
uint16_t ppu_tile(int x, int y);

/* grow.c */
#define GROWN 25                /* columns: (WIDE_MAX - NES_W) / 2 / 8 + 1 */
const uint16_t (*grown(int page, const uint16_t g[30][32], int right))[GROWN];

#endif
