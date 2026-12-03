#ifndef _EMU_H_
#define _EMU_H_

// Version of the stdin/stdout command protocol, shared with
// avr32emu/src/emu.h and src/protocol.ts: the daemon refuses an emulator that
// reports another ("hello").
#define EMU_PROTOCOL 1

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EMU_SCREEN_W 128
#define EMU_SCREEN_H 64
#define EMU_GPIO_PINS 64
#define EMU_PIN_NMI 13

////////////////////////////////////////////////////////////////////////////////
// hardware state (hw.c)

typedef enum { LOG_CV, LOG_TR, LOG_II_TX, LOG_II_RX } emu_log_type_t;

#define EMU_LOG_DATA_MAX 16

typedef struct {
    uint64_t seq;
    uint64_t t;
    emu_log_type_t type;
    uint8_t ch;  // CV/TR: 0-based output. II: address
    uint16_t value;
    uint8_t len;  // II: data length
    uint8_t data[EMU_LOG_DATA_MAX];
} emu_log_entry_t;

extern uint8_t emu_screen[EMU_SCREEN_H][EMU_SCREEN_W];
extern bool emu_gpio[EMU_GPIO_PINS];
extern uint16_t emu_adc[4];
extern uint16_t emu_dac[4];  // 12-bit DAC values, indexed by CV output (0 = CV 1)
extern uint32_t emu_event_drops;
extern int emu_ii_follower_addr;  // -1 when not an i2c follower

extern volatile uint64_t tcTicks;

void emu_log(emu_log_type_t type, uint8_t ch, uint16_t value, const uint8_t* data,
             uint8_t len);
uint64_t emu_log_next_seq(void);
// the entry with the given seq, or the oldest retained one after it, or NULL
const emu_log_entry_t* emu_log_from(uint64_t seq);
const emu_log_entry_t* emu_log_after(const emu_log_entry_t* e);

void emu_ii_set_response(uint8_t addr, uint8_t cmd, const uint8_t* data, uint8_t len);
// i2c follower side: a leader wrote data to us, or reads len bytes from us
bool emu_ii_follower_write(uint8_t addr, const uint8_t* data, uint8_t len);
bool emu_ii_follower_read(uint8_t addr, uint8_t* data, uint8_t len);

////////////////////////////////////////////////////////////////////////////////
// runner and time (main.c)

extern bool emu_booted;

// runs the firmware's main loop until it waits on an empty event queue
void emu_run_firmware(void);
void emu_advance(uint32_t ms);
void emu_post(uint8_t type, int32_t data);
// busy waits: time passes and timer interrupts run, but not the main loop
void emu_delay_us(uint32_t us);
void emu_delay_ms(uint32_t ms);
// posts an event and lets the main loop handle it, as an interrupt would
void emu_interrupt_event(uint8_t type, int32_t data);

////////////////////////////////////////////////////////////////////////////////
// i2c bus to other emulators in the same rack (bus.c). Active when fd 3 is open.

void emu_bus_init(void);
bool emu_bus_active(void);
bool emu_bus_set_active(bool on);
// returns true if a linked emulator is the follower at addr
bool emu_bus_tx(uint8_t addr, const uint8_t* data, uint8_t len);
bool emu_bus_rx(uint8_t addr, uint8_t* data, uint8_t len);
// called before each tick this emulator drives, so the rack advances together
void emu_bus_tick(void);
void emu_bus_follower_addr_changed(void);

////////////////////////////////////////////////////////////////////////////////
// monome serial devices: grid and arc (monome_dev.c)

bool monome_dev_dispatch(const char* cmd, char* rest);
void monome_dev_state_json(void);

////////////////////////////////////////////////////////////////////////////////
// output helpers (main.c)

void emu_out(const char* fmt, ...);
void emu_out_json_string(const char* s);
void emu_out_hex(const uint8_t* data, size_t len);
void emu_out_int_array(const char* name, const int16_t* v, int n);
void emu_reply_ok(void);
void emu_reply_err(const char* fmt, ...);
int emu_hex_decode(const char* hex, uint8_t* dst, size_t max);
// parses a duration in ms; -1 if invalid
long emu_parse_ms(const char* s);

// growable byte buffer
typedef struct {
    uint8_t* buf;
    size_t len, cap, pos;
} emu_buf_t;
void emu_buf_write(emu_buf_t* b, const void* data, size_t len);
void emu_buf_free(emu_buf_t* b);

////////////////////////////////////////////////////////////////////////////////
// provided by each module (modules/<name>/module.c)

extern const char* const emu_module_name;
// GPIO pins of the TR outputs, whose changes are logged
extern const uint8_t emu_tr_out_pins[];
extern const int emu_tr_out_count;

// before any commands
void module_init(void);
// prepares flash etc. before the firmware's main() runs
void module_before_boot(void);
void module_after_boot(void);
// handles module specific commands; returns false if cmd isn't one
bool module_dispatch(const char* cmd, char* rest);
// extra fields for the state reply, each starting with ','
void module_state_json(void);
void module_nvram(void** ptr, size_t* size);

#endif
