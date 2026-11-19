// i2c bus between emulators in a rack, via the daemon, over fd 3.
//
// Line protocol. Requests from this emulator, each answered by one line:
//   tick              before each tick it drives; daemon advances the rack -> "ok"
//   tx ADDR HEX       leader write                      -> "handled 0|1"
//   rx ADDR LEN       leader read                       -> "handled 0|1 HEX"
// Notification (no answer):
//   addr ADDR         follower address changed (-1 = none)
// While waiting for an answer, the daemon may send requests to serve:
//   write ADDR HEX    a leader wrote to us              -> "handled 0|1"
//   read ADDR LEN     a leader reads from us            -> "handled 0|1 HEX"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "emu.h"

#define BUS_FD 3
#define LINE_MAX 512

static bool available = false;
static bool active = false;
// serving a request from another emulator: don't start nested transfers
static bool serving = false;
static char rbuf[4096];
static size_t rlen = 0;

void emu_bus_init(void) {
    available = fcntl(BUS_FD, F_GETFD) != -1;
}

// the daemon turns the bus on when the emulator joins a rack
bool emu_bus_set_active(bool on) {
    if (on && !available) return false;
    active = on;
    if (active) emu_bus_follower_addr_changed();
    return true;
}

bool emu_bus_active(void) {
    return active;
}

static void bus_write(const char* line) {
    size_t n = strlen(line);
    while (n > 0) {
        ssize_t w = write(BUS_FD, line, n);
        if (w <= 0) {
            active = false;
            return;
        }
        line += w;
        n -= w;
    }
}

static bool bus_read_line(char* out, size_t size) {
    for (;;) {
        char* nl = memchr(rbuf, '\n', rlen);
        if (nl) {
            size_t n = nl - rbuf;
            if (n >= size) n = size - 1;
            memcpy(out, rbuf, n);
            out[n] = 0;
            rlen -= (nl - rbuf) + 1;
            memmove(rbuf, nl + 1, rlen);
            return true;
        }
        if (rlen == sizeof(rbuf)) rlen = 0;
        ssize_t r = read(BUS_FD, rbuf + rlen, sizeof(rbuf) - rlen);
        if (r <= 0) {
            active = false;
            return false;
        }
        rlen += r;
    }
}

static void hex_encode(const uint8_t* data, size_t len, char* out) {
    for (size_t i = 0; i < len; i++) sprintf(out + 2 * i, "%02x", data[i]);
    out[2 * len] = 0;
}

static void serve(char* line) {
    char out[LINE_MAX];
    unsigned addr, len;
    char hex[2 * 64 + 2] = "";
    uint8_t data[64];
    serving = true;
    if (!strncmp(line, "write ", 6) && sscanf(line + 6, "%u %129s", &addr, hex) >= 1) {
        int n = emu_hex_decode(hex, data, sizeof(data));
        bool handled = n >= 0 && emu_ii_follower_write(addr, data, n);
        snprintf(out, sizeof(out), "handled %d\n", handled);
    }
    else if (!strncmp(line, "read ", 5) && sscanf(line + 5, "%u %u", &addr, &len) == 2 &&
             len <= sizeof(data)) {
        bool handled = emu_ii_follower_read(addr, data, len);
        hex_encode(data, len, hex);
        snprintf(out, sizeof(out), "handled %d %s\n", handled, hex);
    }
    else
        snprintf(out, sizeof(out), "error\n");
    serving = false;
    bus_write(out);
}

// sends a request and waits for its answer, serving requests meanwhile
static bool request(const char* req, char* answer, size_t size) {
    if (!active || serving) return false;
    bus_write(req);
    char line[LINE_MAX];
    while (bus_read_line(line, sizeof(line))) {
        if (!strncmp(line, "write ", 6) || !strncmp(line, "read ", 5)) {
            serve(line);
            continue;
        }
        snprintf(answer, size, "%s", line);
        return true;
    }
    return false;
}

void emu_bus_tick(void) {
    char answer[LINE_MAX];
    request("tick\n", answer, sizeof(answer));
}

bool emu_bus_tx(uint8_t addr, const uint8_t* data, uint8_t len) {
    char req[LINE_MAX], hex[2 * 64 + 2], answer[LINE_MAX];
    if (len > 64) len = 64;
    hex_encode(data, len, hex);
    snprintf(req, sizeof(req), "tx %u %s\n", addr, hex);
    int handled = 0;
    if (!request(req, answer, sizeof(answer))) return false;
    sscanf(answer, "handled %d", &handled);
    return handled;
}

bool emu_bus_rx(uint8_t addr, uint8_t* data, uint8_t len) {
    char req[LINE_MAX], hex[2 * 64 + 2] = "", answer[LINE_MAX];
    snprintf(req, sizeof(req), "rx %u %u\n", addr, len);
    int handled = 0;
    if (!request(req, answer, sizeof(answer))) return false;
    if (sscanf(answer, "handled %d %129s", &handled, hex) < 1 || !handled) return false;
    memset(data, 0, len);
    emu_hex_decode(hex, data, len);
    return true;
}

void emu_bus_follower_addr_changed(void) {
    if (!active) return;
    char line[64];
    snprintf(line, sizeof(line), "addr %d\n", emu_ii_follower_addr);
    bus_write(line);
}
