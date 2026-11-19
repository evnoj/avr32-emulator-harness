// A virtual monome grid or arc on the FTDI USB serial interface, speaking the
// mext protocol. libavr32's monome.c runs unmodified on top: device detection,
// queries, key/encoder parsing and LED updates all go through it.

#include <stdio.h>
#include <string.h>

#include "emu.h"

#include "events.h"
#include "monome.h"
#include "types.h"

typedef enum { DEV_NONE, DEV_GRID, DEV_ARC } dev_type_t;

static dev_type_t dev_type = DEV_NONE;
static bool connected = false;
static uint8_t grid_cols = 16, grid_rows = 8;
static uint8_t arc_encs = 4;
static bool varibright = true;

// LED levels 0-15
static uint8_t grid_leds[16][16];
static uint8_t arc_leds[4][64];

// device -> module bytes, delivered on ftdi_read
#define RX_QUEUE 4096
static uint8_t rx_queue[RX_QUEUE];
static size_t rx_queue_len = 0;
static uint8_t rx_buffer[64];
static uint8_t rx_count = 0;

// module -> device bytes, parsed as mext commands
static uint8_t tx_pending[512];
static size_t tx_pending_len = 0;

static void queue_rx(const uint8_t* data, size_t len) {
    if (rx_queue_len + len > RX_QUEUE) return;
    memcpy(rx_queue + rx_queue_len, data, len);
    rx_queue_len += len;
}

static void grid_set(int x, int y, uint8_t level) {
    if (x >= 0 && x < 16 && y >= 0 && y < 16) grid_leds[y][x] = level & 0xf;
}

static void grid_bits_row(int x, int y, uint8_t bits) {
    for (int i = 0; i < 8; i++) grid_set(x + i, y, bits & (1 << i) ? 15 : 0);
}

static void grid_bits_col(int x, int y, uint8_t bits) {
    for (int i = 0; i < 8; i++) grid_set(x, y + i, bits & (1 << i) ? 15 : 0);
}

// returns the length of the command at p, or 0 if incomplete
static size_t mext_command_len(const uint8_t* p, size_t n) {
    switch (p[0]) {
        case 0x00: case 0x01: case 0x05: case 0x0f: case 0x12: case 0x13: return 1;
        case 0x17: case 0x19: return 2;
        case 0x10: case 0x11: case 0x91: return 3;
        case 0x15: case 0x16: case 0x18: case 0x90: return 4;
        case 0x93: return 5;
        case 0x1b: case 0x1c: return 7;
        case 0x14: return 11;
        case 0x92: return 34;
        case 0x1a: return 35;
        default: return 1;  // unknown: skip a byte
    }
}

static void mext_command(const uint8_t* p) {
    switch (p[0]) {
        case 0x00: {  // query
            uint8_t r[6] = { 0x00, 0, 0, 0, 0, 0 };
            if (dev_type == DEV_GRID) {
                r[1] = 1;
                r[2] = grid_rows == 16 ? 4 : (grid_cols == 8 ? 1 : 2);
            }
            else {
                r[1] = 5;
                r[2] = arc_encs;
            }
            queue_rx(r, sizeof(r));
            break;
        }
        case 0x01: {  // id: 32 chars. A 'k' at index 1 marks a non-varibright kit
            uint8_t r[33] = { 0x01 };
            snprintf((char*)r + 1, 32, varibright ? "m4216124" : "mk216124");
            queue_rx(r, sizeof(r));
            break;
        }
        case 0x05: {  // size
            uint8_t r[3] = { 0x03, dev_type == DEV_GRID ? grid_cols : 0,
                             dev_type == DEV_GRID ? grid_rows : 0 };
            queue_rx(r, sizeof(r));
            break;
        }
        case 0x10: grid_set(p[1], p[2], 0); break;
        case 0x11: grid_set(p[1], p[2], 15); break;
        case 0x12: memset(grid_leds, 0, sizeof(grid_leds)); break;
        case 0x13: memset(grid_leds, 15, sizeof(grid_leds)); break;
        case 0x14:
            for (int r = 0; r < 8; r++) grid_bits_row(p[1], p[2] + r, p[3 + r]);
            break;
        case 0x15: grid_bits_row(p[1], p[2], p[3]); break;
        case 0x16: grid_bits_col(p[1], p[2], p[3]); break;
        case 0x18: grid_set(p[1], p[2], p[3]); break;
        case 0x19: memset(grid_leds, p[1] & 0xf, sizeof(grid_leds)); break;
        case 0x1a:  // level map: 8x8 quad, two levels per byte, high nibble first
            for (int i = 0; i < 64; i++)
                grid_set(p[1] + i % 8, p[2] + i / 8,
                         i % 2 ? p[3 + i / 2] & 0xf : p[3 + i / 2] >> 4);
            break;
        case 0x1b:
            for (int i = 0; i < 8; i++)
                grid_set(p[1] + i, p[2], i % 2 ? p[3 + i / 2] & 0xf : p[3 + i / 2] >> 4);
            break;
        case 0x1c:
            for (int i = 0; i < 8; i++)
                grid_set(p[1], p[2] + i, i % 2 ? p[3 + i / 2] & 0xf : p[3 + i / 2] >> 4);
            break;
        case 0x90:
            if (p[1] < 4) arc_leds[p[1]][p[2] & 63] = p[3] & 0xf;
            break;
        case 0x91:
            if (p[1] < 4) memset(arc_leds[p[1]], p[2] & 0xf, 64);
            break;
        case 0x92:
            if (p[1] < 4)
                for (int i = 0; i < 64; i++)
                    arc_leds[p[1]][i] = i % 2 ? p[2 + i / 2] & 0xf : p[2 + i / 2] >> 4;
            break;
        case 0x93:
            if (p[1] < 4)
                for (int i = p[2]; i != p[3]; i = (i + 1) & 63) arc_leds[p[1]][i & 63] = p[4];
            break;
    }
}

////////////////////////////////////////////////////////////////////////////////
// libavr32 ftdi interface (replaces usb/ftdi/ftdi.c)

static void utf16(const char* s, char* out, size_t size) {
    memset(out, 0, size);
    for (size_t i = 0; s[i] && 2 * i + 1 < size; i++) out[2 * i] = s[i];
}

u8 ftdi_setup(void) {
    static char man[64], prod[64], ser[64];
    utf16("monome", man, sizeof(man));
    utf16(dev_type == DEV_ARC ? "monome arc" : "monome", prod, sizeof(prod));
    // a serial not matching the 40h/series patterns selects mext
    utf16("m4216124", ser, sizeof(ser));
    return check_monome_device_desc(man, prod, ser);
}

void ftdi_write(u8* data, u32 bytes) {
    if (!connected) return;
    if (tx_pending_len + bytes > sizeof(tx_pending)) tx_pending_len = 0;
    memcpy(tx_pending + tx_pending_len, data, bytes);
    tx_pending_len += bytes;
    size_t pos = 0;
    while (pos < tx_pending_len) {
        size_t n = mext_command_len(tx_pending + pos, tx_pending_len - pos);
        if (pos + n > tx_pending_len) break;
        mext_command(tx_pending + pos);
        pos += n;
    }
    memmove(tx_pending, tx_pending + pos, tx_pending_len - pos);
    tx_pending_len -= pos;
}

// the transfer completes immediately; like the real completion callback, this
// hands received bytes to the monome parser
void ftdi_read(void) {
    rx_count = rx_queue_len < sizeof(rx_buffer) ? rx_queue_len : sizeof(rx_buffer);
    memcpy(rx_buffer, rx_queue, rx_count);
    memmove(rx_queue, rx_queue + rx_count, rx_queue_len - rx_count);
    rx_queue_len -= rx_count;
    if (rx_count) monome_read_serial();
}

u8* ftdi_rx_buf(void) {
    return rx_buffer;
}
volatile u8 ftdi_rx_bytes(void) {
    return rx_count;
}
volatile u8 ftdi_rx_busy(void) {
    return 0;
}
volatile u8 ftdi_tx_busy(void) {
    return 0;
}
u8 ftdi_connected(void) {
    return connected;
}

////////////////////////////////////////////////////////////////////////////////
// commands

static void connect(dev_type_t type) {
    if (connected) emu_interrupt_event(kEventFtdiDisconnect, 0);
    dev_type = type;
    connected = true;
    rx_queue_len = tx_pending_len = 0;
    memset(grid_leds, 0, sizeof(grid_leds));
    memset(arc_leds, 0, sizeof(arc_leds));
    emu_interrupt_event(kEventFtdiConnect, 0);
}

static void disconnect(void) {
    if (!connected) return;
    connected = false;
    dev_type = DEV_NONE;
    emu_interrupt_event(kEventFtdiDisconnect, 0);
}

static void out_levels(const uint8_t* levels, int n) {
    emu_out("\"");
    for (int i = 0; i < n; i++) emu_out("%x", levels[i]);
    emu_out("\"");
}

bool monome_dev_dispatch(const char* cmd, char* rest) {
    unsigned a = 0, b = 0, c = 0;
    int d = 0;
    if (!strcmp(cmd, "grid_connect")) {
        if (!emu_booted) return emu_reply_err("not booted"), true;
        int vari = 1;
        if (sscanf(rest, "%u %u %d", &a, &b, &vari) >= 2) {
            if (!((a == 16 || a == 8) && (b == 8 || b == 16)))
                return emu_reply_err("supported grids: 16 8, 16 16, 8 8"), true;
            grid_cols = a;
            grid_rows = b;
        }
        varibright = vari != 0;
        connect(DEV_GRID);
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "arc_connect")) {
        if (!emu_booted) return emu_reply_err("not booted"), true;
        arc_encs = (sscanf(rest, "%u", &a) == 1 && (a == 2 || a == 4)) ? a : 4;
        connect(DEV_ARC);
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "monome_disconnect")) {
        disconnect();
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "grid_key") && sscanf(rest, "%u %u %u", &a, &b, &c) == 3) {
        if (dev_type != DEV_GRID) return emu_reply_err("no grid connected"), true;
        if (a >= grid_cols || b >= grid_rows) return emu_reply_err("key out of range"), true;
        uint8_t m[3] = { c ? 0x21 : 0x20, a, b };
        queue_rx(m, 3);
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "arc_turn") && sscanf(rest, "%u %d", &a, &d) == 2) {
        if (dev_type != DEV_ARC) return emu_reply_err("no arc connected"), true;
        if (a >= arc_encs || d < -128 || d > 127) return emu_reply_err("bad encoder or delta"), true;
        uint8_t m[3] = { 0x50, a, (uint8_t)(int8_t)d };
        queue_rx(m, 3);
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "grid_leds")) {
        emu_out("{\"ok\":true,\"cols\":%u,\"rows\":%u,\"levels\":", grid_cols, grid_rows);
        uint8_t levels[256];
        for (int y = 0; y < grid_rows; y++)
            for (int x = 0; x < grid_cols; x++) levels[y * grid_cols + x] = grid_leds[y][x];
        out_levels(levels, grid_cols * grid_rows);
        emu_out("}\n");
    }
    else if (!strcmp(cmd, "arc_leds")) {
        emu_out("{\"ok\":true,\"encs\":%u,\"levels\":", arc_encs);
        out_levels(&arc_leds[0][0], arc_encs * 64);
        emu_out("}\n");
    }
    else
        return false;
    return true;
}

void monome_dev_state_json(void) {
    emu_out(",\"monome\":\"%s\"",
            !connected ? "none" : dev_type == DEV_GRID ? "grid" : "arc");
}
