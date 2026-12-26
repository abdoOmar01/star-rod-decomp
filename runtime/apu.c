/* NES 2A03 APU: 2 pulse, triangle, noise, DMC. Stepped per CPU cycle. */
#include <string.h>
#include <math.h>
#include "nes.h"
#include "runtime.h"
#include "decomp.h"

#define CPU_HZ 1789773.0

static const uint8_t length_table[32] = {
    10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30,
};
static const uint8_t duty_table[4][8] = {
    {0, 1, 0, 0, 0, 0, 0, 0}, {0, 1, 1, 0, 0, 0, 0, 0},
    {0, 1, 1, 1, 1, 0, 0, 0}, {1, 0, 0, 1, 1, 1, 1, 1},
};
static const uint8_t tri_table[32] = {
    15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
};
static const uint16_t noise_period[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068,
};
static const uint16_t dmc_rate[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54,
};

typedef struct {
    uint8_t start, loop_flag, constant, volume, divider, decay;
} envelope_t;

typedef struct {
    int enabled;
    uint8_t duty, step;
    uint16_t timer_period, timer;
    uint8_t length;
    envelope_t env;
    uint8_t sweep_enabled, sweep_period, sweep_negate, sweep_shift, sweep_reload, sweep_divider;
    int ones_complement;
} pulse_t;

typedef struct {
    int enabled;
    uint8_t control, linear_reload_val, linear, linear_reload;
    uint16_t timer_period, timer;
    uint8_t length, step;
} triangle_t;

typedef struct {
    int enabled;
    envelope_t env;
    uint8_t mode, length;
    uint16_t period, timer, shift;
} noise_t;

typedef struct {
    int enabled;
    uint8_t irq, loop, output;
    uint16_t rate, timer;
    uint16_t addr_start, len_start, addr, remaining;
    uint8_t buffer, buffer_full, shifter, bits, silence;
} dmc_t;

static pulse_t p1, p2;
static triangle_t tri;
static noise_t noi;
static dmc_t dmc;
static uint8_t frame_mode;
static uint32_t frame_cycle;
static uint64_t apu_cycles;

static float pulse_mix[31], tnd_mix[203];

#define SBUF 32768
static int16_t sbuf[SBUF];
static int s_head, s_tail;
static double s_acc, s_frac;
static int s_count;
static double hp_prev_in, hp_prev_out;
/* Nobody listens (headless tests): only run what the CPU can observe through
 * $4015, i.e. length counters and DMC progress. */
int apu_silent;

void apu_reset(void) {
    memset(&p1, 0, sizeof p1);
    memset(&p2, 0, sizeof p2);
    memset(&tri, 0, sizeof tri);
    memset(&noi, 0, sizeof noi);
    memset(&dmc, 0, sizeof dmc);
    p1.ones_complement = 1;
    noi.shift = 1;
    noi.period = noise_period[0];
    dmc.rate = dmc_rate[0];
    dmc.silence = 1;
    frame_mode = 0;
    frame_cycle = 0;
    apu_cycles = 0;
    pulse_mix[0] = 0;
    for (int i = 1; i < 31; i++) pulse_mix[i] = 95.52f / (8128.0f / i + 100.0f);
    tnd_mix[0] = 0;
    for (int i = 1; i < 203; i++) tnd_mix[i] = 163.67f / (24329.0f / i + 100.0f);
    s_head = s_tail = 0;
    s_acc = s_frac = 0;
    s_count = 0;
}

static void env_clock(envelope_t *e) {
    if (e->start) {
        e->start = 0;
        e->decay = 15;
        e->divider = e->volume;
    } else if (e->divider == 0) {
        e->divider = e->volume;
        if (e->decay) e->decay--;
        else if (e->loop_flag) e->decay = 15;
    } else {
        e->divider--;
    }
}

static inline uint8_t env_out(envelope_t *e) { return e->constant ? e->volume : e->decay; }

static uint16_t sweep_target(pulse_t *p) {
    uint16_t change = p->timer_period >> p->sweep_shift;
    if (p->sweep_negate) return p->timer_period - change - (p->ones_complement ? 1 : 0);
    return p->timer_period + change;
}

static int pulse_muted(pulse_t *p) {
    return p->timer_period < 8 || (!p->sweep_negate && sweep_target(p) > 0x7FF);
}

static void sweep_clock(pulse_t *p) {
    if (p->sweep_divider == 0 && p->sweep_enabled && p->sweep_shift && !pulse_muted(p))
        p->timer_period = sweep_target(p);
    if (p->sweep_divider == 0 || p->sweep_reload) {
        p->sweep_divider = p->sweep_period;
        p->sweep_reload = 0;
    } else {
        p->sweep_divider--;
    }
}

static void quarter_frame(void) {
    env_clock(&p1.env);
    env_clock(&p2.env);
    env_clock(&noi.env);
    if (tri.linear_reload) tri.linear = tri.linear_reload_val;
    else if (tri.linear) tri.linear--;
    if (!(tri.control & 0x80)) tri.linear_reload = 0;
}

static void half_frame(void) {
    if (p1.length && !p1.env.loop_flag) p1.length--;
    if (p2.length && !p2.env.loop_flag) p2.length--;
    if (tri.length && !(tri.control & 0x80)) tri.length--;
    if (noi.length && !noi.env.loop_flag) noi.length--;
    sweep_clock(&p1);
    sweep_clock(&p2);
}

static void frame_step(void) {
    frame_cycle++;
    if (frame_mode == 0) {
        switch (frame_cycle) {
        case 7457: quarter_frame(); break;
        case 14913: quarter_frame(); half_frame(); break;
        case 22371: quarter_frame(); break;
        case 29829: quarter_frame(); half_frame(); frame_cycle = 0; break;
        }
    } else {
        switch (frame_cycle) {
        case 7457: quarter_frame(); break;
        case 14913: quarter_frame(); half_frame(); break;
        case 22371: quarter_frame(); break;
        case 37281: quarter_frame(); half_frame(); frame_cycle = 0; break;
        }
    }
}

static void pulse_tick(pulse_t *p) {
    if (p->timer == 0) {
        p->timer = p->timer_period;
        p->step = (p->step + 1) & 7;
    } else {
        p->timer--;
    }
}

static inline uint8_t pulse_out(pulse_t *p) {
    if (!p->length || pulse_muted(p) || !duty_table[p->duty][p->step]) return 0;
    return env_out(&p->env);
}

static void dmc_tick(void) {
    if (!dmc.buffer_full && dmc.remaining) {
        dmc.buffer = rd(dmc.addr);
        dmc.buffer_full = 1;
        dmc.addr = dmc.addr == 0xFFFF ? 0x8000 : dmc.addr + 1;
        if (--dmc.remaining == 0 && dmc.loop) {
            dmc.addr = dmc.addr_start;
            dmc.remaining = dmc.len_start;
        }
    }
    if (dmc.timer) { dmc.timer--; return; }
    dmc.timer = dmc.rate - 1;
    if (!dmc.silence) {
        if (dmc.shifter & 1) { if (dmc.output <= 125) dmc.output += 2; }
        else { if (dmc.output >= 2) dmc.output -= 2; }
    }
    dmc.shifter >>= 1;
    if (dmc.bits) dmc.bits--;
    if (dmc.bits == 0) {
        dmc.bits = 8;
        if (dmc.buffer_full) {
            dmc.silence = 0;
            dmc.shifter = dmc.buffer;
            dmc.buffer_full = 0;
        } else {
            dmc.silence = 1;
        }
    }
}

static void push_sample(float s) {
    /* DC-blocking high-pass */
    double out = s - hp_prev_in + 0.996 * hp_prev_out;
    hp_prev_in = s;
    hp_prev_out = out;
    int v = (int)(out * 30000.0);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    int next = (s_head + 1) % SBUF;
    if (next == s_tail) return;  /* overflow: drop */
    sbuf[s_head] = (int16_t)v;
    s_head = next;
}

double apu_stretch = 1;

static void apu_cycle(void) {
    if (apu_silent) {
        dmc_tick();
        frame_step();
        apu_cycles++;
        return;
    }
    /* timers */
    if (apu_cycles & 1) {
        pulse_tick(&p1);
        pulse_tick(&p2);
    }
    if (tri.timer == 0) {
        tri.timer = tri.timer_period;
        if (tri.length && tri.linear && tri.timer_period >= 2) tri.step = (tri.step + 1) & 31;
    } else {
        tri.timer--;
    }
    if (noi.timer == 0) {
        noi.timer = noi.period - 1;
        uint16_t fb = (noi.shift & 1) ^ ((noi.shift >> (noi.mode ? 6 : 1)) & 1);
        noi.shift = (noi.shift >> 1) | (fb << 14);
    } else {
        noi.timer--;
    }
    dmc_tick();
    frame_step();
    apu_cycles++;

    /* mix */
    uint8_t s1 = pulse_out(&p1), s2 = pulse_out(&p2);
    uint8_t st = tri_table[tri.step];
    uint8_t sn = (noi.length && !(noi.shift & 1)) ? env_out(&noi.env) : 0;
    float out = pulse_mix[s1 + s2] + tnd_mix[3 * st + 2 * sn + dmc.output];
    s_acc += out;
    s_count++;
    s_frac += APU_RATE / CPU_HZ * apu_stretch;
    if (s_frac >= 1.0) {
        s_frac -= 1.0;
        push_sample((float)(s_acc / s_count));
        s_acc = 0;
        s_count = 0;
    }
}

void apu_catchup(void) {
    uint64_t now = hardware_time();
    while (apu_cycles < now) {
        if (apu_silent && dmc.timer && (dmc.buffer_full || !dmc.remaining)) {   /* jump to where something happens */
            uint32_t next = frame_cycle < 7457 ? 7457 : frame_cycle < 14913 ? 14913 : frame_cycle < 22371 ? 22371 : frame_mode ? 37281 : 29829;
            uint64_t n = now - apu_cycles;
            if (n > dmc.timer) n = dmc.timer;
            if (frame_cycle >= next) n = 0;
            else if (n > next - 1 - frame_cycle) n = next - 1 - frame_cycle;
            dmc.timer -= n;
            frame_cycle += n;
            apu_cycles += n;
            if (n) continue;
        }
        apu_cycle();
    }
}

int apu_take_samples(int16_t *out, int max) {
    int n = 0;
    while (s_tail != s_head && n < max) {
        out[n++] = sbuf[s_tail];
        s_tail = (s_tail + 1) % SBUF;
    }
    return n;
}

static void pulse_write(pulse_t *p, int reg, uint8_t d) {
    switch (reg) {
    case 0:
        p->duty = d >> 6;
        p->env.loop_flag = (d >> 5) & 1;
        p->env.constant = (d >> 4) & 1;
        p->env.volume = d & 15;
        break;
    case 1:
        p->sweep_enabled = d >> 7;
        p->sweep_period = (d >> 4) & 7;
        p->sweep_negate = (d >> 3) & 1;
        p->sweep_shift = d & 7;
        p->sweep_reload = 1;
        break;
    case 2:
        p->timer_period = (p->timer_period & 0x700) | d;
        break;
    case 3:
        p->timer_period = (p->timer_period & 0xFF) | ((d & 7) << 8);
        if (p->enabled) p->length = length_table[d >> 3];
        p->step = 0;
        p->env.start = 1;
        break;
    }
}

uint8_t apu_read(uint16_t a) {
    if (a == 0x4015) {
        if (!FROZEN) apu_catchup();
        return (p1.length ? 1 : 0) | (p2.length ? 2 : 0) | (tri.length ? 4 : 0) |
               (noi.length ? 8 : 0) | (dmc.remaining ? 16 : 0);
    }
    return 0;
}

void apu_write(uint16_t a, uint8_t d) {
    if (suspended) {
        suspended_apu_write(a, d);
        if (!timed) return;
    }
    apu_catchup();
    switch (a) {
    case 0x4000: case 0x4001: case 0x4002: case 0x4003: pulse_write(&p1, a & 3, d); break;
    case 0x4004: case 0x4005: case 0x4006: case 0x4007: pulse_write(&p2, a & 3, d); break;
    case 0x4008:
        tri.control = d;
        tri.linear_reload_val = d & 0x7F;
        break;
    case 0x400A: tri.timer_period = (tri.timer_period & 0x700) | d; break;
    case 0x400B:
        tri.timer_period = (tri.timer_period & 0xFF) | ((d & 7) << 8);
        if (tri.enabled) tri.length = length_table[d >> 3];
        tri.linear_reload = 1;
        break;
    case 0x400C:
        noi.env.loop_flag = (d >> 5) & 1;
        noi.env.constant = (d >> 4) & 1;
        noi.env.volume = d & 15;
        break;
    case 0x400E:
        noi.mode = d >> 7;
        noi.period = noise_period[d & 15];
        break;
    case 0x400F:
        if (noi.enabled) noi.length = length_table[d >> 3];
        noi.env.start = 1;
        break;
    case 0x4010:
        dmc.irq = d >> 7;
        dmc.loop = (d >> 6) & 1;
        dmc.rate = dmc_rate[d & 15];
        break;
    case 0x4011: dmc.output = d & 0x7F; break;
    case 0x4012: dmc.addr_start = 0xC000 | (d << 6); break;
    case 0x4013: dmc.len_start = (d << 4) | 1; break;
    case 0x4015:
        p1.enabled = d & 1; if (!p1.enabled) p1.length = 0;
        p2.enabled = (d >> 1) & 1; if (!p2.enabled) p2.length = 0;
        tri.enabled = (d >> 2) & 1; if (!tri.enabled) tri.length = 0;
        noi.enabled = (d >> 3) & 1; if (!noi.enabled) noi.length = 0;
        dmc.enabled = (d >> 4) & 1;
        if (!dmc.enabled) dmc.remaining = 0;
        else if (!dmc.remaining) { dmc.addr = dmc.addr_start; dmc.remaining = dmc.len_start; }
        break;
    case 0x4017:
        frame_mode = d >> 7;
        frame_cycle = 0;
        if (frame_mode) { quarter_frame(); half_frame(); }
        break;
    }
}

size_t apu_state(uint8_t *buf, int save) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, p1);
    STATE_FIELD(buf, o, save, p2);
    STATE_FIELD(buf, o, save, tri);
    STATE_FIELD(buf, o, save, noi);
    STATE_FIELD(buf, o, save, dmc);
    STATE_FIELD(buf, o, save, frame_mode);
    STATE_FIELD(buf, o, save, frame_cycle);
    STATE_FIELD(buf, o, save, apu_cycles);
    STATE_FIELD(buf, o, save, s_acc);
    STATE_FIELD(buf, o, save, s_frac);
    STATE_FIELD(buf, o, save, s_count);
    STATE_FIELD(buf, o, save, hp_prev_in);
    STATE_FIELD(buf, o, save, hp_prev_out);
    if (buf && !save) s_head = s_tail = 0;  /* drop queued samples */
    return o;
}
