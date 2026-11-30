/* i2c bus between emulators in a rack, via the harness daemon, over fd 3.
 * Same line protocol as the native harness's emu/core/bus.c:
 *   tick              before each ms this emulator drives → "ok"
 *   tx ADDR HEX       leader write                        → "handled 0|1"
 *   rx ADDR LEN       leader read                         → "handled 0|1 HEX"
 *   addr ADDR         (notification) follower address changed, -1 = none
 * While waiting for an answer the daemon may ask us to serve:
 *   write ADDR HEX    a leader wrote to us                → "handled 0|1"
 *   read ADDR LEN     a leader reads from us              → "handled 0|1 HEX"
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "emu.h"

#define BUS_FD 3
#define LINE_MAX 512

static bool available, active;
/* inside a request from the firmware's own transaction: the CPU can't be
 * re-entered, so follower requests arriving then are refused */
static bool in_request;
static char rbuf[4096];
static size_t rlen;
static int last_addr = -2;

void rackbus_init(void)
{
    available = fcntl(BUS_FD, F_GETFD) != -1;
}

bool rackbus_active(void) { return active; }

static void rb_write(const char *line)
{
    size_t n = strlen(line);
    while (n > 0) {
        ssize_t w = write(BUS_FD, line, n);
        if (w <= 0) {
            active = false;
            return;
        }
        line += w;
        n -= (size_t)w;
    }
}

static bool bus_read_line(char *out, size_t size)
{
    for (;;) {
        char *nl = memchr(rbuf, '\n', rlen);
        if (nl) {
            size_t n = (size_t)(nl - rbuf);
            if (n >= size)
                n = size - 1;
            memcpy(out, rbuf, n);
            out[n] = 0;
            rlen -= (size_t)(nl - rbuf) + 1;
            memmove(rbuf, nl + 1, rlen);
            return true;
        }
        if (rlen == sizeof rbuf)
            rlen = 0;
        ssize_t r = read(BUS_FD, rbuf + rlen, sizeof rbuf - rlen);
        if (r <= 0) {
            active = false;
            return false;
        }
        rlen += (size_t)r;
    }
}

static void hex_encode(const uint8_t *data, size_t len, char *out)
{
    for (size_t i = 0; i < len; i++)
        sprintf(out + 2 * i, "%02x", data[i]);
    out[2 * len] = 0;
}

/* the follower side of this emulator, driven through its TWI model */
static void serve(struct emu *e, char *line)
{
    char out[LINE_MAX], hex[2 * 64 + 2] = "";
    unsigned addr, len;
    uint8_t data[64];
    if (in_request) {
        /* the firmware is mid-transaction; we can't run it from here */
        rb_write("handled 0\n");
        return;
    }
    if (!strncmp(line, "write ", 6) && sscanf(line + 6, "%u %129s", &addr, hex) >= 1) {
        int n = emu_hex_decode(hex, data, sizeof data);
        bool handled = n > 0 && emu_follower_write(e, (uint8_t)addr, data, n);
        snprintf(out, sizeof out, "handled %d\n", handled);
    } else if (!strncmp(line, "read ", 5) && sscanf(line + 5, "%u %u", &addr, &len) == 2 && len <= sizeof data) {
        bool handled = emu_follower_read(e, (uint8_t)addr, data, (int)len);
        hex_encode(data, len, hex);
        snprintf(out, sizeof out, "handled %d %s\n", handled, hex);
    } else {
        snprintf(out, sizeof out, "error\n");
    }
    rb_write(out);
}

static bool request(struct emu *e, const char *req, char *answer, size_t size)
{
    if (!active)
        return false;
    rb_write(req);
    char line[LINE_MAX];
    while (bus_read_line(line, sizeof line)) {
        if (!strncmp(line, "write ", 6) || !strncmp(line, "read ", 5)) {
            serve(e, line);
            continue;
        }
        snprintf(answer, size, "%s", line);
        return true;
    }
    return false;
}

void rackbus_tick(struct emu *e)
{
    char answer[LINE_MAX];
    if (active)
        request(e, "tick\n", answer, sizeof answer);
}

bool rackbus_tx(struct emu *e, uint8_t addr, const uint8_t *data, int len)
{
    char req[LINE_MAX], hex[2 * 64 + 2], answer[LINE_MAX];
    if (!active)
        return false;
    if (len > 64)
        len = 64;
    hex_encode(data, (size_t)len, hex);
    snprintf(req, sizeof req, "tx %u %s\n", addr, hex);
    int handled = 0;
    in_request = true;
    bool ok = request(e, req, answer, sizeof answer);
    in_request = false;
    if (!ok)
        return false;
    sscanf(answer, "handled %d", &handled);
    return handled;
}

int rackbus_rx(struct emu *e, uint8_t addr, uint8_t *data, int len)
{
    char req[LINE_MAX], hex[2 * 64 + 2] = "", answer[LINE_MAX];
    if (!active)
        return -1;
    snprintf(req, sizeof req, "rx %u %u\n", addr, len);
    int handled = 0;
    in_request = true;
    bool ok = request(e, req, answer, sizeof answer);
    in_request = false;
    if (!ok || sscanf(answer, "handled %d %129s", &handled, hex) < 1 || !handled)
        return -1;
    memset(data, 0, (size_t)len);
    return emu_hex_decode(hex, data, (size_t)len) < 0 ? -1 : len;
}

/* tells the daemon our follower address when it changes */
void rackbus_poll_addr(struct emu *e)
{
    if (!active)
        return;
    int addr = soc_twi_slave_addr(e->soc);
    if (addr == last_addr)
        return;
    last_addr = addr;
    char line[64];
    snprintf(line, sizeof line, "addr %d\n", addr);
    rb_write(line);
}

bool rackbus_set_active(struct emu *e, bool on)
{
    if (on && !available)
        return false;
    active = on;
    if (active) {
        last_addr = -2;
        rackbus_poll_addr(e);
    }
    return true;
}
