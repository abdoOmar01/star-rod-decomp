/* Settings file: "name = value" lines, # comments. Unknown or invalid entries
 * are reported and leave the default in place. */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "settings.h"

settings_t settings;

static const char default_ini[] =
    "# Kirby's Adventure settings. Delete this file to get the defaults back.\n"
    "\n"
    "# Picture shape: window (fill the window, whatever its shape), original (4:3-style\n"
    "# 256x240 picture, exactly like the NES), or a fixed shape such as 16:9 or 16:10.\n"
    "aspect = window\n"
    "\n"
    "# Window height in steps of 240 pixels (3 = 720).\n"
    "scale = 3\n"
    "\n"
    "# yes or no. F11 or Alt+Enter switches while playing.\n"
    "fullscreen = no\n"
    "\n"
    "# yes: no flickering or cut characters, no slowdown. no: exactly like the NES.\n"
    "smooth = yes\n"
    "\n"
    "# 0 to 100\n"
    "volume = 100\n"
    "\n"
    "# Keyboard: up to 4 keys per button, separated by commas. Names as printed on a\n"
    "# US keyboard: A, 1, Space, Return, Left Shift, Up, Keypad 0, ...\n"
    "key.a      = X\n"
    "key.b      = Z\n"
    "key.select = Right Shift, Backspace\n"
    "key.start  = Return\n"
    "key.up     = Up\n"
    "key.down   = Down\n"
    "key.left   = Left\n"
    "key.right  = Right\n"
    "\n"
    "# Gamepad: a, b, x, y, back, start, leftshoulder, rightshoulder, leftstick,\n"
    "# rightstick, dpup, dpdown, dpleft, dpright. The left stick always moves.\n"
    "pad.a      = a\n"
    "pad.b      = b, x\n"
    "pad.select = back\n"
    "pad.start  = start\n"
    "pad.up     = dpup\n"
    "pad.down   = dpdown\n"
    "pad.left   = dpleft\n"
    "pad.right  = dpright\n";

static const char *const buttons[8] = {"a", "b", "select", "start", "up", "down", "left", "right"};

int settings_aspect(const char *v) {
    int w, h;
    if (!SDL_strcasecmp(v, "window")) { settings.aspect_w = settings.aspect_h = 0; return 1; }
    if (!SDL_strcasecmp(v, "original")) { settings.aspect_w = settings.aspect_h = -1; return 1; }
    if (sscanf(v, "%d:%d", &w, &h) != 2 || w <= 0 || h <= 0 || w > 10000 || h > 10000) return 0;
    settings.aspect_w = w;
    settings.aspect_h = h;
    return 1;
}

static int number(const char *v, int lo, int hi, int *out) {
    char *end;
    long n = SDL_strtol(v, &end, 10);
    if (end == v || *end || n < lo || n > hi) return 0;
    *out = (int)n;
    return 1;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) e--;
    *e = 0;
    return s;
}

static int bindings(char *v, int is_key, int out[MAX_BINDINGS]) {
    int found[MAX_BINDINGS], n = 0;
    for (char *next; v; v = next) {
        next = strchr(v, ',');
        if (next) *next++ = 0;
        char *name = trim(v);
        if (!*name) continue;
        int code = is_key ? (int)SDL_GetScancodeFromName(name) : (int)SDL_GameControllerGetButtonFromString(name);
        if (n == MAX_BINDINGS || code == (is_key ? 0 : -1)) return 0;
        found[n++] = code;
    }
    for (int i = 0; i < MAX_BINDINGS; i++) out[i] = i < n ? found[i] : is_key ? 0 : -1;
    return 1;
}

static int set(const char *name, char *v) {
    if (!strcmp(name, "aspect")) return settings_aspect(v);
    if (!strcmp(name, "scale")) return number(v, 1, 20, &settings.scale);
    if (!strcmp(name, "volume")) return number(v, 0, 100, &settings.volume);
    if (!strcmp(name, "fullscreen") || !strcmp(name, "smooth")) {
        int yes = !SDL_strcasecmp(v, "yes") || !SDL_strcasecmp(v, "true") || !strcmp(v, "1");
        int no = !SDL_strcasecmp(v, "no") || !SDL_strcasecmp(v, "false") || !strcmp(v, "0");
        if (yes || no) *(name[0] == 's' ? &settings.smooth : &settings.fullscreen) = yes;
        return yes || no;
    }
    for (int i = 0; i < 8; i++) {
        if (!strncmp(name, "key.", 4) && !strcmp(name + 4, buttons[i])) return bindings(v, 1, settings.keys[i]);
        if (!strncmp(name, "pad.", 4) && !strcmp(name + 4, buttons[i])) return bindings(v, 0, settings.pads[i]);
    }
    return 0;
}

static void line(char *text, const char *where, int number) {
    char original[256];
    snprintf(original, sizeof original, "%s", trim(text));
    char *t = trim(text);
    if (!*t || *t == '#' || *t == ';' || *t == '[') return;
    char *eq = strchr(t, '=');
    if (eq) *eq = 0;
    if (!eq || !set(trim(t), trim(eq + 1)))
        fprintf(stderr, "%s line %d not understood: %s\n", where, number, original);
}

void settings_load(const char *path) {
    char buf[256];
    int n = 0;
    for (const char *p = default_ini; *p;) {
        size_t len = strcspn(p, "\n");
        snprintf(buf, sizeof buf, "%.*s", (int)len, p);
        line(buf, "defaults", ++n);
        p += len + (p[len] == '\n');
    }
    if (!path) return;
    FILE *f = fopen(path, "r");
    if (!f) {
        if ((f = fopen(path, "w"))) { fputs(default_ini, f); fclose(f); }
        return;
    }
    for (n = 0; fgets(buf, sizeof buf, f);) line(buf, path, ++n);
    fclose(f);
}
