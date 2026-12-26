/* Widescreen: for now the original picture. */
#include <string.h>
#include "nes.h"
#include "runtime.h"
#include "wide.h"

int wide_width = NES_W;
uint32_t wide_fb[WIDE_MAX * NES_H];
int wide_on_map;
int wide_no_sprites;
FILE *wide_sprite_log;
long wide_checked, wide_mismatched;

void wide_compose(int check) {
    (void)check;
    int margin = (wide_width - NES_W) / 2;
    memset(wide_fb, 0, sizeof wide_fb);
    for (int y = 0; y < NES_H; y++)
        memcpy(wide_fb + y * wide_width + margin, framebuffer + y * NES_W, NES_W * 4);
}
size_t wide_state(uint8_t *buf, int save) { (void)buf; (void)save; return 0; }
size_t wide_trial_state(uint8_t *buf, int save) { (void)buf; (void)save; return 0; }
void wide_nmi_done(void) {}
void wide_oam_dma(void) {}
