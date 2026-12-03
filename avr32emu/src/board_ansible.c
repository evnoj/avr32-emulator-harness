/* ansible: 4 CV (two daisy-chained 2-channel SPI DACs), 4 TR outputs on
 * B02-B05, 2 trigger inputs, 2 keys, a front/mode button on the NMI pin. */
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "emu.h"

#define PIN_LED0 32    /* B00, B01: mode LEDs */
#define PIN_LED1 33
#define PIN_KEY2 38    /* B06, active low */
#define PIN_KEY1 39    /* B07, active low */
#define PIN_IN1 40     /* B08 */
#define PIN_IN2 41     /* B09 */
#define PIN_NORMAL 42  /* B10: low when a cable is patched into IN1 */
#define PIN_FRONT 13   /* PA13 (NMI): front button, active low */

static const uint8_t tr_pins[] = { 34, 35, 36, 37 };

static struct dac_chain dac;

static void spi_cs_change(struct soc *s, int cs, bool selected)
{
    if (cs == 0 && selected)
        dac_chain_select(&dac);
}

static uint32_t spi_xfer(struct soc *s, int cs, uint32_t mosi, int bits)
{
    if (cs == 0)
        dac_chain_byte(&dac, s->board_ctx, (uint8_t)mosi);
    return 0;
}

static void gpio_out(struct soc *s, int pin, bool level)
{
    struct emu *e = s->board_ctx;
    for (int i = 0; i < 4; i++)
        if (tr_pins[i] == pin)
            emu_log(e, LOG_TR, (uint8_t)i, level, NULL, 0);
}

static void usart_tx(struct soc *s, int usart, uint8_t byte)
{
    /* debug prints go to stderr so stdout stays a clean JSON stream */
    fputc(byte, stderr);
}

static const struct board_ops ops = {
    .spi_xfer = spi_xfer,
    .spi_cs_change = spi_cs_change,
    .gpio_out = gpio_out,
    .usart_tx = usart_tx,
};

static void init(struct emu *e)
{
    /* inputs idle high; IN1 unpatched */
    soc_gpio_set_input(e->soc, PIN_KEY1, true);
    soc_gpio_set_input(e->soc, PIN_KEY2, true);
    soc_gpio_set_input(e->soc, PIN_NORMAL, true);
    soc_gpio_set_input(e->soc, PIN_FRONT, true);
    soc_gpio_set_input(e->soc, PIN_IN1, false);
    soc_gpio_set_input(e->soc, PIN_IN2, false);
}

static bool nvram(struct emu *e, uint32_t *addr, uint32_t *size)
{
    for (int i = 0; i < e->elf.nsyms; i++)
        if (!strcmp(e->elf.syms[i].name, "f")) {
            *addr = e->elf.syms[i].addr;
            *size = e->elf.syms[i].size;
            return true;
        }
    return false;
}

/* ---- presets: the firmware's JSON serdes with host-side streams ------------
 * preset_dump runs json_write over the flash struct `f`; preset_load runs
 * json_read with a copy callback that writes straight into flash, as the USB
 * disk mode's flashc_memcpy does. */

static struct {
    uint8_t *buf;
    size_t len, cap, pos;
} pio;

static void pio_append(const uint8_t *p, size_t n)
{
    if (pio.len + n > pio.cap) {
        pio.cap = (pio.len + n) * 2 + 256;
        pio.buf = realloc(pio.buf, pio.cap);
    }
    memcpy(pio.buf + pio.len, p, n);
    pio.len += n;
}

/* void puts(const char *src, size_t len) */
static int host_json_puts(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    const uint8_t *p = bus_ptr(e->soc->bus, c->r[12], c->r[11]);
    if (p)
        pio_append(p, c->r[11]);
    cpu_hook_return(c, 0);
    return HOOK_HANDLED;
}

/* size_t gets(char *dst, size_t len) */
static int host_json_gets(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    size_t n = pio.len - pio.pos;
    if (n > c->r[11])
        n = c->r[11];
    emu_write_guest(e, c->r[12], pio.buf + pio.pos, n);
    pio.pos += n;
    cpu_hook_return(c, (uint32_t)n);
    return HOOK_HANDLED;
}

/* void copy(char *dst, const char *src, size_t len): dst is inside `f` in flash */
static int host_json_copy(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    uint8_t *dst = bus_ptr(e->soc->bus, c->r[12], c->r[10]);
    const uint8_t *src = bus_ptr(e->soc->bus, c->r[11], c->r[10]);
    if (dst && src) {
        memmove(dst, src, c->r[10]);
        e->soc->bus->flash_gen++;
    }
    cpu_hook_return(c, 0);
    return HOOK_HANDLED;
}

static struct {
    bool ready;
    uint32_t puts, gets, copy, textbuf, tokbuf, textbuf_len, tokbuf_len;
    uint32_t sym_json_read, sym_json_write, sym_docdef, sym_f, sym_unfresh;
} pr;

static bool preset_setup(struct emu *e, char *err, size_t errlen)
{
    if (pr.ready)
        return true;
    uint32_t f_size;
    pr.sym_json_read = elf_lookup(&e->elf, "json_read");
    pr.sym_json_write = elf_lookup(&e->elf, "json_write");
    pr.sym_docdef = elf_lookup(&e->elf, "ansible_preset_docdef");
    pr.sym_unfresh = elf_lookup(&e->elf, "flash_unfresh");
    if (!pr.sym_json_read || !pr.sym_json_write || !pr.sym_docdef || !nvram(e, &pr.sym_f, &f_size)) {
        snprintf(err, errlen, "firmware lacks json_read/json_write/ansible_preset_docdef/f");
        return false;
    }
    /* the USB disk reader's own buffers (ANSIBLE_USBDISK_TXTBUF_LEN 64, TOKBUF_LEN 12) */
    pr.textbuf = elf_lookup_in(&e->elf, "ansible_usb_disk.c", "ansible_usb_disk_textbuf");
    pr.tokbuf = elf_lookup_in(&e->elf, "ansible_usb_disk.c", "ansible_usb_disk_tokbuf");
    pr.textbuf_len = 64;
    pr.tokbuf_len = 12;
    if (!pr.textbuf || !pr.tokbuf) {
        pr.textbuf = emu_scratch_alloc(e, 64);
        pr.tokbuf = emu_scratch_alloc(e, 12 * 32);
    }
    pr.puts = emu_host_fn(e, host_json_puts, e);
    pr.gets = emu_host_fn(e, host_json_gets, e);
    pr.copy = emu_host_fn(e, host_json_copy, e);
    pr.ready = true;
    return true;
}

static void cmd_preset_dump(struct emu *e)
{
    char err[128];
    if (!e->booted)
        return emu_reply_err("not booted");
    if (!preset_setup(e, err, sizeof err))
        return emu_reply_err("%s", err);
    pio.len = pio.pos = 0;
    uint64_t saved = emu_call_budget;
    emu_call_budget = 4000000000ull;
    uint32_t r = emu_call(e, pr.sym_json_write, pr.puts, pr.sym_f, pr.sym_docdef);
    emu_call_budget = saved;
    if (r != 0)
        return emu_reply_err("json_write failed (%u)", r);
    emu_out("{\"ok\":true,\"json\":");
    emu_out_hex(pio.buf, pio.len);
    emu_out("}\n");
}

/* loads preset JSON into flash as the USB disk mode does; save nvram and boot a
 * fresh emulator from it afterwards, as RAM state was already loaded at boot */
static void cmd_preset_load(struct emu *e, const char *hex)
{
    char err[128];
    if (!e->booted)
        return emu_reply_err("boot first, to initialize flash");
    if (!preset_setup(e, err, sizeof err))
        return emu_reply_err("%s", err);
    size_t cap = strlen(hex) / 2 + 1;
    uint8_t *data = malloc(cap);
    int n = emu_hex_decode(hex, data, cap);
    if (n < 0) {
        free(data);
        return emu_reply_err("bad hex");
    }
    pio.len = pio.pos = 0;
    pio_append(data, (size_t)n);
    free(data);
    uint32_t args[8] = { pr.gets, pr.copy, pr.sym_f, pr.sym_docdef, pr.textbuf, pr.textbuf_len, pr.tokbuf, pr.tokbuf_len };
    uint64_t saved = emu_call_budget;
    emu_call_budget = 4000000000ull;
    uint32_t r = emu_call_n(e, pr.sym_json_read, 8, args);
    if (r == 0 && pr.sym_unfresh)
        emu_call(e, pr.sym_unfresh, 0, 0, 0);
    emu_call_budget = saved;
    if (r != 0)
        return emu_reply_err("json_read failed (%u)", r);
    emu_reply_ok();
}

static bool dispatch(struct emu *e, const char *cmd, char *rest)
{
    int a = 0, b = 0;
    char name[32];
    if (!strcmp(cmd, "tr_in") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a < 1 || a > 2)
            return emu_reply_err("ansible inputs: 1-2"), true;
        soc_gpio_set_input(e->soc, a == 1 ? PIN_IN1 : PIN_IN2, b != 0);
        emu_reply_ok();
    } else if (!strcmp(cmd, "button") && sscanf(rest, "%31s %d", name, &a) == 2) {
        int pin;
        if (!strcmp(name, "key1")) pin = PIN_KEY1;
        else if (!strcmp(name, "key2")) pin = PIN_KEY2;
        else if (!strcmp(name, "front") || !strcmp(name, "mode")) pin = PIN_FRONT;
        else return emu_reply_err("ansible buttons: key1, key2, front"), true;
        soc_gpio_set_input(e->soc, pin, !a);
        emu_reply_ok();
    } else if (!strcmp(cmd, "patch") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a != 1)
            return emu_reply_err("only IN1 has jack detection"), true;
        soc_gpio_set_input(e->soc, PIN_NORMAL, !b);
        emu_reply_ok();
    } else if (!strcmp(cmd, "preset_dump")) {
        cmd_preset_dump(e);
    } else if (!strcmp(cmd, "preset_load")) {
        cmd_preset_load(e, rest);
    } else if (!strcmp(cmd, "info")) {
        uint32_t addr, size = 0;
        nvram(e, &addr, &size);
        emu_out("{\"ok\":true,\"module\":\"ansible\",\"nvram_size\":%u}\n", size);
    } else {
        return false;
    }
    return true;
}

static const char *mode_name(uint32_t m)
{
    static const char *const names[] = { "levels", "cycles", "kria", "mp", "es", "midi_standard", "midi_arp", "tt", "usb_disk" };
    return m < sizeof names / sizeof names[0] ? names[m] : "unknown";
}

static const char *connected_name(uint32_t c)
{
    static const char *const names[] = { "none", "arc", "grid", "midi", "flash" };
    return c < sizeof names / sizeof names[0] ? names[c] : "unknown";
}

static void state_json(struct emu *e)
{
    struct soc *s = e->soc;
    uint32_t pvr0 = s->gpio[0].input, pvr1 = s->gpio[1].input;
    emu_out(",\"mode\":\"%s\",\"connected\":\"%s\",\"tr_in\":[%d,%d],\"in1_patched\":%d,"
            "\"leds\":[%d,%d],\"buttons\":{\"key1\":%d,\"key2\":%d,\"front\":%d}",
            e->booted ? mode_name(emu_read_var(e, NULL, "ansible_mode")) : "off", connected_name(emu_read_var(e, NULL, "connected")),
            (pvr1 >> (PIN_IN1 - 32)) & 1, (pvr1 >> (PIN_IN2 - 32)) & 1, !((pvr1 >> (PIN_NORMAL - 32)) & 1),
            soc_gpio_get_output(s, PIN_LED0), soc_gpio_get_output(s, PIN_LED1), !((pvr1 >> (PIN_KEY1 - 32)) & 1),
            !((pvr1 >> (PIN_KEY2 - 32)) & 1), !((pvr0 >> PIN_FRONT) & 1));
}

const struct board board_ansible = {
    .name = "ansible",
    .soc_ops = &ops,
    .tr_pins = tr_pins,
    .ntr = 4,
    .init = init,
    .dispatch = dispatch,
    .state_json = state_json,
    .nvram = nvram,
};
