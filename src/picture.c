/* Tiles and colours. While the picture is shown, tiles wait in a queue until the
 * frame interrupt has time for them. */
#include "game.h"
#include "funcs.h"

/* in the name tables: two pages of 32x30 tiles beside or above each other */
u16 tile_address(u8 column, u8 row) {
    u16 page = column < 32 ? row < 32 ? 0x2000 : 0x2800 : row < 32 ? 0x2400 : 0x2000;
    return page | (row & 31) << 5 | (column & 31);
}

/* X, Y = column, row -> X:A */
ENTRY(f_62_C08D, .keeps = A | X | Y, .scratch = {ZERO_PAGE_0, 0x01}) {
    u16 to = tile_address(rX, rY);
    rA = to;
    rX = to >> 8;
}

/* ---- colours ---- */
static void set_ppu_address(u16 a) {
    wr(PPUADDR, a >> 8);
    wr(PPUADDR, a);
}

static void send_palette(void) {
    set_ppu_address(0x3F00);
    for (int i = 0; i < 32; i++) wr(PPUDATA, palette[i & 3 ? i : 0]);
    set_ppu_address(0x3F00);            /* else its colours could be seen for a moment */
    set_ppu_address(0);
    palette_changed = 0;
}

ENTRY(f_62_C282) { send_palette(); }

/* ---- the queue ---- */
/* entries: number of tiles, address (high byte first; bit 15: a column), tiles */
#define QUEUE_HEAD 3
#define TIME_FOR_HEAD 5         /* in tiles */
#define TIME_FOR_PALETTE 0x26

static void add_to_queue(u16 to, u16 from, u8 count, int fill) {
    while ((u8)(queue_start - queue_end - 1) < count + QUEUE_HEAD) wait_frame();
    u8 at = queue_end;
    tile_queue[at++] = count;
    tile_queue[at++] = to >> 8;
    tile_queue[at++] = to;
    for (int i = 0; i < count; i++) tile_queue[at++] = rd(fill ? from : from + i);
    queue_end = at;
}

/* in the frame interrupt */
static void send_queue(int time) {
    if (palette_changed) {
        send_palette();
        time -= TIME_FOR_PALETTE;
    }
    u8 at = queue_start;
    while (at != queue_end) {
        u8 count = tile_queue[at];
        time -= count + TIME_FOR_HEAD;
        if (time < 0) break;
        u8 high = tile_queue[(u8)(at + 1)];
        wr(PPUCTRL, high & 0x80 ? ppu_ctrl | CTRL_DOWN : ppu_ctrl);
        wr(PPUADDR, high);
        wr(PPUADDR, tile_queue[(u8)(at + 2)]);
        at += QUEUE_HEAD;
        while (count--) wr(PPUDATA, tile_queue[at++]);
    }
    queue_start = at;
}

ENTRY(f_62_C22F, .scratch = {0x13, 0x14}) { send_queue(rA); }

/* ---- blocks of tiles ---- */
/* fill: always the same tile */
void draw_row(u16 to, u16 from, u8 count, int fill) {
    if ((to >> 8 & 0x3F) == 0x3F) {             /* colours */
        for (int i = 0; i < count; i++) {
            u8 at = to + i, color = rd(fill ? from : from + i);
            if (wram[at] == color) continue;
            wram[at] = color;
            palette_changed |= at;
        }
        if (!display_on) send_palette();
    } else if (display_on) {
        add_to_queue(to, from, count, fill);
    } else {
        wr(PPUCTRL, to & 0x8000 ? ppu_ctrl | CTRL_DOWN : ppu_ctrl & ~CTRL_DOWN);
        set_ppu_address(to);                /* it ignores bit 15 */
        for (int i = 0; i < count; i++) wr(PPUDATA, rd(fill ? from : from + i));
    }
}

/* callers checked: they do not use what is left */
ENTRY(f_62_C175) { draw_row(temp[3] << 8 | temp[2], source, temp[1], temp[0]); }

/* A block: kind, address, width, height, tiles.
 * Kinds: 0 row by row, 1 column by column, 2 one tile for all; +3: address of the tiles instead */
void draw_block(u16 block) {
    u8 kind = rd(block), width = rd(block + 3), height = rd(block + 4);
    u16 to = rd(block + 1) | rd(block + 2) << 8, tiles = block + 5;
    if (kind >= 3) {
        kind -= 3;
        tiles = rd(block + 5) | rd(block + 6) << 8;
    }
    int columns = kind == 1, fill = kind == 2;
    int lines = columns ? width : height, length = columns ? height : width;
    for (int i = 0; i < lines; i++) {
        draw_row(columns ? (to + i) | 0x8000 : to + i * 32, tiles, length, fill);
        if (!fill) tiles += length;
    }
}

#define BLOCK_TEMPS ZERO_PAGE_0, 0x01, 0x02, 0x03, 0x04, 0x16, 0x17
/* callers checked: they do not use what is left */
ENTRY(f_62_C0DA, .scratch = {BLOCK_TEMPS}) { draw_block(rX << 8 | rA); }

/* the address of the block follows the call
 * callers checked: they do not use what is left */
ENTRY(f_62_C0BE, .scratch = {BLOCK_TEMPS}) {
    u16 at = pull16() + 1;
    push16(at + 1);
    draw_block(rd(at) | rd(at + 1) << 8);
}

/* ---- colours of 2x2 tiles ---- */
/* one byte holds the palettes of 4x4 tiles */
static void set_cell_colors(u8 column, u8 row, u8 colors) {
    int other_page = (mirroring & 1 ? row : column) >> 5 & 1;
    int at = other_page << 6 | (row >> 2 & 7) << 3 | (column >> 2 & 7);
    int shift = (row & 2) << 1 | (column & 2);
    attributes[at] = (attributes[at] & ~(3 << shift)) | colors << shift;
    u16 page = !other_page ? 0x2000 : mirroring & 1 ? 0x2800 : 0x2400;
    draw_row(page + 0x3C0 + (at & 63), 0x66ED + at, 1, 0);
}

/* A = palette, X, Y = column, row */
ENTRY(f_62_C9E7, .scratch = {BLOCK_TEMPS}) { set_cell_colors(rX, rY, rA); }

/* ---- brightness ---- */
/* A colour is 16 * brightness + hue; 0F is black. */
static u8 shade(u8 color, s8 level) {
    if (level < 0) return color >= -level * 16 ? color + level * 16 : 0x0F;
    if (color == 0x0F) color = 0xF0;
    color += level * 16;
    if (color == 0xF0) return 0x0F;
    return color < 0x40 ? color : 0x30;
}

/* A = colour, X = level */
ENTRY(f_62_C9B1, .keeps = A | X | Y, .scratch = {0x11}) { rA = shade(rA, rX); }

static void show_colors(int first, int count) {
    for (int i = 0; i < count; i++) shown_colors[i] = shade(room_colors[first + i], brightness);
    draw_row(0x3F00 + first, 0x100, count, 0);
}

#define COLOR_TEMPS BLOCK_TEMPS, 0x11
ENTRY(f_62_C95B, .scratch = {COLOR_TEMPS}) { show_colors(0, 32); }
/* callers checked: they do not use what is left */
ENTRY(f_62_C977, .scratch = {COLOR_TEMPS}) { show_colors(0, 16); }

/* A = first colour, Y = count, target = new colours, FF for those that stay
 * callers checked: they do not use what is left */
ENTRY(f_62_C90E, .scratch = {COLOR_TEMPS}) {
    for (int i = 0; i < rY; i++) {
        u8 color = rd(target + i);
        if (!(color & 0x80)) room_colors[(u8)(rA + i)] = color;
    }
    show_colors(rA, rY);
}

static void set_brightness(s8 level) {
    brightness = level;
    show_colors(0, 32);
}

/* callers checked: they do not use what is left */
ENTRY(f_62_C94C, .scratch = {COLOR_TEMPS}) { set_brightness((s8)brightness < 4 ? brightness + 1 : 4); }
ENTRY(f_62_C996, .scratch = {COLOR_TEMPS}) { set_brightness((s8)brightness > -4 ? brightness - 1 : -4); }
/* callers checked: they do not use what is left */
ENTRY(f_62_C9A8, .scratch = {COLOR_TEMPS}) { set_brightness(0); }
ENTRY(f_62_C9AA, .scratch = {COLOR_TEMPS}) { set_brightness(rA); }

/* ---- scrolling ---- */
enum { FOLLOWS_CAMERA = 0, OWN_RASTER = 7 };        /* scroll_mode */

/* in the frame interrupt */
static void set_scroll(void) {
    set_ppu_address(0);
    if (scroll_mode == FOLLOWS_CAMERA) {
        wr(PPUSCROLL, camera_x + shake_x);
        wr(PPUSCROLL, camera_y + shake_y);
        ppu_ctrl = (ppu_ctrl & ~CTRL_PAGE) | (camera_y >> 8 & 1) << 1 | (camera_x >> 8 & 1);
        wr(PPUCTRL, ppu_ctrl);
    } else if (scroll_mode == OWN_RASTER) {
        ppu_ctrl &= ~CTRL_PAGE;
        wr(PPUCTRL, ppu_ctrl);
    } else {
        wr(PPUSCROLL, scenery_x + shake_x);
        wr(PPUSCROLL, scenery_y + shake_y);
        wr(PPUCTRL, ppu_ctrl & ~CTRL_PAGE);
    }
}

ENTRY(f_62_C3A4, .scratch = {0x13}) { set_scroll(); }

/* callers checked: they do not use what is left */
ENTRY(f_62_E298, .keeps = X | Y) { shake_x = shake_y = 0; }

/* scripts: how far to move the picture follows */
ENTRY(f_62_E2A1, .keeps = X) {
    shake_x += rd(script_place + 1);
    shake_y += rd(script_place + 2);
    script_place += 2;
}
