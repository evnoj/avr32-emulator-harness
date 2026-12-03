/* A virtual monome grid or arc behind the firmware's FTDI serial interface.
 * Three libavr32 functions are hooked: ftdi_get_strings (device descriptor
 * strings), ftdi_write (mext commands → LEDs) and ftdi_read (queued key and
 * encoder bytes → the firmware's rx buffer, then monome_read_serial). The
 * firmware's own monome.c does detection, parsing and LED updates.
 * Ported from the native harness's monome_dev.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "emu.h"

typedef enum { DEV_NONE, DEV_GRID, DEV_ARC } dev_type_t;

struct monome_dev {
    struct emu *e;
    dev_type_t type;
    bool connected;
    uint8_t grid_cols, grid_rows, arc_encs;
    bool varibright;
    uint8_t grid_leds[16][16];
    uint8_t arc_leds[4][64];
    /* device → module bytes, delivered on ftdi_read */
    uint8_t rx_queue[4096];
    size_t rx_queue_len;
    /* module → device bytes, parsed as mext commands */
    uint8_t tx_pending[512];
    size_t tx_pending_len;
    bool handshake_done;   /* firmware consumed the query replies and drew LEDs */
    bool disconnect_seen;  /* firmware ran its FtdiDisconnect handler */
    /* firmware symbols */
    uint32_t sym_rxbuf, sym_rxbytes, sym_rxbusy, sym_read_serial, sym_ftdi_change;
    uint32_t strings;    /* scratch RAM holding the three UTF-16 descriptor strings */
};

static void queue_rx(struct monome_dev *d, const uint8_t *data, size_t len)
{
    if (d->rx_queue_len + len > sizeof d->rx_queue)
        return;
    memcpy(d->rx_queue + d->rx_queue_len, data, len);
    d->rx_queue_len += len;
}

static void grid_set(struct monome_dev *d, int x, int y, uint8_t level)
{
    if (x >= 0 && x < 16 && y >= 0 && y < 16)
        d->grid_leds[y][x] = level & 0xf;
}

static void grid_bits_row(struct monome_dev *d, int x, int y, uint8_t bits)
{
    for (int i = 0; i < 8; i++)
        grid_set(d, x + i, y, bits & (1 << i) ? 15 : 0);
}

static void grid_bits_col(struct monome_dev *d, int x, int y, uint8_t bits)
{
    for (int i = 0; i < 8; i++)
        grid_set(d, x, y + i, bits & (1 << i) ? 15 : 0);
}

/* length of the command at p, or 0 if incomplete */
static size_t mext_command_len(const uint8_t *p, size_t n)
{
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
    default: return 1;
    }
}

static int monome_debug(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("EMU_MONOME_DEBUG") != NULL;
    return on;
}

static void mext_command(struct monome_dev *d, const uint8_t *p)
{
    if (monome_debug())
        fprintf(stderr, "mext cmd %02x at t=%llu (rx queued %zu)\n", p[0], (unsigned long long)emu_time_ms(d->e), d->rx_queue_len);
    if (p[0] >= 0x10 && d->rx_queue_len == 0)
        d->handshake_done = true;
    switch (p[0]) {
    case 0x00: {   /* query */
        uint8_t r[6] = { 0x00, 0, 0, 0, 0, 0 };
        if (d->type == DEV_GRID) {
            r[1] = 1;
            r[2] = d->grid_rows == 16 ? 4 : (d->grid_cols == 8 ? 1 : 2);
        } else {
            r[1] = 5;
            r[2] = d->arc_encs;
        }
        queue_rx(d, r, sizeof r);
        break;
    }
    case 0x01: {   /* id: 32 chars; a 'k' at index 1 marks a non-varibright kit */
        uint8_t r[33] = { 0x01 };
        snprintf((char *)r + 1, 32, d->varibright ? "m4216124" : "mk216124");
        queue_rx(d, r, sizeof r);
        break;
    }
    case 0x05: {   /* size */
        uint8_t r[3] = { 0x03, d->type == DEV_GRID ? d->grid_cols : 0, d->type == DEV_GRID ? d->grid_rows : 0 };
        queue_rx(d, r, sizeof r);
        break;
    }
    case 0x10: grid_set(d, p[1], p[2], 0); break;
    case 0x11: grid_set(d, p[1], p[2], 15); break;
    case 0x12: memset(d->grid_leds, 0, sizeof d->grid_leds); break;
    case 0x13: memset(d->grid_leds, 15, sizeof d->grid_leds); break;
    case 0x14:
        for (int r = 0; r < 8; r++)
            grid_bits_row(d, p[1], p[2] + r, p[3 + r]);
        break;
    case 0x15: grid_bits_row(d, p[1], p[2], p[3]); break;
    case 0x16: grid_bits_col(d, p[1], p[2], p[3]); break;
    case 0x18: grid_set(d, p[1], p[2], p[3]); break;
    case 0x19: memset(d->grid_leds, p[1] & 0xf, sizeof d->grid_leds); break;
    case 0x1a:   /* level map: 8x8 quad, two levels per byte, high nibble first */
        for (int i = 0; i < 64; i++)
            grid_set(d, p[1] + i % 8, p[2] + i / 8, i % 2 ? p[3 + i / 2] & 0xf : p[3 + i / 2] >> 4);
        break;
    case 0x1b:
        for (int i = 0; i < 8; i++)
            grid_set(d, p[1] + i, p[2], i % 2 ? p[3 + i / 2] & 0xf : p[3 + i / 2] >> 4);
        break;
    case 0x1c:
        for (int i = 0; i < 8; i++)
            grid_set(d, p[1], p[2] + i, i % 2 ? p[3 + i / 2] & 0xf : p[3 + i / 2] >> 4);
        break;
    case 0x90:
        if (p[1] < 4) d->arc_leds[p[1]][p[2] & 63] = p[3] & 0xf;
        break;
    case 0x91:
        if (p[1] < 4) memset(d->arc_leds[p[1]], p[2] & 0xf, 64);
        break;
    case 0x92:
        if (p[1] < 4)
            for (int i = 0; i < 64; i++)
                d->arc_leds[p[1]][i] = i % 2 ? p[2 + i / 2] & 0xf : p[2 + i / 2] >> 4;
        break;
    case 0x93:
        if (p[1] < 4)
            for (int i = p[2]; i != p[3]; i = (i + 1) & 63)
                d->arc_leds[p[1]][i & 63] = p[4];
        break;
    }
}

/* ---- hooked firmware functions ---------------------------------------------- */

static void guest_write(struct emu *e, uint32_t addr, const void *src, size_t len)
{
    uint8_t *p = bus_ptr(e->soc->bus, addr, (uint32_t)len);
    if (p)
        memcpy(p, src, len);
}

static void guest_write32(struct emu *e, uint32_t addr, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    guest_write(e, addr, b, 4);
}

static uint32_t guest_read32(struct emu *e, uint32_t addr)
{
    uint8_t *p = bus_ptr(e->soc->bus, addr, 4);
    return p ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3] : 0;
}

static void utf16(const char *s, uint8_t *out, size_t size)
{
    memset(out, 0, size);
    for (size_t i = 0; s[i] && 2 * i + 1 < size; i++)
        out[2 * i] = (uint8_t)s[i];
}

/* u8 ftdi_get_strings(char **man, char **prod, char **ser) */
static int hook_get_strings(struct cpu *c, void *ctx)
{
    struct monome_dev *d = ctx;
    uint8_t buf[64];
    utf16("monome", buf, sizeof buf);
    guest_write(d->e, d->strings, buf, sizeof buf);
    utf16(d->type == DEV_ARC ? "monome arc" : "monome", buf, sizeof buf);
    guest_write(d->e, d->strings + 64, buf, sizeof buf);
    /* a serial not matching the 40h/series patterns selects mext */
    utf16("m4216124", buf, sizeof buf);
    guest_write(d->e, d->strings + 128, buf, sizeof buf);
    guest_write32(d->e, c->r[12], d->strings);
    guest_write32(d->e, c->r[11], d->strings + 64);
    guest_write32(d->e, c->r[10], d->strings + 128);
    cpu_hook_return(c, 1);
    return HOOK_HANDLED;
}

/* void ftdi_write(u8 *data, u32 bytes) */
static int hook_write(struct cpu *c, void *ctx)
{
    struct monome_dev *d = ctx;
    uint32_t addr = c->r[12], bytes = c->r[11];
    if (d->connected && bytes <= sizeof d->tx_pending) {
        uint8_t *p = bus_ptr(d->e->soc->bus, addr, bytes);
        if (p) {
            if (d->tx_pending_len + bytes > sizeof d->tx_pending)
                d->tx_pending_len = 0;
            memcpy(d->tx_pending + d->tx_pending_len, p, bytes);
            d->tx_pending_len += bytes;
            size_t pos = 0;
            while (pos < d->tx_pending_len) {
                size_t n = mext_command_len(d->tx_pending + pos, d->tx_pending_len - pos);
                if (pos + n > d->tx_pending_len)
                    break;
                mext_command(d, d->tx_pending + pos);
                pos += n;
            }
            memmove(d->tx_pending, d->tx_pending + pos, d->tx_pending_len - pos);
            d->tx_pending_len -= pos;
        }
    }
    cpu_hook_return(c, 0);
    return HOOK_HANDLED;
}

/* void ftdi_read(void): the transfer completes at once; received bytes land in
 * ftdi.c's rxBuf (after the 2 FTDI status bytes) and monome_read_serial runs,
 * as the real completion callback would. */
static int hook_read(struct cpu *c, void *ctx)
{
    struct monome_dev *d = ctx;
    size_t n = d->rx_queue_len < 62 ? d->rx_queue_len : 62;
    if (monome_debug() && n)
        fprintf(stderr, "ftdi_read delivers %zu bytes at t=%llu\n", n, (unsigned long long)emu_time_ms(d->e));
    guest_write(d->e, d->sym_rxbuf + 2, d->rx_queue, n);
    memmove(d->rx_queue, d->rx_queue + n, d->rx_queue_len - n);
    d->rx_queue_len -= n;
    guest_write32(d->e, d->sym_rxbytes, (uint32_t)n);
    uint8_t zero = 0;
    guest_write(d->e, d->sym_rxbusy, &zero, 1);
    if (n) {
        uint32_t target = guest_read32(d->e, d->sym_read_serial);
        c->r[15] = target;     /* tail call: it returns to ftdi_read's caller */
        c->pc_written = true;
    } else {
        cpu_hook_return(c, 0);
    }
    return HOOK_HANDLED;
}

/* ---- commands ----------------------------------------------------------------- */

static int hook_ftdi_disconnect(struct cpu *c, void *ctx)
{
    ((struct monome_dev *)ctx)->disconnect_seen = true;
    return HOOK_CONTINUE;
}

/* The harness contract is that the device is usable when connect returns, as
 * the native emulator (which runs the firmware's main loop inside the command)
 * provides. Here the firmware does the USB-level work itself: post the connect
 * event, then run until it has queried the device and drawn its LEDs. The
 * virtual time this takes (tens of ms) is real on hardware too. */
static void connect(struct monome_dev *d, dev_type_t type)
{
    if (d->connected)
        emu_call(d->e, d->sym_ftdi_change, 0, 0, 0);
    d->type = type;
    d->connected = true;
    d->handshake_done = false;
    d->rx_queue_len = d->tx_pending_len = 0;
    memset(d->grid_leds, 0, sizeof d->grid_leds);
    memset(d->arc_leds, 0, sizeof d->arc_leds);
    emu_call(d->e, d->sym_ftdi_change, 0, 1, 0);
    if (d->e->booted)
        emu_run_until_idle(d->e, 500);
}

static void disconnect(struct monome_dev *d)
{
    if (!d->connected)
        return;
    d->connected = false;
    d->type = DEV_NONE;
    d->disconnect_seen = false;
    emu_call(d->e, d->sym_ftdi_change, 0, 0, 0);
    if (d->e->booted)
        emu_run_until_idle(d->e, 200);
}

static void out_levels(const uint8_t *levels, int n)
{
    emu_out("\"");
    for (int i = 0; i < n; i++)
        emu_out("%x", levels[i]);
    emu_out("\"");
}

void monome_dev_init(struct emu *e)
{
    struct monome_dev *d = calloc(1, sizeof *d);
    d->e = e;
    d->grid_cols = 16;
    d->grid_rows = 8;
    d->arc_encs = 4;
    d->varibright = true;
    e->monome = d;
    const struct elf_info *elf = &e->elf;
    uint32_t get_strings = elf_lookup(elf, "ftdi_get_strings"), write = elf_lookup(elf, "ftdi_write"),
             read = elf_lookup(elf, "ftdi_read");
    d->sym_rxbuf = elf_lookup_in(elf, "ftdi.c", "rxBuf");
    d->sym_rxbytes = elf_lookup_in(elf, "ftdi.c", "rxBytes");
    d->sym_rxbusy = elf_lookup_in(elf, "ftdi.c", "rxBusy");
    d->sym_read_serial = elf_lookup(elf, "monome_read_serial");
    d->sym_ftdi_change = elf_lookup(elf, "ftdi_change");
    if (!get_strings || !write || !read || !d->sym_rxbuf || !d->sym_rxbytes || !d->sym_rxbusy || !d->sym_read_serial ||
        !d->sym_ftdi_change) {
        fprintf(stderr, "monome_dev: firmware lacks FTDI symbols; grid/arc disabled\n");
        return;
    }
    d->strings = emu_scratch_alloc(e, 192);
    cpu_add_hook(e->soc->cpu, get_strings, hook_get_strings, d);
    cpu_add_hook(e->soc->cpu, write, hook_write, d);
    cpu_add_hook(e->soc->cpu, read, hook_read, d);
    uint32_t disc = elf_lookup(elf, "handler_FtdiDisconnect");
    if (disc)
        cpu_add_hook(e->soc->cpu, disc, hook_ftdi_disconnect, d);
    else
        d->disconnect_seen = true;
}

bool monome_dev_dispatch(struct emu *e, const char *cmd, char *rest)
{
    struct monome_dev *d = e->monome;
    unsigned a = 0, b = 0, c = 0;
    int delta = 0;
    if (!strcmp(cmd, "grid_connect")) {
        if (!e->booted)
            return emu_reply_err("not booted"), true;
        int vari = 1;
        if (sscanf(rest, "%u %u %d", &a, &b, &vari) >= 2) {
            if (!((a == 16 || a == 8) && (b == 8 || b == 16)))
                return emu_reply_err("supported grids: 16 8, 16 16, 8 8"), true;
            d->grid_cols = (uint8_t)a;
            d->grid_rows = (uint8_t)b;
        }
        d->varibright = vari != 0;
        connect(d, DEV_GRID);
        emu_reply_ok();
    } else if (!strcmp(cmd, "arc_connect")) {
        if (!e->booted)
            return emu_reply_err("not booted"), true;
        d->arc_encs = (sscanf(rest, "%u", &a) == 1 && (a == 2 || a == 4)) ? (uint8_t)a : 4;
        connect(d, DEV_ARC);
        emu_reply_ok();
    } else if (!strcmp(cmd, "monome_disconnect")) {
        disconnect(d);
        emu_reply_ok();
    } else if (!strcmp(cmd, "grid_key") && sscanf(rest, "%u %u %u", &a, &b, &c) == 3) {
        if (d->type != DEV_GRID)
            return emu_reply_err("no grid connected"), true;
        if (a >= d->grid_cols || b >= d->grid_rows)
            return emu_reply_err("key out of range"), true;
        uint8_t m[3] = { c ? 0x21 : 0x20, (uint8_t)a, (uint8_t)b };
        queue_rx(d, m, 3);
        emu_reply_ok();
    } else if (!strcmp(cmd, "arc_turn") && sscanf(rest, "%u %d", &a, &delta) == 2) {
        if (d->type != DEV_ARC)
            return emu_reply_err("no arc connected"), true;
        if (a >= d->arc_encs || delta < -128 || delta > 127)
            return emu_reply_err("bad encoder or delta"), true;
        uint8_t m[3] = { 0x50, (uint8_t)a, (uint8_t)(int8_t)delta };
        queue_rx(d, m, 3);
        emu_reply_ok();
    } else if (!strcmp(cmd, "grid_leds")) {
        emu_out("{\"ok\":true,\"cols\":%u,\"rows\":%u,\"levels\":", d->grid_cols, d->grid_rows);
        uint8_t levels[256];
        for (int y = 0; y < d->grid_rows; y++)
            for (int x = 0; x < d->grid_cols; x++)
                levels[y * d->grid_cols + x] = d->grid_leds[y][x];
        out_levels(levels, d->grid_cols * d->grid_rows);
        emu_out("}\n");
    } else if (!strcmp(cmd, "arc_leds")) {
        emu_out("{\"ok\":true,\"encs\":%u,\"levels\":", d->arc_encs);
        out_levels(&d->arc_leds[0][0], d->arc_encs * 64);
        emu_out("}\n");
    } else {
        return false;
    }
    return true;
}

void monome_dev_state_json(struct emu *e)
{
    struct monome_dev *d = e->monome;
    emu_out(",\"monome\":\"%s\"", !d->connected ? "none" : d->type == DEV_GRID ? "grid" : "arc");
}
