/* Smooth and wide pictures.
 *
 * The original 256x240 picture is still produced exactly. In a room, a new one
 * is put together from the room in work RAM and from the sprites as the game
 * wanted them: with their full positions, before it drops what does not fit on
 * the NES screen. Every other screen is continued sideways.
 *
 * A room (see tools/rooms.py): up to 16 screens of 16x12 blocks of 16x16
 * pixels. The lowest 48 lines of the picture show the status.
 */
#include <string.h>
#include "nes.h"
#include "runtime.h"
#include "wide.h"
#include "funcs.h"
#include "decomp.h"

int wide_width = NES_W;
uint32_t wide_fb[WIDE_MAX * NES_H];
int wide_in_room;
int wide_no_sprites;
FILE *wide_sprite_log;
long wide_checked, wide_mismatched;

/* game variables */
#define CAMERA_X 0xDD
#define CAMERA_Y 0xE0
#define SCENERY_X 0xEB          /* what the background shows, if it moves on its own */
#define SCROLL_MODE 0x51E       /* 0, 1 = background moves with the camera */
#define SHAKE_X 0x1A3
#define SHAKE_Y 0x1A4
#define ROOM 0x55E
#define FRAME 0x3D              /* work RAM: $603D */
#define OBJECT 0x6E             /* the one that is being drawn or moved */
#define TYPES 0x128             /* of the objects; b7 = free */
/* work RAM: the room */
#define ROOM_DATA 0x7EE
#define ROOM_W 0x7EE            /* in screens */
#define ROOM_H 0x7EF
#define ROOM_ORDER 0x7F6
#define ROOM_SCREENS 0x8C8      /* 192 bytes each */
#define BLOCK_TILES 0x1A00      /* 4 tables: upper left, upper right, lower left, lower right */
#define BLOCK_PALETTE 0x1E00

#define FIELD_MAX 192
static int field_h;             /* lines above the status, where a raster interrupt changes the scroll */

static int ram16(int a) { return ram[a] | ram[a + 1] << 8; }

/* ---- sprites ---- */
/* The game keeps two sprite lists, one shown while the other is made. Beside
 * each we keep our own, which has no limits. */
typedef struct {
    int16_t x, y;               /* in the original picture; y = first line */
    uint8_t tile, attr;
    int16_t order;              /* lower = in front */
    int8_t slot;                /* its place in the game's list, -1 = lost it to another */
    uint8_t object;
} sprite_t;
#define MAX_SPRITES 512
#define BACK 10000
typedef struct {
    int count, front, back;     /* sprites added from either end */
    sprite_t s[MAX_SPRITES];
    uint8_t expect[256];        /* the game's list if only the four routines wrote to it */
    int cam_x, cam_y;
} list_t;
static list_t lists[2], shown;

/* What leaves a narrow room is removed in the middle of the scenery beside it.
 * Its last picture goes on to the edge of the wide one. */
typedef struct { int frames, count, object, vx, vy; sprite_t s[16]; } ghost_t;     /* positions in the room */
static ghost_t ghosts[8];
static int last_x[18], last_y[18];      /* of each object */

static void move_ghosts(void) {
    for (ghost_t *g = ghosts; g < ghosts + 8; g++) {
        if (!g->frames) continue;
        g->frames--;
        for (int i = 0; i < g->count; i++) { g->s[i].x += g->vx; g->s[i].y += g->vy; }
    }
}

static void add_ghost(int object, int x, int y) {
    const list_t *l = &lists[~wram[FRAME] & 1];
    ghost_t *g = ghosts;
    while (g < ghosts + 7 && g->frames) g++;
    int vx = x - last_x[object], vy = y - last_y[object];
    if (!vx || vx < -12 || vx > 12 || vy < -12 || vy > 12) return;
    *g = (ghost_t){.frames = WIDE_MAX / 2 / (vx < 0 ? -vx : vx), .object = object, .vx = vx, .vy = vy};
    for (int i = 0; i < l->count && g->count < 16; i++) {
        if (l->s[i].object != object) continue;
        g->s[g->count] = l->s[i];
        g->s[g->count].x += l->cam_x + vx;
        g->s[g->count].y += l->cam_y + vy;
        g->s[g->count++].slot = -1;
    }
    if (!g->count) g->frames = 0;
}

static void clear_list(int n) {
    if (suspended) return;
    lists[n].cam_x = ram16(CAMERA_X);
    lists[n].cam_y = ram16(CAMERA_Y);
    lists[n].count = lists[n].front = lists[n].back = 0;
    memset(lists[n].expect, 0xF0, 256);
}
void hook_sprites_cleared_0(void) { clear_list(0); move_ghosts(); }
void hook_sprites_cleared_1(void) { clear_list(1); move_ghosts(); }

static int s16(int lo) { return (int16_t)(ram[lo] | ram[lo + 1] << 8); }

/* definition at $16: number of parts; x, y, tile, attributes of each */
static void add_group(int y, uint8_t flip, uint8_t keep, uint8_t set, int behind) {
    if (suspended) return;
    list_t *l = &lists[wram[FRAME] & 1];
    uint16_t p = ram16(0x16) + y;
    l->cam_x = ram16(CAMERA_X);
    l->cam_y = ram16(CAMERA_Y);
    int count = rd(p++), base_x = s16(0x6A), base_y = s16(0x6C);
    uint8_t at = ram[behind ? 0x69 : 0x68];
    if (!count) count = 256;
    for (int i = 0; i < count && l->count < MAX_SPRITES; i++, p += 4) {
        int dx = (int8_t)rd(p), dy = (int8_t)rd(p + 1);
        if (flip & 0x40) dx = (int8_t)(-dx - 8);
        if (flip & 0x80) dy = (int8_t)(-dy - 16);
        int x = (int16_t)(base_x + dx), sy = (int16_t)(base_y + dy);
        uint8_t tile = rd(p + 2) ^ 1, attr = ((rd(p + 3) ^ flip) & keep) | set;
        int fits = !(x >> 8) && !(sy >> 8);
        uint8_t *e = l->expect + at;
        e[3] = x;
        e[0] = fits ? sy : 0xF0;
        if (x > -8 - WIDE_MAX && x < NES_W + WIDE_MAX && sy > -17 && sy < 0xEF) {
            int order = behind ? BACK - l->back++ : l->front++;
            if (fits)
                for (int k = 0; k < l->count; k++) if (l->s[k].slot == at >> 2) l->s[k].slot = -1;
            l->s[l->count++] = (sprite_t){x, sy + 1, tile, attr, order, fits ? at >> 2 : -1, ram[OBJECT]};
        }
        if (!fits) continue;
        e[1] = tile;
        e[2] = attr;
        at += behind ? -4 : 4;
    }
}
void hook_sprites(void) { add_group(rY, 0, 0xFF, 0, 0); }
void hook_sprites_flipped(void) { add_group(rY, ram[3], 0xFF, 0, 0); }
void hook_sprites_recolored(void) { add_group(rY, 0, ram[0x1A6], ram[0x1A7], 0); }
void hook_sprites_behind(void) { add_group(0, 0, 0xFF, 0, 1); }

/* Every other frame the game turns round the order of most objects, so that
 * on a crowded line each is missing only half of the time. Without the limit
 * this would only make overlapping ones flicker. */
void hook_drawing_order(void) {
    if (smooth) fC = 0;
}

static void show_ghosts(void) {
    for (const ghost_t *g = ghosts; g < ghosts + 8; g++)
        for (int i = 0; g->frames && i < g->count && shown.count < MAX_SPRITES; i++) {
            sprite_t *s = &shown.s[shown.count++];
            *s = g->s[i];
            s->x -= shown.cam_x;
            s->y -= shown.cam_y;
        }
}

/* The list goes on screen. Whatever else changed it counts too. */
void wide_oam_dma(uint8_t page) {
    if (page != 2 && page != 3) { shown.count = 0; return; }
    const list_t *l = &lists[page & 1];
    const uint8_t *m = ram + page * 256;
    shown = *l;
    for (int i = 0; i < 64; i++) {
        const uint8_t *o = m + i * 4, *e = l->expect + i * 4;
        if (o[0] == e[0] && (o[0] >= 0xEF || !memcmp(o, e, 4))) continue;
        sprite_t *s = NULL;
        for (int k = 0; k < shown.count; k++) if (shown.s[k].slot == i) s = &shown.s[k];
        if (o[0] >= 0xEF && !s) continue;
        if (!s && shown.count < MAX_SPRITES) {
            s = &shown.s[shown.count++];
            s->order = i;
            s->object = 0xFF;
        }
        if (s) { s->x = o[3]; s->y = o[0] >= 0xEF ? NES_H : o[0] + 1; s->tile = o[1]; s->attr = o[2]; s->slot = i; }
    }
    if (wide_sprite_log) {      /* frame; object:type:number of sprites drawn / number the NES would show */
        int all[19] = {0}, nes[19] = {0}, line[NES_H + 32] = {0};
        for (int k = 0; k < shown.count; k++) all[shown.s[k].object < 18 ? shown.s[k].object : 18]++;
        for (int i = 0; i < 64; i++) {
            int y = m[i * 4], hidden = 0, who = 18;
            if (y >= 0xEF) continue;
            for (int r = 1; r <= 16; r++) hidden += line[y + r]++ >= 8;
            for (int k = 0; k < shown.count; k++) if (shown.s[k].slot == i && shown.s[k].object < 18) who = shown.s[k].object;
            nes[who] += hidden < 16;
        }
        fprintf(wide_sprite_log, "%ld", frame_no);
        for (int i = 0; i < 18; i++) if (!(wram[TYPES + i] & 0x80)) fprintf(wide_sprite_log, " %d:%02X:%d/%d", i, wram[TYPES + i], all[i], nes[i]);
        fputc('\n', wide_sprite_log);
    }
    show_ghosts();
}

/* bg = background as palette indexes, at = place of the original picture */
static void draw_sprites(const uint8_t *bg, int at, int loop, uint32_t (*colors)[32]) {
    const ppu_frame_t *f = ppu_frame();
    static uint8_t taken[WIDE_MAX * NES_H];
    static sprite_t *sorted[MAX_SPRITES];
    memset(taken, 0, sizeof taken);
    /* On the pause screen and other fixed pictures, what is completely outside
     * the original picture was not meant to be seen. */
    uint8_t seen[256] = {0};
    int fixed = !wide_in_room && !loop, count = 0;
    for (int i = 0; i < shown.count; i++)
        if (shown.s[i].x > -8 && shown.s[i].x < NES_W && shown.s[i].slot >= 0) seen[shown.s[i].object] = 1;
    for (int i = 0; i < shown.count; i++) {     /* (nearly in order already) */
        if (fixed && (shown.s[i].object == 0xFF ? shown.s[i].slot < 0 : !seen[shown.s[i].object])) continue;
        int k = count++;
        while (k && sorted[k - 1]->order > shown.s[i].order) { sorted[k] = sorted[k - 1]; k--; }
        sorted[k] = &shown.s[i];
    }
    for (int i = 0; i < count; i++) {
        const sprite_t *s = sorted[i];
        int left = s->x + at;
        if (left <= -8 || left >= wide_width) continue;
        for (int row = 0; row < 16; row++) {
            int y = s->y + row;
            if (y < 0 || y >= NES_H || !(f->line_mask[y] & 0x10)) continue;
            int height = (f->line_ctrl[y] & 0x20) ? 16 : 8;
            if (row >= height) break;
            int r = (s->attr & 0x80) ? height - 1 - row : row;
            uint16_t a = height == 16 ? (s->tile & 1) << 12 | (s->tile & 0xFE) << 4 | (r & 8) << 1 | (r & 7)
                                      : (f->line_ctrl[y] & 8) << 9 | s->tile << 4 | r;
            const uint8_t *chr = f->line_chr[y][a >> 10];
            uint8_t lo = chr[a & 0x3FF], hi = chr[(a & 0x3FF) + 8];
            if (!(lo | hi)) continue;
            for (int b = 0; b < 8; b++) {
                int x = left + b;
                if (x < 0 || x >= wide_width) continue;
                int bit = (s->attr & 0x40) ? b : 7 - b;
                int p = (lo >> bit & 1) | (hi >> bit & 1) << 1;
                size_t to = (size_t)y * wide_width + x;
                if (!p || taken[to]) continue;
                taken[to] = 1;
                if ((s->attr & 0x20) && bg[to]) continue;
                wide_fb[to] = colors[y][16 + (s->attr & 3) * 4 + p];
            }
        }
    }
}

/* ---- the room ---- */
/* as it was when the picture began */
static struct {
    int cam_x, cam_y, x, y;     /* camera; background */
    int mode, number;
    uint8_t data[0x2000 - ROOM_DATA];
} now;
#define DATA(a) now.data[(a) - ROOM_DATA]

long wide_frames, wide_late;     /* pictures of rooms; those for which the game was not done in time */
static int done;
void hook_waits(void) { done = 1; }

void wide_nmi_done(void) {
    if (suspended) return;
    if (wide_in_room) { wide_frames++; wide_late += !done; }
    done = 0;
    now.mode = ram[SCROLL_MODE];
    now.number = ram16(ROOM);
    now.cam_x = ram16(CAMERA_X);
    now.cam_y = ram16(CAMERA_Y);
    now.x = (now.mode ? ram16(SCENERY_X) : now.cam_x) + (int8_t)ram[SHAKE_X];
    now.y = now.cam_y + (int8_t)ram[SHAKE_Y];
    memcpy(now.data, wram + ROOM_DATA, sizeof now.data);
}

/* distance from the left edge of the wide picture to that of the original one */
static int place(int cam_x, int mode, int w) {
    int margin = (wide_width - NES_W) / 2, size = w * NES_W;
    if (mode >= 2 || size <= wide_width) return margin;
    int left = cam_x - margin;                          /* stay inside the room */
    if (left > size - wide_width) left = size - wide_width;
    if (left < 0) left = 0;
    return cam_x - left;
}
static int place_now(void) { return place(ram16(CAMERA_X), ram[SCROLL_MODE], wram[ROOM_W]); }

static int floor_div(int a, int b) { return a >= 0 ? a / b : -((b - 1 - a) / b); }

/* made up by tools/scenery.py for rooms that are narrower than a wide picture */
extern const uint8_t *const scenery[];
#define ROOMS 0x147
#define SCENERY_COLUMNS 12

static int room_block(int bx, int by) {
    int w = DATA(ROOM_W), h = DATA(ROOM_H);
    if (by < 0) by = 0;
    if (by >= h * 12) by = h * 12 - 1;
    if (bx < 0 || bx >= w * 16) {
        int right = bx >= 0, n = right ? bx - w * 16 : -1 - bx;
        const uint8_t *s = now.number < ROOMS ? scenery[now.number] : NULL;
        if (s && n < SCENERY_COLUMNS && by < s[0]) return s[1 + (right * SCENERY_COLUMNS + n) * s[0] + by];
        bx = right ? w * 16 - 1 : 0;
    }
    int screen = DATA(ROOM_ORDER + by / 12 * w + bx / 16);
    if (screen > 15) return 0;
    return DATA(ROOM_SCREENS + screen * 192 + by % 12 * 16 + bx % 16);
}

/* palette indexes for the lines above the status; world = room pixel at the upper left */
static void draw_room(uint8_t *out, int world_x, int world_y) {
    const ppu_frame_t *f = ppu_frame();
    for (int y = 0; y < field_h; y++) {
        int wy = world_y + y, by = floor_div(wy, 16), table = (f->line_ctrl[y] & 0x10) << 8;
        const uint8_t *const *chr = f->line_chr[y];
        uint8_t *line = out + y * wide_width;
        for (int bx = floor_div(world_x, 16); bx * 16 < world_x + wide_width; bx++) {
            int b = room_block(bx, by), palette = DATA(BLOCK_PALETTE + b) & 3;
            for (int side = 0; side < 2; side++) {
                int a = table | DATA(BLOCK_TILES + (wy >> 3 & 1) * 0x200 + side * 0x100 + b) << 4 | (wy & 7);
                const uint8_t *t = chr[a >> 10] + (a & 0x3FF);
                for (int k = 0; k < 8; k++) {
                    int x = bx * 16 + side * 8 + k - world_x, p = (t[0] >> (7 - k) & 1) | (t[8] >> (7 - k) & 1) << 1;
                    if (x >= 0 && x < wide_width) line[x] = p ? palette << 2 | p : 0;
                }
            }
        }
    }
}

/* Is the room what the original picture shows? -> cells of 16x16 pixels that agree, in percent */
static int compare_room(const uint8_t *bg, int at) {
    const ppu_frame_t *f = ppu_frame();
    int same = 0, all = 0;
    for (int cy = 16; cy < field_h - 16; cy += 16)
        for (int cx = 16; cx < NES_W - 16; cx += 16) {
            int ok = 1;
            for (int y = cy; y < cy + 16 && ok; y++)
                ok = !memcmp(bg + y * wide_width + at + cx, f->bg + y * NES_W + cx, 16);
            same += ok;
            all++;
        }
    return same * 100 / all;
}

/* ---- enemies at the edges of the wide picture ----
 * The game creates an enemy when its place, a block of the room, comes to the
 * edge of the original picture, and removes it 16 pixels outside. In a wide
 * picture we do the first instead, just out of sight, and move the limits of
 * the second. Mid-bosses come as in the original: they stop the camera. */
#define ENEMY_BANK 0x57D
#define ENEMY_SCREENS 0x57E
#define ENEMY_ENDS 0xED         /* pointers: per screen, number of the first enemy behind it */
#define ENEMY_PLACES 0xEF       /* ...x and y in blocks */
#define ENEMY_TYPES 0xF1
#define MID_BOSSES 0xB0
#define ENTRY_SCREEN_X 0x4B
#define ENTRY_SCREEN_Y 0x4C

typedef struct { int x0, x1, y0, y1; } zone_t;      /* blocks */
static zone_t zone;             /* where enemies have been created already */
static uint8_t waiting[256];    /* there was no object left for them */

/* Objects 0-8 are Kirby and his attacks, 9-17 all others. If those are all in
 * use, what an enemy throws becomes one of Kirby's attacks: so some stay free. */
#define KEEP_FREE 3
static int objects_left(void) {
    int n = 0;
    for (int i = 9; i < 18; i++) n += wram[TYPES + i] >> 7;
    return n;
}

static int in_zone(const zone_t *z, int x, int y) { return x >= z->x0 && x <= z->x1 && y >= z->y0 && y <= z->y1; }

static void call(uint16_t addr, uint8_t a, uint8_t y) {
    rA = a;
    rY = y;
    call_6502(addr);
}

static void create_enemies(void) {
    int cam_x = ram16(CAMERA_X), cam_y = ram16(CAMERA_Y), at = place_now(), w = wram[ROOM_W];
    zone_t old = zone;
    zone = (zone_t){floor_div(cam_x - at - 8, 16), floor_div(cam_x - at + wide_width + 7, 16),
                    floor_div(cam_y + 8, 16), floor_div(cam_y + 0xB8, 16)};
    if (!memcmp(&old, &zone, sizeof zone) && !memchr(waiting, 1, sizeof waiting)) return;
    if (!w) return;
    uint8_t a = rA, x = rX, y = rY, carry = fC, zero = fZ, negative = fN, overflow = fV;
    call(0xF025, 0x12, 0);      /* the banks with rooms and with this room's enemies */
    call(0xF04B, ram[ENEMY_BANK], 0);
    int n = 0, screens = ram[ENEMY_SCREENS];
    for (int s = 0; s < screens; s++) {
        int end = rd(ram16(ENEMY_ENDS) + s);
        for (; n < end; n++) {
            uint8_t p = rd(ram16(ENEMY_PLACES) + n);
            int bx = s % w * 16 + (p >> 4), by = s / w * 12 + (p & 15);
            if (rd(ram16(ENEMY_TYPES) + n) >= MID_BOSSES) continue;
            if (!in_zone(&zone, bx, by)) { waiting[n] = 0; continue; }
            int px = bx * 16 + 8 - cam_x;
            if (in_zone(&old, bx, by) && !(waiting[n] && (px < -8 || px >= NES_W + 8))) continue;
            if (objects_left() <= KEEP_FREE && (px < -8 || px >= NES_W + 8)) { waiting[n] = 1; continue; }
            ram[ENTRY_SCREEN_X] = s % w;
            ram[ENTRY_SCREEN_Y] = s / w;
            call(0xE9BB, 0, n);
            waiting[n] = rA == 0xFF;            /* all objects are in use */
        }
    }
    call_6502(0xF03B);
    call_6502(0xF061);
    rA = a, rX = x, rY = y, fC = carry, fZ = zero, fN = negative, fV = overflow;
}

static int widened(void) { return wide_width > NES_W && !suspended; }

void hook_room_entered(void) {
    zone = (zone_t){0, -1, 0, -1};
    memset(ghosts, 0, sizeof ghosts);
    memset(waiting, 0, sizeof waiting);
    if (widened()) create_enemies();
}
void hook_scrolled(void) {
    if (widened()) create_enemies();
}
/* the game found the enemy rY there; Z set = create it */
void hook_create(void) {
    if (widened() && rd(ram16(ENEMY_TYPES) + rY) < MID_BOSSES) fZ = 0;
}
static int near_picture(int x, int border) {
    int at = place_now();
    return x >= -at - border && x < wide_width - at + border;
}
void hook_remove(void) {
    if (!widened() || rX >= 18) return;
    /* never farther outside the room than in the original: nothing is there to stand on */
    int x = s16(0x6A) + ram16(CAMERA_X), y = wram[0x98 + rX] | wram[0xAA + rX] << 8, room = wram[ROOM_W] * NES_W;
    int inside = x >= -16 && x < room + 16;
    if (inside && near_picture(s16(0x6A), 32)) fZ = 1;
    else if (!inside && near_picture(s16(0x6A), 16)) add_ghost(rX, x, y);
    last_x[rX] = x;
    last_y[rX] = y;
}
static int object_near(void) { return near_picture((int16_t)((wram[0x74 + rX] | wram[0x86 + rX] << 8) - ram16(CAMERA_X)), 0); }
void hook_visible_left(void) {
    if (widened() && object_near()) fN = 0;
}
void hook_visible_right(void) {
    if (widened() && object_near()) fN = 1;
}

/* rY = one of Kirby's attacks; its kind + 1 selects one of 15 routines. When it
 * is not an attack at all, see objects_left(), the original jumps anywhere. */
void hook_attack(void) {
    if (smooth && (uint8_t)(wram[0x200 + rY] + 1) >= 15) fN = 1;
}

/* A bug of the original: when Bonkers or another of the big ones is pushed to
 * the side of the picture, the way out at $BA43 leaves the flags of $BA3F on
 * the stack, the RTS goes to a wrong address and the game crashes. */
void hook_unbalanced_stack(void) {
    if (smooth && fC) rS++;
}

/* ---- other screens ---- */
/* Continue the original picture to both sides: patterns go on in their own
 * period, anything else in the colour of its edge. */
static void extend(uint8_t *bg, int at, int from, int to) {
    const ppu_frame_t *f = ppu_frame();
    static const uint8_t periods[] = {8, 16, 24, 32, 48, 64, 80, 96, 112};
    for (int y0 = from, y1; y0 < to; y0 = y1) {
        int row = (f->line_y[y0] + y0) >> 3;        /* lines of the same tiles */
        for (y1 = y0 + 1; y1 < to && (f->line_y[y1] + y1) >> 3 == row; y1++) {}
        for (int right = 0; right < 2; right++) {
            int hidden = (f->line_mask[y0] & 2) ? 0 : 8, period = 0;
            for (unsigned i = 0; i < sizeof periods && !period; i++) {
                int p = periods[i], n = p < 24 ? 32 : p + 8, ok = 1;
                int x0 = right ? NES_W - p - n : hidden;
                if (x0 < 0 || x0 + n + p > NES_W) break;
                for (int y = y0; y < y1 && ok; y++) ok = !memcmp(f->bg + y * NES_W + x0, f->bg + y * NES_W + x0 + p, n);
                if (ok) period = p;
            }
            for (int y = y0; y < y1; y++) {
                const uint8_t *src = f->bg + y * NES_W;
                uint8_t *line = bg + y * wide_width;
                if (right)
                    for (int x = at + NES_W; x < wide_width; x++)
                        line[x] = period ? line[x - period] : src[NES_W - 1];
                else
                    for (int x = at + hidden - 1; x >= 0; x--)
                        line[x] = period ? line[x + period] : src[hidden];
            }
        }
    }
}

/* Fixed pictures: tiles beside the visible part of the name table. One that is
 * scrolled sideways goes on in the other table. */
static void extend_tiles(uint8_t *bg, int at) {
    const ppu_frame_t *f = ppu_frame();
    static uint16_t g[2][30][32];
    const uint16_t (*side[2][2])[GROWN];
    int line_of[60];                    /* where each row is on the screen */
    for (int y = 0; y < 60; y++) line_of[y] = 120;
    for (int y = 0; y < NES_H; y++) line_of[(f->line_y[y] + y) % 480 / 8] = y;
    for (int p = 0; p < 2; p++) {
        for (int y = 0; y < 30; y++)
            for (int x = 0; x < 32; x++) {
                static const uint8_t empty[16];
                int t = ppu_tile(x, y + p * 30), l = line_of[y + p * 30], a = (f->line_ctrl[l] & 0x10) << 8 | (t & 255) << 4;
                /* an empty tile looks the same in every palette */
                g[p][y][x] = memcmp(f->line_chr[l][a >> 10] + (a & 0x3FF), empty, 16) ? t : t & 255;
            }
        side[p][0] = side[p][1] = NULL;
    }
    for (int y = 0; y < NES_H; y++) {
        if (!(f->line_mask[y] & 8)) continue;
        int ty = (f->line_y[y] + y) % 480, sx = ((f->line_x[y] + 256) & 511) - 256;
        int table = (f->line_ctrl[y] & 0x10) << 8, still = sx > -8 && sx < 8, p = ty / 240;
        uint8_t *line = bg + y * wide_width;
        if (still && !side[p][0]) for (int r = 0; r < 2; r++) side[p][r] = grown(p, g[p], r);
        for (int x = 0; x < wide_width; x++) {
            if (x == at) x = at + NES_W;
            if (x >= wide_width) break;
            int tx = x - at + sx, col = floor_div(tx, 8);
            uint16_t t = !still ? ppu_tile(col & 63, ty >> 3)
                       : col < 0 ? side[p][0][ty / 8 % 30][-1 - col < GROWN ? -1 - col : GROWN - 1]
                       : col > 31 ? side[p][1][ty / 8 % 30][col - 32 < GROWN ? col - 32 : GROWN - 1] : g[p][ty / 8 % 30][col];
            int a = table | (t & 255) << 4 | (ty & 7), bit = 7 - (tx & 7);
            const uint8_t *c = f->line_chr[y][a >> 10] + (a & 0x3FF);
            int px = (c[0] >> bit & 1) | (c[8] >> bit & 1) << 1;
            line[x] = px ? t >> 8 << 2 | px : 0;
        }
    }
}

/* Nightmare's sky and moon: the game moves the background round and round. */
static int endless(void) { return now.number == 0x0F || now.number == 0x11; }

static void extend_endless(uint8_t *bg, int at) {
    const ppu_frame_t *f = ppu_frame();
    for (int y = 0; y < field_h; y++)
        for (int x = 0; x < wide_width; x++) bg[y * wide_width + x] = f->bg[y * NES_W + ((x - at) & 255)];
}

void wide_compose(int check) {
    static uint8_t bg[WIDE_MAX * NES_H];
    static uint32_t colors[NES_H][32];
    const ppu_frame_t *f = ppu_frame();
    int margin = (wide_width - NES_W) / 2, at = margin;
    int w = DATA(ROOM_W), h = DATA(ROOM_H), match = 0;
    /* The first picture after the game turned the display on again, usually
     * in a new room, has the scroll and the sprites of the old one. */
    static int off;
    int was_off = off;
    off = !(f->line_mask[96] & 0x18);
    if (smooth && was_off && !off && !check) return;
    for (int y = 0; y < NES_H; y++) ppu_line_colors(y, colors[y]);

    field_h = 226;
    while (field_h > 100 && f->line_y[field_h - 1] == f->line_y[226]) field_h--;
    if (field_h > FIELD_MAX) field_h = FIELD_MAX;
    if (w && h && w * h <= 16 && (f->line_mask[96] & 8)) {
        at = place(now.cam_x, now.mode, w);
        draw_room(bg, now.x - at, now.y);
        match = compare_room(bg, at);
    }
    int loop = endless() && (f->line_mask[96] & 8) && field_h > 170 && field_h < 226;     /* else paused */
    wide_in_room = !loop && match >= (wide_in_room ? 40 : 70);
    if (!wide_in_room) at = margin;
    if (check) {
        wide_checked++;
        wide_mismatched += wide_in_room && match < 100;
        if (check > 1 || match < 100) fprintf(stderr, "wide-check frame %ld: room %03X %dx%d mode %d camera %d,%d background %d,%d: %d%% %s, status at %d, scroll %d,%d\n", frame_no,
                now.number, w, h, now.mode, now.cam_x, now.cam_y, now.x, now.y, match, wide_in_room ? "room" : "other", field_h, f->line_x[96], f->line_y[96]);
    }
    for (int y = 0; y < NES_H; y++) {
        const uint8_t *src = f->bg + y * NES_W;
        uint8_t *line = bg + y * wide_width + at;
        if (wide_in_room && y < 16) continue;           /* where the next row of blocks is being drawn */
        if (wide_in_room && y < field_h) memcpy(line + 16, src + 16, NES_W - 32);
        else memcpy(line, src, NES_W);
    }
    if (wide_in_room) {
        if (at != margin)       /* the status stays in the middle */
            for (int y = field_h; y < NES_H; y++) memcpy(bg + y * wide_width + margin, f->bg + y * NES_W, NES_W);
        extend(bg, margin, field_h, NES_H);
    } else extend_tiles(bg, at);
    if (loop) extend_endless(bg, at);
    if (!wide_in_room && field_h > 170 && field_h < 226) extend(bg, at, field_h, NES_H);    /* the status */
    for (int y = 0; y < NES_H; y++)
        for (int x = 0; x < wide_width; x++) wide_fb[y * wide_width + x] = colors[y][bg[y * wide_width + x]];
    if (!wide_no_sprites) draw_sprites(bg, at, loop, colors);
}

/* Nothing is saved: until the game makes its next lists, what the sprite
 * memory's pages hold is shown as it is. */
size_t wide_state(uint8_t *buf, int save) {
    if (buf && !save) { clear_list(0); clear_list(1); shown.count = 0; wide_in_room = 0; }
    return 0;
}

size_t wide_trial_state(uint8_t *buf, int save) { (void)buf; (void)save; return 0; }     /* (the hooks do nothing in a trial run) */
