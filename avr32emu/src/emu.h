#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "dwarf.h"
#include "elf.h"
#include "soc.h"

/* Output change log, same shape as the native harness emulator's. */
enum log_type { LOG_CV, LOG_TR, LOG_II_TX, LOG_II_RX };
#define LOG_DATA_MAX 16
#define LOG_CAP 65536

struct log_entry {
    uint64_t seq, t;
    uint8_t type, ch, len;
    uint16_t value;
    uint8_t data[LOG_DATA_MAX];
};

struct emu;

struct board {
    const char *name;
    const struct board_ops *soc_ops;
    const uint8_t *tr_pins;
    int ntr;
    void (*init)(struct emu *e);
    void (*before_boot)(struct emu *e);
    void (*after_boot)(struct emu *e);
    bool (*dispatch)(struct emu *e, const char *cmd, char *rest);
    void (*state_json)(struct emu *e);
    /* flash-resident state the harness saves and loads as "nvram" */
    bool (*nvram)(struct emu *e, uint32_t *addr, uint32_t *size);
};

struct emu {
    struct soc *soc;
    struct elf_info elf;
    const struct board *board;
    bool booted;
    uint32_t sym_event_next, sym_tcticks;
    uint16_t dac[4];
    uint16_t adc[4];
    struct log_entry *log;
    uint64_t log_n, log_seq;     /* entries kept: seq [log_seq - log_n, log_seq) */
    /* hooks that the command loop stops on */
    bool stop_at_event_next;
    uint32_t scratch_next;       /* bump allocator in the emulator-only RAM */
    /* the firmware's event queue indexes (events.c statics), for idle detection */
    uint32_t sym_putidx, sym_getidx;
    bool event_loop_idle;
    uint64_t last_event_next_cycles, max_loop_cycles;
    uint32_t max_loop_pc_hint;   /* pc of the event_next call after the longest gap */
    uint64_t event_posts, event_next_calls;
    struct monome_dev *monome;
    struct dwarf *dwarf;         /* NULL when the ELF has no DWARF 2 */
    /* canned follower replies for the leader side: after a write starting with
     * `cmd` to `addr`, a read returns `data` */
    struct ii_response { uint8_t addr, cmd, len; uint8_t data[LOG_DATA_MAX]; } ii_responses[64];
    int nii_responses;
    uint8_t ii_last_cmd[128];
    bool runtime_ready;
};

/* JSON value of a variable expression ("scene_state.variables.a"); false if unknown */
bool emu_json_var(struct emu *e, const char *expr);
void emu_write_guest(struct emu *e, uint32_t addr, const void *src, size_t len);
void emu_write_guest32(struct emu *e, uint32_t addr, uint32_t v);
uint32_t emu_read_guest32(struct emu *e, uint32_t addr);
/* reads a scalar (int/bool/enum/pointer) at addr with the given type */
int64_t emu_read_scalar(struct emu *e, uint32_t addr, const struct dw_type *t);

/* Calls a firmware function synchronously, as an interrupt handler could: the
 * CPU state is saved, the call runs to completion, then state is restored. */
uint32_t emu_call(struct emu *e, uint32_t fn, uint32_t r12, uint32_t r11, uint32_t r10);
/* up to five register arguments, the rest on the stack (AVR32 ABI) */
uint32_t emu_call_n(struct emu *e, uint32_t fn, int nargs, const uint32_t *args);
/* cycle budget of one injected call (default 50M; preset parsing needs more) */
extern uint64_t emu_call_budget;
/* A guest address that runs a host function when called by firmware code; the
 * handler must finish with cpu_hook_return(). */
uint32_t emu_host_fn(struct emu *e, cpu_hook_fn fn, void *ctx);
/* Prepares the C runtime (.data copy, stack) so firmware functions can be
 * called before boot; the firmware's own crt0 redoes this at boot. */
void emu_init_runtime(struct emu *e);
/* emulator-only guest RAM for hook data */
uint32_t emu_scratch_alloc(struct emu *e, uint32_t size);
/* value of a 1/2/4-byte firmware variable; file NULL for a global */
uint32_t emu_read_var(struct emu *e, const char *file, const char *name);

/* virtual grid/arc on the firmware's FTDI serial interface (monome_dev.c) */
void monome_dev_init(struct emu *e);
bool monome_dev_dispatch(struct emu *e, const char *cmd, char *rest);
void monome_dev_state_json(struct emu *e);

/* Version of the stdin/stdout command protocol, shared with emu/core/emu.h and
 * src/protocol.ts: the daemon refuses an emulator that reports another. */
#define EMU_PROTOCOL 1

extern const struct board board_ansible;
extern const struct board board_teletype;

struct emu *emu_new(struct soc *soc, const char *elf_path, const struct board *board);
/* virtual time in ms, from the firmware's own tick counter */
uint64_t emu_time_ms(struct emu *e);
void emu_log(struct emu *e, enum log_type type, uint8_t ch, uint16_t value, const uint8_t *data, uint8_t len);
void emu_advance_ms(struct emu *e, uint32_t ms);
/* runs the firmware in 1 ms slices until pred() is true or max_ms have passed */
bool emu_run_until(struct emu *e, bool (*pred)(void *ctx), void *ctx, uint32_t max_ms);
/* Runs until the firmware's main loop asks for an event with an empty queue
 * (what the native harness does after injecting input); bounded by max_ms. */
bool emu_run_until_idle(struct emu *e, uint32_t max_ms);
/* runs until the firmware first polls for an event; returns false on failure */
bool emu_boot(struct emu *e, char *err, size_t errlen);
/* reads one command per line from `in`, answers on stdout; returns on EOF or quit */
void emu_command_loop(struct emu *e, FILE *in);

/* follower side used by the rack bus: an external leader writes to / reads from us */
bool emu_follower_write(struct emu *e, uint8_t addr, const uint8_t *data, int len);
bool emu_follower_read(struct emu *e, uint8_t addr, uint8_t *data, int len);

/* rack bus to other emulators via the daemon (rackbus.c) */
void rackbus_init(void);
bool rackbus_active(void);
bool rackbus_set_active(struct emu *e, bool on);
void rackbus_tick(struct emu *e);
bool rackbus_tx(struct emu *e, uint8_t addr, const uint8_t *data, int len);
int rackbus_rx(struct emu *e, uint8_t addr, uint8_t *data, int len);
void rackbus_poll_addr(struct emu *e);

/* reply helpers */
void emu_out(const char *fmt, ...);
void emu_out_hex(const uint8_t *data, size_t len);
void emu_reply_ok(void);
void emu_reply_err(const char *fmt, ...);
int emu_hex_decode(const char *hex, uint8_t *dst, size_t max);
