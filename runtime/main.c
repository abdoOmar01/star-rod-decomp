/* SDL2 front end, I/O dispatch, scheduling and test hooks. */
#ifdef COUNTERS
#include <process.h>
#endif
#include <stdlib.h>
#include <string.h>
#define SDL_MAIN_HANDLED
#include <SDL.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include "nes.h"
#include "runtime.h"
#include "wide.h"
#include "settings.h"
#include "decomp.h"

uint8_t pad_state;
static uint8_t pad_shift, pad_strobe;

/* options */
static int opt_headless, opt_fast, opt_scale;
static const char *opt_aspect, *opt_window_shot;
static int opt_window_w, opt_window_h;
long opt_frames = -1;
static const char *opt_replay, *opt_record, *opt_ramlog, *opt_coverage;
static long opt_shot_frame = -1;
static const char *opt_shot_file;
static int opt_shot_every;
static long opt_shots_from;
static int opt_wide_check;
static FILE *pace_log;                  /* --pace-log: frame, time shown in ms, samples waiting */
static int opt_smooth = -1;             /* -1: as in star-rod.ini; off when headless */
static const char *opt_shot_dir;
static int opt_log_shown;
static FILE *ramdump_f;
static FILE *wav_f;
static uint32_t wav_samples;

static void wav_header(FILE *f, uint32_t n) {
    uint32_t rate = APU_RATE, bytes = n * 2;
    uint8_t h[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,
                     0,0,0,0,0,0,0,0,2,0,16,0,'d','a','t','a',0,0,0,0};
    uint32_t riff = 36 + bytes, brate = rate * 2;
    memcpy(h + 4, &riff, 4); memcpy(h + 24, &rate, 4); memcpy(h + 28, &brate, 4); memcpy(h + 40, &bytes, 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
    fseek(f, 0, SEEK_END);
}
#define MAX_POKES 512
static struct { uint16_t addr; uint8_t val; long from, to; } pokes[MAX_POKES];
static int npokes;

/* save states */
static const char *opt_sram;
static const char *opt_save_file, *opt_load_file;
static long opt_save_at = -1;
static char quick_save_path[1100] = "star-rod.state";
static int boundary_pending, save_req, load_req;

/* state */
long frame_no;
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static SDL_AudioDeviceID audio_dev;
static SDL_GameController *pad;
static FILE *record_f, *ramlog_f;

/* input log: entry i is the pad state latched at the end of frame i+1
 * (replay file contents) */
static uint8_t *input_log;
static long input_len, input_cap;

uint8_t input_get(long i) { return (i >= 0 && i < input_len) ? input_log[i] : 0; }
void input_set(long i, uint8_t b) {
    if (i < 0) return;
    if (i >= input_cap) {
        long n = input_cap ? input_cap : 4096;
        while (n <= i) n *= 2;
        input_log = realloc(input_log, n);
        memset(input_log + input_cap, 0, n - input_cap);
        input_cap = n;
    }
    input_log[i] = b;
    if (i >= input_len) input_len = i + 1;
}
void input_truncate(long len) { if (len < input_len) input_len = len < 0 ? 0 : len; }
static uint8_t record_last = 0xFF;
static long record_run;

/* ---- input ---- */
static const char btn_chars[] = "ABsSUDLR";

static uint8_t parse_buttons(const char *s) {
    uint8_t b = 0;
    for (; *s; s++)
        for (int i = 0; i < 8; i++)
            if (*s == btn_chars[i]) b |= 1 << i;
    return b;
}

static void format_buttons(uint8_t b, char *out) {
    int n = 0;
    for (int i = 0; i < 8; i++)
        if (b & (1 << i)) out[n++] = btn_chars[i];
    if (!n) out[n++] = '.';
    out[n] = 0;
}

static void record_flush(void) {
    if (record_f && record_run) {
        char buf[16];
        format_buttons(record_last, buf);
        fprintf(record_f, "%ld %s\n", record_run, buf);
        record_run = 0;
    }
}

static uint8_t read_live_input(void) {
    uint8_t b = 0;
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    int alt = k[SDL_SCANCODE_LALT] || k[SDL_SCANCODE_RALT];
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < MAX_BINDINGS; j++) {
            int key = settings.keys[i][j], button = settings.pads[i][j];
            if (key && k[key] && !(alt && key == SDL_SCANCODE_RETURN)) b |= 1 << i;
            if (pad && button >= 0 && SDL_GameControllerGetButton(pad, button)) b |= 1 << i;
        }
    if (pad) {
        int ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        int ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        if (ay < -16000) b |= 0x10;
        if (ay > 16000) b |= 0x20;
        if (ax < -16000) b |= 0x40;
        if (ax > 16000) b |= 0x80;
    }
    /* no opposing directions */
    if ((b & 0x30) == 0x30) b &= ~0x30;
    if ((b & 0xC0) == 0xC0) b &= ~0xC0;
    return b;
}

static int load_replay(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[64];
    long n, pos = 0;
    while (fscanf(f, "%ld %63s", &n, buf) == 2) {
        uint8_t b = parse_buttons(buf);
        for (long k = 0; k < n; k++) input_set(pos++, b);
    }
    fclose(f);
    return 1;
}

static uint8_t next_input(void) {
    long i = frame_no - 1;
    if (i < input_len) return input_get(i);
    if (opt_headless) return 0;
    return read_live_input();
}

size_t io_state(uint8_t *buf, int save) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, frame_no);
    STATE_FIELD(buf, o, save, pad_state);
    STATE_FIELD(buf, o, save, pad_shift);
    STATE_FIELD(buf, o, save, pad_strobe);
    return o;
}

/* ---- I/O ---- */
uint8_t io_read(uint16_t a) {
    if (a < 0x4000) return ppu_read(a);
    if (a == 0x4016) {
        uint8_t r;
        if (pad_strobe) r = pad_state & 1;
        else { r = pad_shift & 1; pad_shift = (pad_shift >> 1) | 0x80; }
        return r | 0x40;
    }
    if (a == 0x4017) return 0x40;
    if (a == 0x4015) return apu_read(a);
    return 0;
}

void io_write(uint16_t a, uint8_t v) {
    if (a < 0x4000) { ppu_write(a, v); return; }
    if (a == 0x4014) { ppu_oam_dma(v); return; }
    if (a == 0x4016) {
        pad_strobe = v & 1;
        if (pad_strobe) pad_shift = pad_state;
        return;
    }
    if (a <= 0x4017) apu_write(a, v);
}

/* ---- scheduling ---- */
static void frame_boundary(uint16_t pc) {
    /* The C stack cannot be saved: wait until recompiled code runs on its own. */
    if (suspended) return;
    if (load_req) {
        load_req = 0;
        uint8_t *b = state_load_file(quick_save_path);
        if (b) state_restore(b);   /* does not return (buffer is leaked once per load) */
        fprintf(stderr, "no save state in %s\n", quick_save_path);
    }
    if (c_depth) return;
    if (opt_save_file && frame_no >= opt_save_at) {
        if (!state_save_file(opt_save_file, pc)) fatal("cannot write %s", opt_save_file);
        if (verbose) fprintf(stderr, "saved state at frame %ld\n", frame_no);
        opt_save_file = NULL;
    }
    if (save_req) {
        save_req = 0;
        fprintf(stderr, state_save_file(quick_save_path, pc) ? "state saved to %s\n" : "cannot save %s\n",
                quick_save_path);
    }
}

/* --smooth: after each frame's NMI the main program gets this much CPU time for
 * free, so it finishes its work even where the NES would slow down. For the PPU
 * and APU no time passes meanwhile. */
int smooth;
uint64_t boost_from, boost_end;

void sync(uint16_t pc) {
    if (FROZEN) { suspended_sync(); return; }
    if (boost_end) {
        if (cycles < boost_end && !nmi_pending && !(irq_line && !fI)) { next_event = boost_end; return; }
        cycles = boost_from;
        boost_end = 0;
    }
    if (ssp > 1000) fatal("calls pile up");
    ppu_catchup();
    if (boundary_pending) {
        /* first instruction boundary after a frame completed: the place where
         * states are saved/loaded (before the vblank NMI is taken) */
        boundary_pending = 0;
        frame_boundary(pc);
    }
    if (nmi_pending) {
        nmi_pending = 0;
        do_nmi(pc);
        /* On the NES this takes until the next picture has begun, and the game relies on that:
         * 24:A283 switches the interrupt off and on. The C functions need less time. */
        if (run_mode == RUN_C && !interrupt_depth)
            while (ppu_blanking()) {
                cycles = ppu_next_event();
                ppu_catchup();
            }
        if (smooth && !interrupt_depth && !nmi_pending) {
            boost_from = cycles;
            boost_end = next_event = cycles + BOOST_CYCLES;
            return;
        }
    } else if (irq_line && !fI && cycles >= irq_ready) {
        do_irq(pc);
    }
    next_event = ppu_next_event();
    if (irq_line && !fI && irq_ready < next_event) next_event = irq_ready;
    if (nmi_pending) next_event = 0;
}

/* ---- battery save ---- */
static char data_dir[1024];     /* where saves and settings live: next to the exe, or app data */
static char sram_path[1040];

static void find_data_dir(void) {
    char probe[1040];
    char *dir = SDL_GetBasePath();
    snprintf(data_dir, sizeof data_dir, "%s", dir ? dir : "");
    SDL_free(dir);
    snprintf(probe, sizeof probe, "%sstar-rod.tmp", data_dir);
    FILE *f = fopen(probe, "wb");
    if (f) {
        fclose(f);
        remove(probe);
    } else if ((dir = SDL_GetPrefPath("star-rod", "star-rod"))) {   /* read-only folder */
        snprintf(data_dir, sizeof data_dir, "%s", dir);
        SDL_free(dir);
    }
    snprintf(quick_save_path, sizeof quick_save_path, "%sstar-rod.state", data_dir);
}
/* $7903-$79E6: three files of 38 bytes, each twice: checksum (sum, exclusive or), then
 * what 61:BDDC lists: percentage, lives, score, level, the doors already opened... */
#define SAVE_FROM 0x1903
#define SAVE_TO 0x19E7
static uint8_t sram_saved[sizeof wram];   /* what the file holds, or gets now */

static int sram_write(const char *path) {
    char tmp[1060];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(sram_saved, 1, sizeof sram_saved, f) == sizeof sram_saved;
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp); return 0; }
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return rename(tmp, path) == 0;
#endif
}

/* The disk can take longer than a frame, so a thread writes while the game goes on. */
static SDL_Thread *sram_thread;
static SDL_atomic_t sram_written;
static int sram_failed;

static int sram_writer(void *unused) {
    (void)unused;
    int ok = sram_write(sram_path);
    SDL_AtomicSet(&sram_written, 1);
    return ok;
}

static void sram_result(int ok) {
    if (!ok && !sram_failed) fprintf(stderr, "cannot write battery save %s\n", sram_path);
    sram_failed = !ok;
}

/* The game keeps its save data in the work RAM next to scratch that changes all the
 * time; only SAVE_FROM..SAVE_TO is watched for changes.
 * wait: return only when the file is complete. */
static void sram_flush(int wait) {
    if (!sram_path[0]) return;
    if (sram_thread && (wait || SDL_AtomicGet(&sram_written))) {
        int ok;
        SDL_WaitThread(sram_thread, &ok);
        sram_thread = NULL;
        sram_result(ok);
    }
    if (sram_thread || (!sram_failed && !memcmp(sram_saved + SAVE_FROM, wram + SAVE_FROM, SAVE_TO - SAVE_FROM))) return;
    memcpy(sram_saved, wram, sizeof wram);
    SDL_AtomicSet(&sram_written, 0);
    if (!wait) sram_thread = SDL_CreateThread(sram_writer, "save", NULL);
    if (!sram_thread) sram_result(sram_write(sram_path));
}

static void sram_load(void) {
    memset(wram, 0, sizeof wram);
    if (opt_sram) snprintf(sram_path, sizeof sram_path, "%s", opt_sram);
    else if (!opt_headless) snprintf(sram_path, sizeof sram_path, "%sstar-rod.srm", data_dir);
    if (!sram_path[0]) return;
    FILE *f = fopen(sram_path, "rb");
    if (f) {
        if (fread(wram, 1, sizeof wram, f) != sizeof wram)
            fprintf(stderr, "battery save %s is incomplete\n", sram_path);
        fclose(f);
    }
    memcpy(sram_saved, wram, sizeof wram);
}

/* ---- output helpers ---- */
static void save_bmp(const char *path) {
    int wide = wide_width > NES_W || smooth;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(wide ? wide_fb : framebuffer, wide_width, NES_H, 32,
                                                        wide_width * 4, SDL_PIXELFORMAT_XRGB8888);
    if (s) {
        SDL_SaveBMP(s, path);
        SDL_FreeSurface(s);
    }
}

static uint32_t fnv1a(const uint8_t *p, size_t n, uint32_t h) {
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

/* same idea on whole pixels, for the framebuffer */
static uint32_t hash_words(const uint32_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; h ^= h >> 15; }
    return h;
}

void runtime_shutdown(void) {
    if (verbose) {
        runtime_stats();
        fprintf(stderr, "rooms: %ld frames, %ld late", wide_frames, wide_late);
        if (opt_wide_check) fprintf(stderr, ", %ld of %ld differ from the original picture", wide_mismatched, wide_checked);
        fputc('\n', stderr);
    }
    sram_flush(1);
    record_flush();
    if (record_f) { fclose(record_f); record_f = NULL; }
    if (ramlog_f) { fclose(ramlog_f); ramlog_f = NULL; }
    if (ramdump_f) { fclose(ramdump_f); ramdump_f = NULL; }
    if (pace_log) { fclose(pace_log); pace_log = NULL; }
    if (wide_sprite_log) { fclose(wide_sprite_log); wide_sprite_log = NULL; }
    if (wav_f) { wav_header(wav_f, wav_samples); fclose(wav_f); wav_f = NULL; }
    if (opt_coverage) coverage_write(opt_coverage);
    if (audio_dev) SDL_CloseAudioDevice(audio_dev);
    SDL_Quit();
}

/* The picture sets the pace: on a display near 60 Hz one frame per refresh, else
 * a timer at the speed of the NES. The sound is stretched by at most 0.5% to
 * stay in step, so its queue neither runs dry nor grows. */
#define NES_HZ 60.0988
#define QUEUE_TARGET (APU_RATE / 60 * 3)    /* samples */
static int vsync;               /* SDL_RenderPresent waits for the display */

static void choose_vsync(void) {
    SDL_DisplayMode m;
    int d = SDL_GetWindowDisplayIndex(win);
    int want = !opt_fast && d >= 0 && SDL_GetCurrentDisplayMode(d, &m) == 0 && m.refresh_rate >= 59 && m.refresh_rate <= 61;
    if (want == vsync) return;
    if (SDL_RenderSetVSync(ren, want) != 0) want = 0;
    vsync = want;
}

static void queue_audio(void) {
    int16_t buf[4096];
    int n, queued = audio_dev ? SDL_GetQueuedAudioSize(audio_dev) / 2 : 0;
    while ((n = apu_take_samples(buf, 4096)) > 0) {
        if (settings.volume < 100)
            for (int i = 0; i < n; i++) buf[i] = buf[i] * settings.volume / 100;
        /* far behind (the window was held or hidden): skip instead of lagging */
        if (audio_dev && queued < QUEUE_TARGET * 4) SDL_QueueAudio(audio_dev, buf, n * 2);
        if (wav_f) { fwrite(buf, 2, n, wav_f); wav_samples += n; }
    }
    if (!audio_dev || opt_fast) return;
    if (queued == 0) {          /* start or gap: silence first, so it cannot run dry again at once */
        static const int16_t silence[QUEUE_TARGET];
        SDL_QueueAudio(audio_dev, silence, sizeof silence);
        return;
    }
    static double level = QUEUE_TARGET;         /* smoothed: the device takes blocks */
    level += (queued - level) / 32;
    double error = (QUEUE_TARGET - level) / QUEUE_TARGET;
    apu_stretch = 1 + 0.005 * SDL_clamp(error, -1, 1);
}

static void pace(void) {
    static uint64_t next;
    if (opt_fast) return;
    uint64_t freq = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
    /* with vsync only a safety limit, for when the display does not hold us back */
    uint64_t frame = (uint64_t)(freq / (vsync ? 64.0 : NES_HZ));
    if (vsync ? now >= next : now > next + frame * 4) next = now;
    while ((now = SDL_GetPerformanceCounter()) < next)
        if (next - now > freq / 500) SDL_Delay((Uint32)((next - now) * 1000 / freq - 1));
    next += frame;
}

/* ---- window ---- */
static SDL_Texture *big;        /* picture enlarged by a whole number, then fitted smoothly */
static int big_w, big_h, tex_w;

/* Shape of the picture for a window: square pixels, 240 lines. */
static void choose_width(int win_w, int win_h) {
    int w = NES_W;
    if (settings.aspect_w == 0) w = (NES_H * win_w + win_h - 1) / win_h;
    else if (settings.aspect_w > 0) w = (NES_H * settings.aspect_w + settings.aspect_h - 1) / settings.aspect_h;
    w = (w + 1) & ~1;           /* rounded up: at most a pixel is cut off at each side */
    wide_width = SDL_clamp(w, NES_W, WIDE_MAX);
}

static void present(void) {
    int ww, wh;
    SDL_GetRendererOutputSize(ren, &ww, &wh);
    if (ww < 1 || wh < 1) return;
    int wide = wide_width > NES_W || smooth;
    if (!tex || tex_w != wide_width) {
        if (tex) SDL_DestroyTexture(tex);
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, wide_width, NES_H);
        tex_w = wide_width;
    }
    SDL_UpdateTexture(tex, NULL, wide ? wide_fb : framebuffer, wide_width * 4);

    double scale = SDL_min((double)wh / NES_H, (double)ww / (wide_width - (wide_width > NES_W ? 3 : 0)));
    int whole = SDL_max((int)SDL_ceil(scale - 0.001), 1);
    int w = wide_width * whole, h = NES_H * whole;
    if (!big || big_w != w || big_h != h) {
        if (big) SDL_DestroyTexture(big);
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
        big = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_TARGET, w, h);
        big_w = w;
        big_h = h;
    }
    SDL_FRect dst = {0, 0, (float)(wide_width * scale), (float)(NES_H * scale)};
    dst.x = (ww - dst.w) / 2;
    dst.y = (wh - dst.h) / 2;
    if (big && SDL_SetRenderTarget(ren, big) == 0) {
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_SetRenderTarget(ren, NULL);
        SDL_RenderClear(ren);
        SDL_RenderCopyF(ren, big, NULL, &dst);
    } else {
        SDL_RenderClear(ren);
        SDL_RenderCopyF(ren, tex, NULL, &dst);
    }
    if (opt_window_shot && frame_no == opt_frames) {
        SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, ww, wh, 32, SDL_PIXELFORMAT_XRGB8888);
        if (s && SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_XRGB8888, s->pixels, s->pitch) == 0)
            SDL_SaveBMP(s, opt_window_shot);
        SDL_FreeSurface(s);
    }
    SDL_RenderPresent(ren);
    if (pace_log)
        fprintf(pace_log, "%ld %.3f %u\n", frame_no, SDL_GetPerformanceCounter() * 1000.0 / SDL_GetPerformanceFrequency(),
                audio_dev ? SDL_GetQueuedAudioSize(audio_dev) / 2 : 0);
    /* applies from the next frame on: wide_fb of this one is already built */
    choose_width(ww, wh);
}

static void set_fullscreen(int on) {
    settings.fullscreen = on;
    SDL_SetWindowFullscreen(win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
}

/* With text enlarged to 125 % and so on, Windows would enlarge the finished
 * picture too, and blur it. SDL has no working setting against that. */
static void use_real_pixels(void) {
#ifdef _WIN32
    HMODULE user = GetModuleHandleA("user32.dll");
    BOOL (WINAPI *set)(HANDLE) = user ? (BOOL (WINAPI *)(HANDLE))(void *)GetProcAddress(user, "SetProcessDpiAwarenessContext") : NULL;
    if (!set || !set((HANDLE)-4)) SetProcessDPIAware();     /* -4 = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, from Windows 10 on */
#endif
}

/* 96 at 100 % */
static int screen_dpi(void) {
#ifdef _WIN32
    HDC dc = GetDC(NULL);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(NULL, dc);
    return dpi;
#else
    return 96;
#endif
}

static void open_window(void) {
    int h = NES_H * settings.scale, w;
    if (settings.aspect_w > 0) w = h * settings.aspect_w / settings.aspect_h;
    else if (settings.aspect_w < 0) w = NES_W * settings.scale;
    else w = h * 16 / 9;
    w = w * screen_dpi() / 96;
    h = h * screen_dpi() / 96;
    if (opt_window_w) { w = opt_window_w; h = opt_window_h; }
    choose_width(w, h);
    win = SDL_CreateWindow("Kirby's Adventure", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                           SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_SetWindowMinimumSize(win, NES_W, NES_H);
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");      /* more even than SDL's first choice, Direct3D 9 */
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    if (!win || !ren) fatal("cannot open a window: %s", SDL_GetError());
    if (settings.fullscreen) set_fullscreen(1);
    choose_vsync();
}

void show_fatal(const char *fmt, va_list ap) {
    if (opt_headless || !win) return;
    char what[256], text[512];
    vsnprintf(what, sizeof what, fmt, ap);
    snprintf(text, sizeof text, "The game had to stop: %s\n\nYour saved files are kept.", what);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Kirby's Adventure", text, NULL);
}

static void apply_pokes(void) {
    for (int i = 0; i < npokes; i++)
        if (frame_no >= pokes[i].from && frame_no <= pokes[i].to) {
            if (pokes[i].addr >= 0x6000) wram[pokes[i].addr & 0x1FFF] = pokes[i].val;
            else ram[pokes[i].addr & 0x7FF] = pokes[i].val;
        }
}

void frame_complete(void) {
    frame_no++;
    if (suspended) {                    /* a trial run: only what the game can notice */
        int16_t unheard[4096];
        while (apu_take_samples(unheard, 4096) > 0) {}
        apply_pokes();
        pad_state = next_input();
        next_event = cycles;
        timed_frame(hash_words(framebuffer, NES_W * NES_H));
        return;
    }

    uint32_t h = 0;
    if (ramlog_f) {
        /* RAM hash skips the dead part of the stack page ($0100..$0100+S),
         * which holds leftovers of earlier pushes, not program state */
        h = fnv1a(ram, 0x100, 2166136261u);
        h = fnv1a(ram + 0x101 + rS, 0xFF - rS, h);
        h = fnv1a(ram + 0x200, 0x600, h);
        h = fnv1a(wram, sizeof wram, h);
    }
    if (ramdump_f) { fwrite(ram, 1, sizeof ram, ramdump_f); fwrite(wram, 1, sizeof wram, ramdump_f); }
    /* test pokes: forced RAM values, applied identically in every mode */
    apply_pokes();
    if (wide_width > NES_W || smooth || opt_wide_check) wide_compose(opt_wide_check);
    if (ramlog_f) {
        int shown = opt_log_shown && (wide_width > NES_W || smooth);
        uint32_t fh = shown ? hash_words(wide_fb, wide_width * NES_H) : hash_words(framebuffer, NES_W * NES_H);
        fprintf(ramlog_f, "%ld %08X %llu %08X\n", frame_no, h, (unsigned long long)cycles, fh);
    }
    if (opt_shot_file && frame_no == opt_shot_frame) save_bmp(opt_shot_file);
    if (opt_shot_dir && opt_shot_every && frame_no >= opt_shots_from && frame_no % opt_shot_every == 0) {
        char path[512];
        snprintf(path, sizeof path, "%s/frame%06ld.bmp", opt_shot_dir, frame_no);
        save_bmp(path);
    }

    if (!opt_headless) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT ||
                (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE)) {
                runtime_shutdown();
                exit(0);
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = SDL_GameControllerOpen(e.cdevice.which);
            if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad == SDL_GameControllerFromInstanceID(e.cdevice.which)) {
                SDL_GameControllerClose(pad);
                pad = NULL;
            }
            if (e.type == SDL_RENDER_TARGETS_RESET || e.type == SDL_RENDER_DEVICE_RESET) {
                if (big) SDL_DestroyTexture(big);
                if (tex) SDL_DestroyTexture(tex);
                big = tex = NULL;
            }
            if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                if (e.key.keysym.scancode == SDL_SCANCODE_F11 ||
                    (e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT)))
                    set_fullscreen(!settings.fullscreen);
                if (e.key.keysym.scancode == SDL_SCANCODE_F5) save_req = 1;
                if (e.key.keysym.scancode == SDL_SCANCODE_F7) load_req = 1;
            }
        }
        if (frame_no % 32 == 0) choose_vsync();     /* the window may have moved */
        queue_audio();
        pace();
        present();
    } else {
        int16_t buf[4096];
        int n;
        while ((n = apu_take_samples(buf, 4096)) > 0)
            if (wav_f) { fwrite(buf, 2, n, wav_f); wav_samples += n; }
    }

    if (frame_no % 60 == 0) sram_flush(opt_headless);

    pad_state = next_input();
    if (record_f) {
        if (pad_state != record_last) { record_flush(); record_last = pad_state; }
        record_run++;
    }

    boundary_pending = 1;
    next_event = cycles;   /* make sure sync() runs at the next instruction */

    if (opt_frames >= 0 && frame_no >= opt_frames) {
        runtime_shutdown();
        exit(run_mode == RUN_VERIFY ? verify_report() : 0);
    }
}

static void usage(void) {
    fprintf(stderr,
            "usage: star-rod [options]\n"
            "  --interp            run everything through the 6502 interpreter (reference)\n"
            "  --original          run the recompiled 6502 code only, not the C versions in src/\n"
            "  --verify            compare every C version with the original on each call\n"
            "  --verify-waits N    also functions that wait, for N frames each (default 0)\n"
            "  --verify-only LIST  only these functions, for example \"f_62_C698 f_62_C43A\"\n"
            "  --keep-time         play with the C versions, but let each take as long as the original\n"
            "  --scramble          with --verify: also destroy declared scratch variables\n"
            "  --headless          no window/audio, run as fast as possible\n"
            "  --fast              no frame pacing\n"
            "  --frames N          exit after N frames\n"
            "  --scale N           window height in steps of 240\n"
            "  --aspect SHAPE      window, original or W:H (overrides star-rod.ini)\n"
            "  --smooth, --exact   without or with the sprite limits and slowdown of the NES\n"
            "  --window WxH        window size in pixels\n"
            "  --window-shot FILE  save the window contents at the last frame (needs --frames)\n"
            "  --replay FILE       play inputs from FILE (lines: <frames> <buttons ABsSUDLR or .>)\n"
            "  --record FILE       record inputs to FILE\n"
            "  --ramlog FILE       write per-frame RAM hash, cycles and hash of the NES picture\n"
            "  --log-shown         hash the picture as it is shown (wide, no sprite limits) instead\n"
            "  --shot N FILE       save BMP screenshot at frame N\n"
            "  --shots DIR K       save BMP every K frames into DIR\n"
            "  --no-sprites        leave them out of the smooth or wide map picture\n"
            "  --shots-from N      ... starting with frame N\n"
            "  --coverage FILE     merge interpreter coverage into FILE on exit\n"
            "  --ramdump FILE      append raw 2KB RAM + 8KB work RAM per frame to FILE\n"
            "  --wav FILE          write audio output to a WAV file\n"
            "  --poke ADDR=VAL[@FROM-TO]  force RAM byte every frame (hex), optionally only\n"
            "                      in frames FROM..TO (decimal), for testing\n"
            "  --save-at N FILE    write a save state at frame N\n"
            "  --load FILE         start from a save state\n"
            "  --width N           headless picture width in pixels, 256 (original) to 640\n"
            "  --sprite-log FILE   list the characters shown in each frame (tools/flash.py)\n"
            "  --pace-log FILE     when each frame was shown\n"
            "  --wide-check        compare the widescreen map renderer with the real picture\n"
            "  --sram FILE         battery save file (default: star-rod.srm next to the exe;\n"
            "                      headless runs keep no battery save unless this is given)\n"
            "  -v                  verbose\n"
            "keys: arrows, X=A, Z=B, Enter=Start, RShift/Backspace=Select (see star-rod.ini);\n"
            "F11 or Alt+Enter=fullscreen, F5=save state, F7=load, Esc=quit\n");
    exit(2);
}

int main(int argc, char **argv) {
#ifdef COUNTERS                 /* tools/tested.py: runs at the same time would overwrite each other's counters */
    char counters[600];
    snprintf(counters, sizeof counters, "GCOV_PREFIX=" COUNTERS "/%d", _getpid());
    _putenv(counters);
#endif
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
#define NEED(n) if (i + (n) >= argc) usage();
        if (!strcmp(a, "--interp")) { force_interp = 1; run_mode = RUN_ORIGINAL; }
        else if (!strcmp(a, "--headless")) opt_headless = 1;
        else if (!strcmp(a, "--fast")) opt_fast = 1;
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (!strcmp(a, "--frames")) { NEED(1); opt_frames = atol(argv[++i]); }
        else if (!strcmp(a, "--scale")) { NEED(1); opt_scale = atoi(argv[++i]); }
        else if (!strcmp(a, "--original")) run_mode = RUN_ORIGINAL;
        else if (!strcmp(a, "--verify")) run_mode = RUN_VERIFY;
        else if (!strcmp(a, "--keep-time")) keep_time = 1;
        else if (!strcmp(a, "--verify-waits")) { NEED(1); timed_budget = atol(argv[++i]); }
        else if (!strcmp(a, "--scramble")) scramble_scratch = 1;
        else if (!strcmp(a, "--smooth")) opt_smooth = 1;
        else if (!strcmp(a, "--exact")) opt_smooth = 0;
        else if (!strcmp(a, "--aspect")) { NEED(1); opt_aspect = argv[++i]; }
        else if (!strcmp(a, "--window")) { NEED(1); if (sscanf(argv[++i], "%dx%d", &opt_window_w, &opt_window_h) != 2) usage(); }
        else if (!strcmp(a, "--window-shot")) { NEED(1); opt_window_shot = argv[++i]; }
        else if (!strcmp(a, "--replay")) { NEED(1); opt_replay = argv[++i]; }
        else if (!strcmp(a, "--record")) { NEED(1); opt_record = argv[++i]; }
        else if (!strcmp(a, "--log-shown")) opt_log_shown = 1;
        else if (!strcmp(a, "--ramlog")) { NEED(1); opt_ramlog = argv[++i]; }
        else if (!strcmp(a, "--coverage")) { NEED(1); opt_coverage = argv[++i]; }
        else if (!strcmp(a, "--wav")) { NEED(1); if (!(wav_f = fopen(argv[++i], "wb"))) usage(); wav_header(wav_f, 0); }
        else if (!strcmp(a, "--ramdump")) { NEED(1); if (!(ramdump_f = fopen(argv[++i], "wb"))) usage(); }
        else if (!strcmp(a, "--poke")) {
            NEED(1);
            unsigned ad, va;
            long from = 0, to = 0x7FFFFFFF;
            const char *spec = argv[++i];
            if (sscanf(spec, "%x=%x", &ad, &va) != 2 || npokes >= MAX_POKES) usage();
            const char *at = strchr(spec, '@');
            if (at && sscanf(at + 1, "%ld-%ld", &from, &to) != 2) usage();
            pokes[npokes].addr = ad; pokes[npokes].val = va;
            pokes[npokes].from = from; pokes[npokes].to = to; npokes++;
        }
        else if (!strcmp(a, "--verify-only")) { NEED(1); verify_only = argv[++i]; }
        else if (!strcmp(a, "--save-at")) { NEED(2); opt_save_at = atol(argv[++i]); opt_save_file = argv[++i]; }
        else if (!strcmp(a, "--load")) { NEED(1); opt_load_file = argv[++i]; }
        else if (!strcmp(a, "--width")) { NEED(1); int w = atoi(argv[++i]); wide_width = SDL_clamp(w, NES_W, WIDE_MAX) & ~1; }
        else if (!strcmp(a, "--sprite-log")) { NEED(1); if (!(wide_sprite_log = fopen(argv[++i], "w"))) usage(); }
        else if (!strcmp(a, "--pace-log")) { NEED(1); if (!(pace_log = fopen(argv[++i], "w"))) usage(); }
        else if (!strcmp(a, "--wide-check")) opt_wide_check++;        /* twice: report every frame */
        else if (!strcmp(a, "--sram")) { NEED(1); opt_sram = argv[++i]; }
        else if (!strcmp(a, "--shot")) { NEED(2); opt_shot_frame = atol(argv[++i]); opt_shot_file = argv[++i]; }
        else if (!strcmp(a, "--no-sprites")) wide_no_sprites = 1;
        else if (!strcmp(a, "--shots-from")) { NEED(1); opt_shots_from = atol(argv[++i]); }
        else if (!strcmp(a, "--shots")) { NEED(2); opt_shot_dir = argv[++i]; opt_shot_every = atoi(argv[++i]); }
        else usage();
    }

    if (opt_replay && !load_replay(opt_replay)) { fprintf(stderr, "cannot open %s\n", opt_replay); return 1; }
    if (opt_record && !(record_f = fopen(opt_record, "w"))) { fprintf(stderr, "cannot open %s\n", opt_record); return 1; }
    if (opt_ramlog && !(ramlog_f = fopen(opt_ramlog, "w"))) { fprintf(stderr, "cannot open %s\n", opt_ramlog); return 1; }

    SDL_SetMainReady();
    if (opt_headless) {
        SDL_Init(0);
    } else {
        use_real_pixels();
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) {
            fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
            return 1;
        }
        find_data_dir();
        char ini[1040];
        snprintf(ini, sizeof ini, "%sstar-rod.ini", data_dir);
        settings_load(ini);
        if (opt_scale) settings.scale = opt_scale;
        if (opt_aspect && !settings_aspect(opt_aspect)) usage();
        if (opt_smooth < 0) opt_smooth = settings.smooth;
        open_window();
        SDL_AudioSpec want = {0}, have;
        want.freq = APU_RATE;
        want.format = AUDIO_S16SYS;
        want.channels = 1;
        want.samples = 512;
        audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (audio_dev) SDL_PauseAudioDevice(audio_dev, 0);
        else fprintf(stderr, "audio unavailable: %s\n", SDL_GetError());
        if (verbose) fprintf(stderr, "video driver %s, audio %s\n", SDL_GetCurrentVideoDriver(),
                             audio_dev ? SDL_GetCurrentAudioDriver() : "none");
        for (int j = 0; j < SDL_NumJoysticks(); j++)
            if (SDL_IsGameController(j)) { pad = SDL_GameControllerOpen(j); break; }
    }

    smooth = opt_smooth > 0;
    hooks_init();
    ppu_reset();
    apu_reset();
    apu_silent = opt_headless && !wav_f;
    memset(ram, 0, sizeof ram);
    mapper_reset();
    sram_load();
    cycles = 7;
    next_event = 0;

    uint16_t start = rd(0xFFFC) | (rd(0xFFFD) << 8);
    static int loaded;
    if (setjmp(top_jmp)) start = top_resume;
    interrupt_depth = 0;
    c_depth = original_depth = suspended = timed = 0;
    if (boost_end) cycles = boost_from;     /* a restart in the middle of extra CPU time */
    boost_end = next_event = 0;
    if (opt_load_file && !loaded) {
        loaded = 1;
        uint8_t *b = state_load_file(opt_load_file);
        if (!b) { fprintf(stderr, "cannot load state %s\n", opt_load_file); return 1; }
        state_restore(b);
    }
    ssp = 0;
    next_fn = NULL;
    next_pending = 0;
    dispatch(start);
    run_trampoline();
    fatal("top-level code returned (ssp=%d)", ssp);
    return 1;
}
