/* Internal interfaces between runtime modules. */
#ifndef RUNTIME_H
#define RUNTIME_H

#include <stdarg.h>
#include <stdint.h>
#include <setjmp.h>
#include <stddef.h>
#include <string.h>

/* cpu.c */
extern int force_interp;
extern jmp_buf top_jmp;
extern uint16_t top_resume;
void do_nmi(uint16_t pc);
void do_irq(uint16_t pc);
void coverage_write(const char *path);
void runtime_stats(void);

/* save states: each module serializes its state into buf (save=1) or
 * restores it from buf (save=0); buf==NULL just returns the size. */
#define STATE_FIELD(buf, off, save, var) do {                         \
    if (buf) { if (save) memcpy((buf) + (off), &(var), sizeof(var));  \
               else memcpy(&(var), (buf) + (off), sizeof(var)); }      \
    (off) += sizeof(var); } while (0)
size_t ppu_state(uint8_t *buf, int save);
size_t ppu_regs_state(uint8_t *buf, int save);     /* without the picture */
size_t apu_state(uint8_t *buf, int save);
size_t mapper_state(uint8_t *buf, int save);

/* main.c */
extern int interrupt_depth;        /* cpu.c */
extern int smooth;                 /* no sprite limits, no slowdown */
#define BOOST_CYCLES (4 * 29781)
extern uint64_t boost_from, boost_end;  /* extra CPU time, see sync(); 0 = none running */
/* time as the PPU and APU see it: they stand still while the CPU gets extra time */
static inline uint64_t hardware_time(void) { return boost_end ? boost_from : cycles; }

/* mmc3.c */
extern int irq_line;               /* MMC3 is asserting /IRQ */
extern const uint8_t *chr_ptr[8];  /* 1 KB pattern table windows */
extern int mirror_horizontal;
void mapper_reset(void);
extern uint64_t irq_ready;         /* the CPU reacts to irq_line from this cycle on */
void mapper_clock(uint64_t cycle); /* one filtered PPU A12 rising edge */

/* ppu.c */
#define NES_W 256
#define NES_H 240
extern uint32_t framebuffer[NES_W * NES_H];
extern int nmi_pending;
void ppu_reset(void);
void ppu_catchup(void);
uint64_t ppu_next_event(void);
int ppu_blanking(void);
uint8_t ppu_read(uint16_t a);
void ppu_write(uint16_t a, uint8_t v);
void ppu_oam_dma(uint8_t page);

/* apu.c */
extern int apu_silent;
void apu_reset(void);
void apu_catchup(void);
uint8_t apu_read(uint16_t a);
void apu_write(uint16_t a, uint8_t v);
/* drains generated samples (mono int16 at APU_RATE) */
int apu_take_samples(int16_t *out, int max);
#define APU_RATE 48000
extern double apu_stretch;         /* samples made per sample due; keeps sound and picture in step */

/* state.c */
size_t state_size(void);
size_t trial_state(uint8_t *buf, int save);        /* what decomp.c rolls back */
void state_capture(uint8_t *buf, uint16_t pc);
void state_apply(const uint8_t *buf);              /* everything but where the program is */
void state_restore(const uint8_t *buf) __attribute__((noreturn));
int state_save_file(const char *path, uint16_t pc);
uint8_t *state_load_file(const char *path);

/* main.c */
extern long frame_no, opt_frames;
size_t io_state(uint8_t *buf, int save);
uint8_t input_get(long index);
void input_set(long index, uint8_t b);
void input_truncate(long len);
extern uint8_t pad_state;          /* bit0=A,1=B,2=Select,3=Start,4=Up,5=Down,6=Left,7=Right */
void frame_complete(void);         /* called by PPU at vblank start */
void runtime_shutdown(void);

void hooks_init(void);

/* main.c: a message box, for players without a console */
void show_fatal(const char *fmt, va_list ap);

#endif
