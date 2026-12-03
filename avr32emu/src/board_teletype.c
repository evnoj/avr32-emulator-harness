/* teletype: 128x64 OLED and DAC/ADC on SPI, USB keyboard, 8 trigger inputs on
 * PA00-PA07, front button on PA13, 4 TR outputs on PB08-PB11. */
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "emu.h"

#define PIN_FRONT 13
#define PIN_OLED_RES 35   /* PB03 */
#define PIN_OLED_DC 36    /* PB04 */
#define CS_DAC 0
#define CS_ADC 1
#define CS_OLED 2

static const uint8_t tr_pins[] = { 40, 41, 42, 43 };

static bool nvram(struct emu *e, uint32_t *addr, uint32_t *size);
static int hook_flash_prepare(struct cpu *c, void *ctx);
static int hook_gpio_get_pin_value(struct cpu *c, void *ctx);

static struct {
    struct dac_chain dac;
    struct ad7923 adc;
    struct oled oled;
    uint32_t sym_hid_parse_frame, sym_hid_change, frame_buf;
    bool frame_polled;     /* the firmware's 47 ms HID poll consumed the current frame */
} tt;

static void spi_cs_change(struct soc *s, int cs, bool selected)
{
    if (cs == CS_DAC && selected)
        dac_chain_select(&tt.dac);
}

static uint32_t spi_xfer(struct soc *s, int cs, uint32_t mosi, int bits)
{
    struct emu *e = s->board_ctx;
    switch (cs) {
    case CS_DAC: dac_chain_byte(&tt.dac, e, (uint8_t)mosi); return 0;
    case CS_ADC: return ad7923_xfer(&tt.adc, e, mosi);
    case CS_OLED: oled_byte(&tt.oled, (uint8_t)mosi); return 0;
    }
    return 0;
}

static void gpio_out(struct soc *s, int pin, bool level)
{
    struct emu *e = s->board_ctx;
    if (pin == PIN_OLED_DC)
        tt.oled.dc = level;
    for (int i = 0; i < 4; i++)
        if (tr_pins[i] == pin)
            emu_log(e, LOG_TR, (uint8_t)i, level, NULL, 0);
}

static void usart_tx(struct soc *s, int usart, uint8_t byte)
{
    fputc(byte, stderr);
}

static const struct board_ops ops = {
    .spi_xfer = spi_xfer,
    .spi_cs_change = spi_cs_change,
    .gpio_out = gpio_out,
    .usart_tx = usart_tx,
};

static int hook_hid_clear_frame_dirty(struct cpu *c, void *ctx)
{
    tt.frame_polled = true;
    return HOOK_CONTINUE;
}

static bool frame_polled(void *ctx)
{
    return tt.frame_polled;
}

static void init(struct emu *e)
{
    oled_reset(&tt.oled);
    for (int i = 0; i < 8; i++)
        soc_gpio_set_input(e->soc, i, false);
    soc_gpio_set_input(e->soc, PIN_FRONT, true);
    tt.sym_hid_parse_frame = elf_lookup(&e->elf, "hid_parse_frame");
    tt.sym_hid_change = elf_lookup(&e->elf, "hid_change");
    tt.frame_buf = emu_scratch_alloc(e, 64);
    uint32_t cd = elf_lookup(&e->elf, "hid_clear_frame_dirty");
    if (cd)
        cpu_add_hook(e->soc->cpu, cd, hook_hid_clear_frame_dirty, e);
    uint32_t fp = elf_lookup(&e->elf, "flash_prepare"), gp = elf_lookup(&e->elf, "gpio_get_pin_value");
    if (fp && gp) {
        cpu_add_hook(e->soc->cpu, fp, hook_flash_prepare, e);
        cpu_add_hook(e->soc->cpu, gp, hook_gpio_get_pin_value, e);
    }
}

/* A fresh teletype formats its flash only while the front button is held during
 * flash_prepare(). Rather than toggling the pin (interrupts are already enabled,
 * so that would queue front-button events), answer "pressed" to the pin reads
 * made while flash_prepare runs. */
static bool formatting;

static int hook_flash_prepare_return(struct cpu *c, void *ctx)
{
    formatting = false;
    cpu_remove_hook(c, c->pc);
    return HOOK_CONTINUE;
}

static int hook_flash_prepare(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    uint32_t f_addr, f_size;
    if (nvram(e, &f_addr, &f_size) && *bus_ptr(e->soc->bus, f_addr, 1) == 0xff) {
        formatting = true;
        cpu_add_hook(c, c->r[14], hook_flash_prepare_return, e);
    }
    return HOOK_CONTINUE;
}

static int hook_gpio_get_pin_value(struct cpu *c, void *ctx)
{
    if (formatting && c->r[12] == PIN_FRONT) {
        cpu_hook_return(c, 0);
        return HOOK_HANDLED;
    }
    return HOOK_CONTINUE;
}

/* the harness connects a keyboard right after boot */
static void after_boot(struct emu *e)
{
    if (tt.sym_hid_change)
        emu_call(e, tt.sym_hid_change, 0, 1, 0);
}

static bool nvram(struct emu *e, uint32_t *addr, uint32_t *size)
{
    /* the flash struct `f` is file-local in flash.c; pick the big one */
    for (int i = 0; i < e->elf.nsyms; i++)
        if (!strcmp(e->elf.syms[i].name, "f") && e->elf.syms[i].size > 4096) {
            *addr = e->elf.syms[i].addr;
            *size = e->elf.syms[i].size;
            return true;
        }
    return false;
}

/* ---- screen text: match the firmware's proportional font against the pixels.
 * Ported from the native harness's screen_text.c; the font comes from flash. */

#define FONT_CHARW 6
#define FONT_CHARH 8
#define FONT_ASCII_OFFSET 0x20
#define COST_SKIP 10
#define COST_SKIP_INK 100
#define COST_SPACE 3
#define COST_GLYPH 1
#define COST_GLYPH_LOWER 2

struct glyph { uint8_t first, last, data[FONT_CHARW]; };
static const struct glyph *font;
static uint32_t font_nglyphs;

static bool load_font(struct emu *e)
{
    if (font)
        return true;
    /* font_nglyphs = sizeof(font_data)/sizeof(glyph_t) - 1 is folded by the compiler */
    for (int i = 0; i < e->elf.nsyms; i++) {
        const struct elf_symbol *sy = &e->elf.syms[i];
        if (strcmp(sy->name, "font_data") || sy->size < sizeof(struct glyph))
            continue;
        font_nglyphs = sy->size / sizeof(struct glyph) - 1;
        font = (const struct glyph *)bus_ptr(e->soc->bus, sy->addr, sy->size);
        return font != NULL;
    }
    return false;
}

static const uint8_t *px(int band, int x, int j) { return &tt.oled.px[band * FONT_CHARH + j][x]; }

static bool column_uniform(int band, int x)
{
    for (int j = 1; j < FONT_CHARH; j++)
        if (*px(band, x, j) != *px(band, x, 0))
            return false;
    return true;
}

static bool glyph_matches(int band, int x, const struct glyph *gl, int w)
{
    int fg = -1, bg = -1;
    for (int c = 0; c < w; c++) {
        uint8_t col = gl->data[gl->first + c];
        for (int j = 0; j < FONT_CHARH; j++) {
            int v = *px(band, x + c, j);
            int *want = (col & (1 << j)) ? &fg : &bg;
            if (*want < 0) *want = v;
            else if (*want != v) return false;
        }
    }
    return fg >= 0 && bg >= 0 && fg != bg;
}

static void decode_band(int band, char *out, int out_size)
{
    const int W = OLED_W;
    bool uniform[OLED_W];
    for (int x = 0; x < W; x++)
        uniform[x] = column_uniform(band, x);
    int cost[OLED_W + 1], prev[OLED_W + 1];
    char emit[OLED_W + 1];
    for (int x = 0; x <= W; x++)
        cost[x] = 1 << 30;
    cost[0] = 0;
    for (int x = 0; x < W; x++) {
        if (cost[x] == 1 << 30)
            continue;
        int skip = uniform[x] ? COST_SKIP : COST_SKIP_INK;
        if (cost[x] + skip < cost[x + 1]) {
            cost[x + 1] = cost[x] + skip;
            prev[x + 1] = x;
            emit[x + 1] = 0;
        }
        for (uint32_t g = 0; g <= font_nglyphs; g++) {
            const struct glyph *gl = &font[g];
            int w = FONT_CHARW - gl->first - gl->last;
            if (w <= 0 || x + w > W)
                continue;
            char ch = (char)(g + FONT_ASCII_OFFSET);
            int next = x + w, c;
            if (ch == ' ') {
                bool ok = true;
                for (int i = x; i < next && ok; i++)
                    ok = uniform[i];
                if (!ok)
                    continue;
                c = COST_SPACE;
            } else {
                if (!glyph_matches(band, x, gl, w))
                    continue;
                c = (ch >= 'a' && ch <= 'z') ? COST_GLYPH_LOWER : COST_GLYPH;
            }
            if (next < W) {
                if (!uniform[next])
                    continue;
                next++;
            }
            if (cost[x] + c < cost[next]) {
                cost[next] = cost[x] + c;
                prev[next] = x;
                emit[next] = ch;
            }
        }
    }
    char rev[OLED_W + 1];
    int n = 0;
    for (int x = W; x > 0; x = prev[x])
        if (emit[x])
            rev[n++] = emit[x];
    int len = 0;
    while (n > 0 && len < out_size - 1)
        out[len++] = rev[--n];
    while (len > 0 && out[len - 1] == ' ')
        len--;
    out[len] = 0;
}

static void out_json_string(const char *s)
{
    emu_out("\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') emu_out("\\%c", *s);
        else if ((unsigned char)*s < 0x20) emu_out("\\u%04x", *s);
        else emu_out("%c", *s);
    }
    emu_out("\"");
}

static void cmd_screen_text(struct emu *e)
{
    if (!load_font(e))
        return emu_reply_err("firmware has no font_data symbol");
    emu_out("{\"ok\":true,\"lines\":[");
    for (int band = 0; band < 8; band++) {
        char line[64];
        decode_band(band, line, sizeof line);
        if (band)
            emu_out(",");
        out_json_string(line);
    }
    emu_out("]}\n");
}

static void cmd_screen(void)
{
    emu_out("{\"ok\":true,\"width\":%d,\"height\":%d,\"pixels\":\"", OLED_W, OLED_H);
    for (int y = 0; y < OLED_H; y++)
        for (int x = 0; x < OLED_W; x++)
            emu_out("%x", tt.oled.px[y][x]);
    emu_out("\"}\n");
}

/* keys <hold_ms> <frame>...: apply each 8-byte HID report, advancing hold_ms after each */
static void cmd_keys(struct emu *e, char *args)
{
    if (!e->booted)
        return emu_reply_err("not booted");
    if (!tt.sym_hid_parse_frame)
        return emu_reply_err("firmware has no hid_parse_frame");
    char *tok = strtok(args, " ");
    if (!tok)
        return emu_reply_err("usage: keys <hold_ms> <frame>...");
    char *end;
    long hold = strtol(tok, &end, 10);
    if (end == tok || hold < 0 || hold > 600000)
        return emu_reply_err("bad hold time %s", tok);
    while ((tok = strtok(NULL, " "))) {
        uint8_t frame[8];
        if (emu_hex_decode(tok, frame, 8) != 8)
            return emu_reply_err("bad frame %s", tok);
        memcpy(bus_ptr(e->soc->bus, tt.frame_buf, 8), frame, 8);
        tt.frame_polled = false;
        emu_call(e, tt.sym_hid_parse_frame, tt.frame_buf, 8, 0);
        if (hold)
            emu_advance_ms(e, (uint32_t)hold);
        /* like a human typist, keep the frame until the firmware's 47 ms HID
         * poll has seen it (a poll delayed by main-loop work can otherwise miss
         * a frame held for a whole period), then move on at the next ms */
        if (!tt.frame_polled) {
            emu_run_until(e, frame_polled, NULL, 200);
            emu_advance_ms(e, 1);
        }
    }
    emu_reply_ok();
}

/* ---- scenes: run the firmware's own serializer with host-side callbacks ------ */

struct scene_io {
    uint8_t *buf;
    size_t len, cap, pos;
};
static struct scene_io sio;

static void sio_append(const uint8_t *p, size_t n)
{
    if (sio.len + n > sio.cap) {
        sio.cap = (sio.len + n) * 2 + 256;
        sio.buf = realloc(sio.buf, sio.cap);
    }
    memcpy(sio.buf + sio.len, p, n);
    sio.len += n;
}

/* void write_buffer(void *self, uint8_t *buffer, uint16_t size) */
static int host_write_buffer(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    uint8_t *p = bus_ptr(e->soc->bus, c->r[11], c->r[10]);
    if (p) sio_append(p, c->r[10]);
    cpu_hook_return(c, 0);
    return HOOK_HANDLED;
}

/* void write_char(void *self, uint8_t c) */
static int host_write_char(struct cpu *c, void *ctx)
{
    uint8_t ch = (uint8_t)c->r[11];
    sio_append(&ch, 1);
    cpu_hook_return(c, 0);
    return HOOK_HANDLED;
}

/* uint16_t read_char(void *self) */
static int host_read_char(struct cpu *c, void *ctx)
{
    if (getenv("EMU_SCENE_DEBUG")) fprintf(stderr, "read_char(pos=%zu)\n", sio.pos);
    cpu_hook_return(c, sio.pos < sio.len ? sio.buf[sio.pos++] : 0);
    return HOOK_HANDLED;
}

/* bool eof(void *self) */
static int host_eof(struct cpu *c, void *ctx)
{
    if (getenv("EMU_SCENE_DEBUG")) fprintf(stderr, "eof(pos=%zu len=%zu)\n", sio.pos, sio.len);
    cpu_hook_return(c, sio.pos >= sio.len);
    return HOOK_HANDLED;
}

static int host_noop(struct cpu *c, void *ctx)
{
    cpu_hook_return(c, 0);
    return HOOK_HANDLED;
}

static struct {
    bool ready;
    uint32_t ser, deser;             /* tt_serializer_t / tt_deserializer_t in scratch */
    uint32_t scene, text;            /* scratch scene_state_t and text buffer */
    uint32_t sym_serialize, sym_deserialize, sym_flash_read, sym_flash_write, sym_ss_init, sym_flash_prepare,
        sym_update_last_scene, sym_scene_state, sym_scene_text;
} sc;

/* fills a callback struct by member name through DWARF */
static bool set_member(struct emu *e, const char *type_name, uint32_t base, const char *member, uint32_t value)
{
    const struct dw_type *t = dwarf_struct(e->dwarf, type_name);
    const struct dw_member *m = dw_type_member(t, member);
    if (!m)
        return false;
    emu_write_guest32(e, base + m->offset, value);
    return true;
}

static bool scene_setup(struct emu *e, char *err, size_t errlen)
{
    if (sc.ready)
        return true;
    if (!e->dwarf) {
        snprintf(err, errlen, "firmware has no DWARF 2 debug info");
        return false;
    }
    const struct dw_type *ser = dwarf_struct(e->dwarf, "tt_serializer_t"), *deser = dwarf_struct(e->dwarf, "tt_deserializer_t"),
                         *scene_t = dwarf_struct(e->dwarf, "scene_state_t");
    uint32_t text_addr;
    const struct dw_type *text_t;
    sc.sym_serialize = elf_lookup(&e->elf, "serialize_scene");
    sc.sym_deserialize = elf_lookup(&e->elf, "deserialize_scene");
    sc.sym_flash_read = elf_lookup(&e->elf, "flash_read");
    sc.sym_flash_write = elf_lookup(&e->elf, "flash_write");
    sc.sym_ss_init = elf_lookup(&e->elf, "ss_init");
    sc.sym_flash_prepare = elf_lookup(&e->elf, "flash_prepare");
    sc.sym_update_last_scene = elf_lookup(&e->elf, "flash_update_last_saved_scene");
    if (!ser || !deser || !scene_t || !dwarf_resolve(e->dwarf, "scene_text", &text_addr, &text_t) ||
        !dwarf_variable(e->dwarf, "scene_state", &sc.sym_scene_state, &scene_t) || !sc.sym_serialize ||
        !sc.sym_deserialize || !sc.sym_flash_read || !sc.sym_flash_write || !sc.sym_ss_init) {
        snprintf(err, errlen, "firmware lacks scene serializer symbols or types");
        return false;
    }
    sc.sym_scene_text = text_addr;
    sc.ser = emu_scratch_alloc(e, ser->size);
    sc.deser = emu_scratch_alloc(e, deser->size);
    sc.scene = emu_scratch_alloc(e, scene_t->size);
    sc.text = emu_scratch_alloc(e, text_t->size);
    bool ok = set_member(e, "tt_serializer_t", sc.ser, "write_buffer", emu_host_fn(e, host_write_buffer, e)) &&
              set_member(e, "tt_serializer_t", sc.ser, "write_char", emu_host_fn(e, host_write_char, e)) &&
              set_member(e, "tt_serializer_t", sc.ser, "print_dbg", emu_host_fn(e, host_noop, e)) &&
              set_member(e, "tt_deserializer_t", sc.deser, "read_char", emu_host_fn(e, host_read_char, e)) &&
              set_member(e, "tt_deserializer_t", sc.deser, "eof", emu_host_fn(e, host_eof, e)) &&
              set_member(e, "tt_deserializer_t", sc.deser, "print_dbg", emu_host_fn(e, host_noop, e));
    if (!ok) {
        snprintf(err, errlen, "unexpected serializer struct layout");
        return false;
    }
    sc.ready = true;
    return true;
}

/* formats fresh flash before boot, as the firmware does with the front button held */
static void ensure_flash(struct emu *e)
{
    uint32_t f_addr, f_size;
    if (!nvram(e, &f_addr, &f_size) || *bus_ptr(e->soc->bus, f_addr, 1) != 0xff || !sc.sym_flash_prepare)
        return;
    emu_init_runtime(e);
    formatting = true;
    emu_call(e, sc.sym_flash_prepare, 0, 0, 0);
    formatting = false;
}

static void cmd_scene_load(struct emu *e, int slot, const char *hex)
{
    char err[128];
    if (e->booted)
        return emu_reply_err("scene_load must come before boot");
    if (slot < 0 || slot >= 32)
        return emu_reply_err("bad slot");
    if (!scene_setup(e, err, sizeof err))
        return emu_reply_err("%s", err);
    ensure_flash(e);
    emu_init_runtime(e);
    sio.len = sio.pos = 0;
    size_t n = strlen(hex) / 2;
    sio_append((const uint8_t *)"", 0);
    if (sio.cap < n + 1) { sio.cap = n + 1; sio.buf = realloc(sio.buf, sio.cap); }
    int got = emu_hex_decode(hex, sio.buf, sio.cap);
    if (got < 0)
        return emu_reply_err("bad hex");
    sio.len = (size_t)got;
    uint8_t zero[64] = { 0 };
    for (uint32_t off = 0; off < 32 * 32; off += 64)
        emu_write_guest(e, sc.text + off, zero, 64);
    emu_call(e, sc.sym_ss_init, sc.scene, 0, 0);
    emu_call(e, sc.sym_deserialize, sc.deser, sc.scene, sc.text);
    if (getenv("EMU_SCENE_DEBUG")) {
        uint8_t *t = bus_ptr(e->soc->bus, sc.text, 64);
        fprintf(stderr, "scene_load: %zu bytes, consumed %zu; text[0]=\"%.32s\" text[1]=\"%.32s\"\n", sio.len, sio.pos,
                t ? (char *)t : "", t ? (char *)t + 32 : "");
    }
    emu_call(e, sc.sym_flash_write, (uint32_t)slot, sc.scene, sc.text);
    emu_reply_ok();
}

static void cmd_scene_dump(struct emu *e, const char *which)
{
    char err[128];
    if (!scene_setup(e, err, sizeof err))
        return emu_reply_err("%s", err);
    sio.len = sio.pos = 0;
    if (!strcmp(which, "live")) {
        if (!e->booted)
            return emu_reply_err("not booted");
        emu_call(e, sc.sym_serialize, sc.ser, sc.sym_scene_state, sc.sym_scene_text);
    } else {
        int slot = atoi(which);
        if (slot < 0 || slot >= 32)
            return emu_reply_err("bad slot");
        ensure_flash(e);
        emu_init_runtime(e);
        emu_call(e, sc.sym_ss_init, sc.scene, 0, 0);
        uint32_t args[6] = { (uint32_t)slot, sc.scene, sc.text, 1, 1, 1 };
        emu_call_n(e, sc.sym_flash_read, 6, args);
        emu_call(e, sc.sym_serialize, sc.ser, sc.scene, sc.text);
    }
    emu_out("{\"ok\":true,\"scene\":");
    emu_out_hex(sio.buf, sio.len);
    emu_out("}\n");
}

/* vars: the scene variables and patterns, in the native harness's JSON shape */
static void field(struct emu *e, const char *key, const char *expr, bool first)
{
    emu_out("%s\"%s\":", first ? "" : ",", key);
    if (!emu_json_var(e, expr))
        emu_out("null");
}

static void cmd_vars(struct emu *e)
{
    if (!e->booted)
        return emu_reply_err("not booted");
    if (!e->dwarf)
        return emu_reply_err("firmware has no DWARF 2 debug info");
    static const char *const scalars[] = { "a", "b", "c", "d", "x", "y", "z", "t", "m", "m_act", "in", "param", "scene",
                                           "o", "drunk", "flip", "seed", NULL };
    static const char *const arrays[] = { "cv", "cv_off", "cv_slew", "tr", "tr_time", "j", "k", "mutes", "script_pol", NULL };
    emu_out("{\"ok\":true");
    char expr[96];
    for (int i = 0; scalars[i]; i++) {
        snprintf(expr, sizeof expr, "scene_state.variables.%s", scalars[i]);
        field(e, scalars[i], expr, false);
    }
    for (int i = 0; arrays[i]; i++) {
        snprintf(expr, sizeof expr, "scene_state.variables.%s", arrays[i]);
        field(e, arrays[i], expr, false);
    }
    uint32_t addr;
    const struct dw_type *t;
    emu_out(",\"patterns\":[");
    if (dwarf_resolve(e->dwarf, "scene_state.patterns", &addr, &t) && t->kind == DW_ARRAY) {
        static const char *const pf[] = { "idx", "len", "wrap", "start", "end", "val", NULL };
        for (uint32_t p = 0; p < t->count; p++) {
            emu_out(p ? ",{" : "{");
            for (int i = 0; pf[i]; i++) {
                snprintf(expr, sizeof expr, "scene_state.patterns[%u].%s", p, pf[i]);
                field(e, pf[i], expr, i == 0);
            }
            emu_out("}");
        }
    }
    emu_out("]}\n");
}

static const char *mode_name(uint32_t m)
{
    static const char *const names[] = { "live", "edit", "pattern", "preset_write", "preset_read", "help" };
    return m < sizeof names / sizeof names[0] ? names[m] : "unknown";
}

static void state_json(struct emu *e)
{
    uint32_t pvr0 = e->soc->gpio[0].input;
    emu_out(",\"mode\":\"%s\",\"tr_in\":[", e->booted ? mode_name(emu_read_var(e, "main.c", "mode")) : "off");
    for (int i = 0; i < 8; i++)
        emu_out(i ? ",%d" : "%d", (pvr0 >> i) & 1);
    emu_out("],\"buttons\":{\"front\":%d}", !((pvr0 >> PIN_FRONT) & 1));
}

static bool dispatch(struct emu *e, const char *cmd, char *rest)
{
    int a = 0, b = 0;
    char name[32];
    if (!strcmp(cmd, "keys")) {
        cmd_keys(e, rest);
    } else if (!strcmp(cmd, "tr_in") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a < 1 || a > 8)
            return emu_reply_err("bad input"), true;
        soc_gpio_set_input(e->soc, a - 1, b != 0);
        emu_reply_ok();
    } else if (!strcmp(cmd, "button") && sscanf(rest, "%31s %d", name, &a) == 2) {
        if (strcmp(name, "front"))
            return emu_reply_err("teletype buttons: front"), true;
        soc_gpio_set_input(e->soc, PIN_FRONT, !a);
        emu_reply_ok();
    } else if (!strcmp(cmd, "screen")) {
        cmd_screen();
    } else if (!strcmp(cmd, "screen_text")) {
        cmd_screen_text(e);
    } else if (!strcmp(cmd, "vars")) {
        cmd_vars(e);
    } else if (!strcmp(cmd, "scene_load")) {
        char *hex = NULL;
        a = (int)strtol(rest, &hex, 10);
        while (hex && *hex == ' ')
            hex++;
        cmd_scene_load(e, a, hex ? hex : "");
    } else if (!strcmp(cmd, "scene_select") && sscanf(rest, "%d", &a) == 1) {
        char err[128];
        if (e->booted)
            return emu_reply_err("scene_select must come before boot"), true;
        if (a < 0 || a >= 32)
            return emu_reply_err("bad slot"), true;
        if (!scene_setup(e, err, sizeof err))
            return emu_reply_err("%s", err), true;
        ensure_flash(e);
        emu_init_runtime(e);
        if (sc.sym_update_last_scene)
            emu_call(e, sc.sym_update_last_scene, (uint32_t)a, 0, 0);
        emu_reply_ok();
    } else if (!strcmp(cmd, "scene_dump")) {
        cmd_scene_dump(e, *rest ? rest : "live");
    } else if (!strcmp(cmd, "info")) {
        uint32_t addr, size = 0;
        nvram(e, &addr, &size);
        emu_out("{\"ok\":true,\"module\":\"teletype\",\"scene_slots\":32,\"scripts\":10,\"nvram_size\":%u}\n", size);
    } else {
        return false;
    }
    return true;
}

static void before_boot(struct emu *e)
{
    char err[128];
    if (scene_setup(e, err, sizeof err))
        ensure_flash(e);
}

const struct board board_teletype = {
    .name = "teletype",
    .soc_ops = &ops,
    .tr_pins = tr_pins,
    .ntr = 4,
    .init = init,
    .before_boot = before_boot,
    .after_boot = after_boot,
    .dispatch = dispatch,
    .state_json = state_json,
    .nvram = nvram,
};
