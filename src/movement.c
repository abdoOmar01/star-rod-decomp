/* Positions and speeds of the objects and of the camera. */
#include "game.h"
#include "funcs.h"

/* a position has 3 bytes, the lowest counts 1/256 pixels */
static void add_speed(u8 *fraction, u8 *low, u8 *high, s16 speed) {
    unsigned at = (*high << 16 | *low << 8 | *fraction) + speed;
    *fraction = at;
    *low = at >> 8;
    *high = at >> 16;
}

static u16 object_x(int i) { return object_x_high[i] << 8 | object_x_low[i]; }
static u16 object_y(int i) { return object_y_high[i] << 8 | object_y_low[i]; }

/* ---- moving ---- */
static void move_object(int i) {
    add_speed(&object_x_fraction[i], &object_x_low[i], &object_x_high[i], speed_x_high[i] << 8 | speed_x_low[i]);
    add_speed(&object_y_fraction[i], &object_y_low[i], &object_y_high[i], speed_y_high[i] << 8 | speed_y_low[i]);
}

/* callers checked: they do not use what is left */
ENTRY(f_62_D871, .keeps = X) { move_object(rX = this_object); }

ENTRY(f_62_D8A6, .keeps = X) {
    add_speed(&camera_x_fraction, (u8 *)&camera_x, (u8 *)&camera_x + 1, camera_speed_x);
    add_speed(&camera_y_fraction, (u8 *)&camera_y, (u8 *)&camera_y + 1, camera_speed_y);
}

/* ---- where an object is shown ---- */
static void show_at(int i, u16 x, u16 y) {
    shown_x_low[i] = x;
    shown_x_high[i] = x >> 8;
    shown_y_low[i] = y;
    shown_y_high[i] = y >> 8;
}

static u16 shown_x(int i) { return shown_x_high[i] << 8 | shown_x_low[i]; }
static u16 shown_y(int i) { return shown_y_high[i] << 8 | shown_y_low[i]; }

/* its position counts from Kirby */
static void show_beside_kirby(int i) {
    show_at(i, shown_x(KIRBY) + object_x(i), shown_y(KIRBY) + object_y(i));
}

ENTRY(f_62_D8F8, .keeps = X) { show_beside_kirby(rX = this_object); }
ENTRY(f_62_D86B, .keeps = X) {
    rX = this_object;
    move_object(rX);
    show_beside_kirby(rX);
}

/* its position counts from the corner of the picture */
ENTRY(f_62_D923, .keeps = X) { show_at(rX, camera_x + object_x(rX), camera_y + object_y(rX)); }

/* ---- where to draw this object ---- */
ENTRY(f_62_D968, .keeps = X | Y) {
    drawn_x = shown_x(rX);
    drawn_y = shown_y(rX);
}

/* Z: within the 256 lines of the picture
 * callers checked: they do not use what is left */
ENTRY(f_62_D97D, .keeps = X | Y | ZERO) {
    drawn_x = shown_x(rX) - camera_x;
    drawn_y = shown_y(rX) - camera_y;
    fZ = drawn_y < 256;
}

/* ---- scripts ---- */
/* a speed to the front follows */
ENTRY(f_62_E26A, .keeps = X) {
    rX = this_object;
    u16 speed = rd(script_place + 1) | rd(script_place + 2) << 8;
    if (facing[rX] & FACES_LEFT) speed = -speed;
    speed_x_low[rX] = speed;
    speed_x_high[rX] = speed >> 8;
    script_place += 2;
}
