// Mock implementations of the AVR32/ASF/libavr32 hardware layer.
// Derived from monome-rack's firmware/mock_hardware (GPL-2).

#include <stdio.h>
#include <string.h>

#include <valgrind/callgrind.h>

#include "emu.h"

#include "events.h"
#include "i2c.h"
#include "spi.h"
#include "types.h"

uint8_t emu_screen[EMU_SCREEN_H][EMU_SCREEN_W];
bool emu_gpio[EMU_GPIO_PINS];
uint16_t emu_adc[4];
uint16_t emu_dac[4];
uint32_t emu_event_drops;
int emu_ii_follower_addr = -1;

////////////////////////////////////////////////////////////////////////////////
// output log

#define LOG_CAPACITY 65536

static emu_log_entry_t log_ring[LOG_CAPACITY];
static uint64_t log_next = 0;

void emu_log(emu_log_type_t type, uint8_t ch, uint16_t value, const uint8_t* data,
             uint8_t len) {
    emu_log_entry_t* e = &log_ring[log_next % LOG_CAPACITY];
    e->seq = log_next++;
    e->t = tcTicks;
    e->type = type;
    e->ch = ch;
    e->value = value;
    if (len > EMU_LOG_DATA_MAX) len = EMU_LOG_DATA_MAX;
    e->len = len;
    if (len) memcpy(e->data, data, len);
}

uint64_t emu_log_next_seq(void) {
    return log_next;
}

const emu_log_entry_t* emu_log_from(uint64_t seq) {
    uint64_t oldest = log_next > LOG_CAPACITY ? log_next - LOG_CAPACITY : 0;
    if (seq < oldest) seq = oldest;
    if (seq >= log_next) return NULL;
    return &log_ring[seq % LOG_CAPACITY];
}

const emu_log_entry_t* emu_log_after(const emu_log_entry_t* e) {
    return emu_log_from(e->seq + 1);
}

////////////////////////////////////////////////////////////////////////////////
// time and interrupts

volatile uint64_t tcTicks = 0;
volatile u8 tcOverflow = 0;

u64 get_ticks(void) {
    return tcTicks;
}

u8 irqs_pause(void) {
    return 0;
}
void irqs_resume(u8 irq_flags) {}

u8 __real_event_post(event_t* e);
u8 __wrap_event_post(event_t* e) {
    u8 ok = __real_event_post(e);
    if (!ok) emu_event_drops++;
    return ok;
}

////////////////////////////////////////////////////////////////////////////////
// board init

void sysclk_init(void) {}
void init_dbg_rs232(long pba_hz) {}
void init_gpio(void) {}
void init_spi(void) {}
void init_adc(void) {}
void init_tc(void) {}
void init_usb_host(void) {}
void init_i2c_leader(void) {
    emu_ii_follower_addr = -1;
    emu_bus_follower_addr_changed();
}
void init_i2c_follower(uint8_t addr) {
    // the TWI address register is 7 bits, so e.g. 0xA0 answers at 0x20
    emu_ii_follower_addr = addr & 0x7f;
    emu_bus_follower_addr_changed();
}
void init_i2c_slave(uint8_t addr) {
    init_i2c_follower(addr);
}
void init_i2c_master(void) {
    init_i2c_leader();
}
void register_interrupts(void) {}
void init_oled(void) {}
void screen_startup(void) {}

////////////////////////////////////////////////////////////////////////////////
// gpio

bool gpio_get_pin_value(uint32_t pin) {
    return pin < EMU_GPIO_PINS ? emu_gpio[pin] : false;
}

static void set_pin(uint32_t pin, bool v) {
    if (pin >= EMU_GPIO_PINS) return;
    bool changed = emu_gpio[pin] != v;
    emu_gpio[pin] = v;
    if (!changed) return;
    for (int i = 0; i < emu_tr_out_count; i++)
        if (emu_tr_out_pins[i] == pin) emu_log(LOG_TR, i, v, NULL, 0);
}

void gpio_tgl_gpio_pin(uint32_t pin) {
    set_pin(pin, pin < EMU_GPIO_PINS && !emu_gpio[pin]);
}

void gpio_set_gpio_pin(uint32_t pin) {
    set_pin(pin, true);
}
void gpio_clr_gpio_pin(uint32_t pin) {
    set_pin(pin, false);
}
void gpio_set_pin_high(uint32_t pin) {
    set_pin(pin, true);
}
void gpio_set_pin_low(uint32_t pin) {
    set_pin(pin, false);
}

////////////////////////////////////////////////////////////////////////////////
// adc

void adc_convert(u16 (*dst)[4]) {
    for (int i = 0; i < 4; i++) (*dst)[i] = emu_adc[i];
}

////////////////////////////////////////////////////////////////////////////////
// spi: two daisy-chained 2-channel DACs. Each transaction writes the far device
// first (CV 3/4), then the near one (CV 1/2). Commands: 0x31 = channel A,
// 0x38 = channel B, each followed by a 12-bit value left-aligned in 16 bits.

static enum { SPI_CMD, SPI_HI, SPI_LO, SPI_ARG1, SPI_ARG2 } spi_state = SPI_CMD;
static uint8_t spi_cmd;
static uint16_t spi_word;
static int spi_word_index;

spi_status_t spi_selectChip(volatile void* spi, uint8_t chip) {
    spi_state = SPI_CMD;
    spi_word_index = 0;
    return SPI_OK;
}

spi_status_t spi_unselectChip(volatile void* spi, uint8_t chip) {
    return SPI_OK;
}

spi_status_t spi_write(volatile void* spi, uint16_t data) {
    uint8_t byte = data & 0xff;
    switch (spi_state) {
        case SPI_CMD:
            spi_cmd = byte;
            spi_state = (byte == 0x31 || byte == 0x38) ? SPI_HI : SPI_ARG1;
            break;
        case SPI_HI:
            spi_word = byte << 8;
            spi_state = SPI_LO;
            break;
        case SPI_LO: {
            spi_word |= byte;
            int cv = (spi_word_index == 0 ? 2 : 0) + (spi_cmd == 0x38 ? 1 : 0);
            uint16_t v = spi_word >> 4;
            if (emu_dac[cv] != v) {
                emu_dac[cv] = v;
                emu_log(LOG_CV, cv, v, NULL, 0);
            }
            spi_word_index++;
            spi_state = SPI_CMD;
            break;
        }
        case SPI_ARG1: spi_state = SPI_ARG2; break;
        case SPI_ARG2: spi_state = SPI_CMD; break;
    }
    return SPI_OK;
}

////////////////////////////////////////////////////////////////////////////////
// screen

static u8 screen_flipped = 0;

void screen_draw_region(u8 x, u8 y, u8 w, u8 h, u8* data) {
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            int sx = x + i, sy = y + j;
            if (screen_flipped) {
                sx = EMU_SCREEN_W - 1 - sx;
                sy = EMU_SCREEN_H - 1 - sy;
            }
            if (sx >= 0 && sx < EMU_SCREEN_W && sy >= 0 && sy < EMU_SCREEN_H)
                emu_screen[sy][sx] = data[j * w + i] & 0xf;
        }
    }
}

void screen_draw_region_offset(u8 x, u8 y, u8 w, u8 h, u32 len, u8* data,
                               u32 off) {}

void screen_set_direction(u8 flipped) {
    screen_flipped = flipped;
}

void screen_clear(void) {
    memset(emu_screen, 0, sizeof(emu_screen));
}

////////////////////////////////////////////////////////////////////////////////
// flash

void* flashc_memset8(void* dst, uint8_t src, size_t nbytes, bool erase) {
    memset(dst, src, nbytes);
    return dst;
}

void* flashc_memset16(void* dst, uint16_t src, size_t nbytes, bool erase) {
    for (size_t i = 0; i + 2 <= nbytes; i += 2) memcpy((u8*)dst + i, &src, 2);
    return dst;
}

void* flashc_memset32(void* dst, uint32_t src, size_t nbytes, bool erase) {
    for (size_t i = 0; i + 4 <= nbytes; i += 4) memcpy((u8*)dst + i, &src, 4);
    return dst;
}

void* flashc_memset64(void* dst, uint64_t src, size_t nbytes, bool erase) {
    for (size_t i = 0; i + 8 <= nbytes; i += 8) memcpy((u8*)dst + i, &src, 8);
    return dst;
}

void* flashc_memcpy(void* dst, const void* src, size_t nbytes, bool erase) {
    memmove(dst, src, nbytes);
    return dst;
}

////////////////////////////////////////////////////////////////////////////////
// i2c leader. Followers are other emulators in the same rack (see bus.c), or
// else a table of canned responses keyed by address and the first byte of the
// last message sent to that address.

#define II_RESPONSES 256

typedef struct {
    uint8_t addr, cmd, len;
    uint8_t data[EMU_LOG_DATA_MAX];
} ii_response_t;

static ii_response_t ii_responses[II_RESPONSES];
static int ii_response_count = 0;
static uint8_t ii_last_cmd[256];

void emu_ii_set_response(uint8_t addr, uint8_t cmd, const uint8_t* data, uint8_t len) {
    if (len > EMU_LOG_DATA_MAX) len = EMU_LOG_DATA_MAX;
    ii_response_t* r = NULL;
    for (int i = 0; i < ii_response_count; i++)
        if (ii_responses[i].addr == addr && ii_responses[i].cmd == cmd)
            r = &ii_responses[i];
    if (!r) {
        if (ii_response_count == II_RESPONSES) return;
        r = &ii_responses[ii_response_count++];
    }
    r->addr = addr;
    r->cmd = cmd;
    r->len = len;
    memcpy(r->data, data, len);
}

int i2c_leader_tx(uint8_t addr, uint8_t* data, uint8_t l) {
    if (l >= 1) ii_last_cmd[addr] = data[0];
    emu_log(LOG_II_TX, addr, 0, data, l);
    emu_bus_tx(addr, data, l);
    return 0;
}

int i2c_leader_rx(uint8_t addr, uint8_t* data, uint8_t l) {
    memset(data, 0, l);
    if (emu_bus_rx(addr, data, l)) {
        emu_log(LOG_II_RX, addr, 0, data, l);
        return 0;
    }
    for (int i = 0; i < ii_response_count; i++) {
        ii_response_t* r = &ii_responses[i];
        if (r->addr == addr && r->cmd == ii_last_cmd[addr]) {
            memcpy(data, r->data, r->len < l ? r->len : l);
            break;
        }
    }
    emu_log(LOG_II_RX, addr, 0, data, l);
    return 0;
}

// follower side, mirroring libavr32's i2c.c: a write calls process_ii, which
// may queue reply bytes for the leader's next read with ii_tx_queue

volatile process_ii_t process_ii;

static uint8_t follower_tx_buf[8];
static uint8_t follower_tx_read, follower_tx_write;

void ii_tx_queue(uint8_t data) {
    follower_tx_buf[follower_tx_write] = data;
    follower_tx_write = (follower_tx_write + 1) & 7;
}

uint8_t twi_follower_tx(void) {
    if (follower_tx_write == follower_tx_read) return 27;
    uint8_t d = follower_tx_buf[follower_tx_read];
    follower_tx_read = (follower_tx_read + 1) & 7;
    return d;
}

void twi_follower_rx(uint8_t u8_value) {}
void twi_follower_stop(void) {}

bool emu_ii_follower_write(uint8_t addr, const uint8_t* data, uint8_t len) {
    if (emu_ii_follower_addr < 0 || addr != emu_ii_follower_addr || !process_ii) return false;
    // copy, as process_ii may modify the buffer
    uint8_t buf[64];
    if (len > sizeof(buf)) len = sizeof(buf);
    memcpy(buf, data, len);
    // runs in interrupt context on hardware
    CALLGRIND_TOGGLE_COLLECT;
    process_ii(buf, len);
    CALLGRIND_TOGGLE_COLLECT;
    // let the main loop handle events process_ii posted
    emu_run_firmware();
    return true;
}

bool emu_ii_follower_read(uint8_t addr, uint8_t* data, uint8_t len) {
    if (emu_ii_follower_addr < 0 || addr != emu_ii_follower_addr) return false;
    for (uint8_t i = 0; i < len; i++) data[i] = twi_follower_tx();
    return true;
}

////////////////////////////////////////////////////////////////////////////////
// usb: midi and disk mode are not emulated (grid and arc: monome_dev.c)

// libavr32's usb.c tracks enumerations so the firmware can keep bulk traffic
// off the bus during one. Nothing here enumerates (devices just appear), so no
// enumeration is ever in progress.
volatile uint8_t usb_enumeration_active = 0;

void cdc_write(uint8_t* data, uint32_t bytes) {}
void cdc_read(void) {}
void cdc_setup(void) {}
u8* cdc_rx_buf(void) {
    return 0;
}
u8 cdc_rx_bytes(void) {
    return 0;
}
u8 cdc_rx_busy(void) {
    return 0;
}
u8 cdc_tx_busy(void) {
    return 0;
}
u8 cdc_connected(void) {
    return 0;
}

void midi_read(void) {}
bool midi_write(const u8* data, u32 bytes) {
    return true;
}
