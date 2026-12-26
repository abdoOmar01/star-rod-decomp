/* star-rod.ini, see settings.c */
#ifndef SETTINGS_H
#define SETTINGS_H
#include <SDL.h>

#define MAX_BINDINGS 4
typedef struct {
    int aspect_w, aspect_h;         /* 0:0 = follow the window, -1 = original 256x240 */
    int scale;                      /* initial window height = 240 * scale */
    int fullscreen;
    int smooth;                     /* no sprite limits, no slowdown */
    int volume;                     /* 0..100 */
    int keys[8][MAX_BINDINGS];      /* SDL scancodes per NES button, 0 = none */
    int pads[8][MAX_BINDINGS];      /* SDL controller buttons per NES button, -1 = none */
} settings_t;
extern settings_t settings;

int settings_aspect(const char *text);          /* parse an aspect value; 0 if invalid */
void settings_load(const char *path);           /* writes a default file if there is none */
#endif
