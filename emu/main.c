// tt-emu: headless teletype emulator.
//
// Reads one command per line on stdin and writes one JSON object per line on
// stdout. See harness/emu/README.md for the protocol.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emu.h"

#include "events.h"
#include "hid.h"
#include "timers.h"

#include "flash.h"
#include "globals.h"
#include "scene_serialization.h"
#include "teletype.h"

extern nvram_data_t f;
extern void initialize_module(void);
// file-scope statics in module/main.c, made global by the build (objcopy)
extern tele_mode_t emu_main_mode;

static bool booted = false;
static bool flash_ready = false;

////////////////////////////////////////////////////////////////////////////////
// output helpers

static void out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}

static void out_json_string(const char* s) {
    out("\"");
    for (; *s; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\')
            out("\\%c", c);
        else if (c < 0x20 || c >= 0x7f)
            out("\\u%04x", c);
        else
            out("%c", c);
    }
    out("\"");
}

static void out_hex(const uint8_t* data, size_t len) {
    out("\"");
    for (size_t i = 0; i < len; i++) out("%02x", data[i]);
    out("\"");
}

static void reply_ok(void) {
    out("{\"ok\":true}\n");
}

static void reply_err(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out("{\"ok\":false,\"error\":");
    out_json_string(buf);
    out("}\n");
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex_decode(const char* hex, uint8_t* dst, size_t max) {
    size_t n = strlen(hex);
    if (n % 2 || n / 2 > max) return -1;
    for (size_t i = 0; i < n / 2; i++) {
        int hi = hex_nibble(hex[2 * i]), lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        dst[i] = hi << 4 | lo;
    }
    return n / 2;
}

#define MAX_ADVANCE_MS (24 * 60 * 60 * 1000)

// parses a duration in ms; -1 if invalid
static long parse_ms(const char* s) {
    char* end;
    long v = strtol(s, &end, 10);
    if (end == s || (*end && *end != ' ') || v < 0 || v > MAX_ADVANCE_MS) return -1;
    return v;
}

////////////////////////////////////////////////////////////////////////////////
// time

// noinline: profiles use drain_events as the root of main loop work
__attribute__((noinline)) static void drain_events(void) {
    event_t e;
    for (int i = 0; i < 10000 && event_next(&e); i++) app_event_handlers[e.type](e.data);
}

static void tick(void) {
    tcTicks++;
    process_timers();
    drain_events();
}

static void advance(uint32_t ms) {
    for (uint32_t i = 0; i < ms; i++) tick();
}

static void post(etype type, int32_t data) {
    event_t e = { .type = type, .data = data };
    event_post(&e);
}

////////////////////////////////////////////////////////////////////////////////
// scenes

typedef struct {
    uint8_t* buf;
    size_t len, cap, pos;
} membuf_t;

static void mb_write_buffer(void* self, uint8_t* buffer, uint16_t size) {
    membuf_t* mb = self;
    if (mb->len + size > mb->cap) {
        mb->cap = (mb->len + size) * 2;
        mb->buf = realloc(mb->buf, mb->cap);
    }
    memcpy(mb->buf + mb->len, buffer, size);
    mb->len += size;
}

static void mb_write_char(void* self, uint8_t c) {
    mb_write_buffer(self, &c, 1);
}

static uint16_t mb_read_char(void* self) {
    membuf_t* mb = self;
    return mb->pos < mb->len ? mb->buf[mb->pos++] : 0;
}

static bool mb_eof(void* self) {
    membuf_t* mb = self;
    return mb->pos >= mb->len;
}

static void mb_print_dbg(const char* s) {}

static void flash_format(void) {
    // flash_prepare() only formats while the front button is held
    emu_gpio[EMU_PIN_NMI] = 0;
    flash_prepare();
    emu_gpio[EMU_PIN_NMI] = 1;
    flash_ready = true;
}

static void cmd_scene_load(int slot, const char* hex) {
    if (slot < 0 || slot >= SCENE_SLOTS) return reply_err("bad slot");
    if (!flash_ready) flash_format();
    membuf_t mb = { 0 };
    mb.cap = strlen(hex) / 2 + 1;
    mb.buf = malloc(mb.cap);
    int n = hex_decode(hex, mb.buf, mb.cap);
    if (n < 0) {
        free(mb.buf);
        return reply_err("bad hex");
    }
    mb.len = n;
    tt_deserializer_t d = { .read_char = mb_read_char,
                            .eof = mb_eof,
                            .print_dbg = mb_print_dbg,
                            .data = &mb };
    static scene_state_t scene;
    static char text[SCENE_TEXT_LINES][SCENE_TEXT_CHARS];
    ss_init(&scene);
    memset(text, 0, sizeof(text));
    deserialize_scene(&d, &scene, &text);
    flash_write(slot, &scene, &text);
    free(mb.buf);
    reply_ok();
}

static void cmd_scene_dump(const char* which) {
    static scene_state_t scene;
    static char text[SCENE_TEXT_LINES][SCENE_TEXT_CHARS];
    membuf_t mb = { 0 };
    tt_serializer_t s = { .write_buffer = mb_write_buffer,
                          .write_char = mb_write_char,
                          .print_dbg = mb_print_dbg,
                          .data = &mb };
    if (!strcmp(which, "live")) {
        if (!booted) return reply_err("not booted");
        serialize_scene(&s, &scene_state, &scene_text);
    }
    else {
        int slot = atoi(which);
        if (slot < 0 || slot >= SCENE_SLOTS) return reply_err("bad slot");
        if (!flash_ready) flash_format();
        ss_init(&scene);
        memset(text, 0, sizeof(text));
        flash_read(slot, &scene, &text, 1, 1, 1);
        serialize_scene(&s, &scene, &text);
    }
    out("{\"ok\":true,\"scene\":");
    out_hex(mb.buf, mb.len);
    out("}\n");
    free(mb.buf);
}

static void cmd_nvram_load(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return reply_err("cannot open %s", path);
    size_t n = fread(&f, 1, sizeof(f), fp);
    fclose(fp);
    if (n != sizeof(f)) return reply_err("nvram size mismatch: %zu != %zu", n, sizeof(f));
    flash_ready = true;
    reply_ok();
}

static void cmd_nvram_save(const char* path) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return reply_err("cannot open %s", path);
    fwrite(&f, 1, sizeof(f), fp);
    fclose(fp);
    reply_ok();
}

////////////////////////////////////////////////////////////////////////////////
// commands

static const char* mode_name(tele_mode_t m) {
    switch (m) {
        case M_LIVE: return "live";
        case M_EDIT: return "edit";
        case M_PATTERN: return "pattern";
        case M_PRESET_W: return "preset_write";
        case M_PRESET_R: return "preset_read";
        case M_HELP: return "help";
    }
    return "unknown";
}

static void cmd_boot(void) {
    if (booted) return reply_err("already booted");
    if (!flash_ready) flash_format();
    initialize_module();
    booted = true;
    post(kEventHidConnect, 0);
    drain_events();
    reply_ok();
}

static void cmd_state(void) {
    out("{\"ok\":true,\"t\":%llu,\"mode\":\"%s\",\"cv\":[%u,%u,%u,%u],"
        "\"tr\":[%d,%d,%d,%d],\"tr_in\":[%d,%d,%d,%d,%d,%d,%d,%d],"
        "\"adc\":[%u,%u],\"button\":%d,\"event_drops\":%u,\"log_seq\":%llu}\n",
        (unsigned long long)tcTicks, booted ? mode_name(emu_main_mode) : "off",
        emu_dac[0], emu_dac[1], emu_dac[2], emu_dac[3], emu_gpio[EMU_PIN_TR_OUT],
        emu_gpio[EMU_PIN_TR_OUT + 1], emu_gpio[EMU_PIN_TR_OUT + 2],
        emu_gpio[EMU_PIN_TR_OUT + 3], emu_gpio[0], emu_gpio[1], emu_gpio[2],
        emu_gpio[3], emu_gpio[4], emu_gpio[5], emu_gpio[6], emu_gpio[7], emu_adc[0],
        emu_adc[1], !emu_gpio[EMU_PIN_NMI], emu_event_drops,
        (unsigned long long)emu_log_next_seq());
}

static void out_int_array(const char* name, const int16_t* v, int n) {
    out(",\"%s\":[", name);
    for (int i = 0; i < n; i++) out(i ? ",%d" : "%d", v[i]);
    out("]");
}

static void cmd_vars(void) {
    if (!booted) return reply_err("not booted");
    scene_variables_t* v = &scene_state.variables;
    out("{\"ok\":true,\"a\":%d,\"b\":%d,\"c\":%d,\"d\":%d,\"x\":%d,\"y\":%d,"
        "\"z\":%d,\"t\":%d,\"m\":%d,\"m_act\":%d,\"in\":%d,\"param\":%d,"
        "\"scene\":%d,\"o\":%d,\"drunk\":%d,\"flip\":%d,\"seed\":%d",
        v->a, v->b, v->c, v->d, v->x, v->y, v->z, v->t, v->m, v->m_act, v->in,
        v->param, v->scene, v->o, v->drunk, v->flip, v->seed);
    out_int_array("cv", v->cv, CV_COUNT);
    out_int_array("cv_off", v->cv_off, CV_COUNT);
    out_int_array("cv_slew", v->cv_slew, CV_COUNT);
    out_int_array("tr", v->tr, TR_COUNT);
    out_int_array("tr_time", v->tr_time, TR_COUNT);
    out_int_array("j", v->j, TOTAL_SCRIPT_COUNT);
    out_int_array("k", v->k, TOTAL_SCRIPT_COUNT);
    out(",\"mutes\":[");
    for (int i = 0; i < TRIGGER_INPUTS; i++) out(i ? ",%d" : "%d", v->mutes[i]);
    out("],\"script_pol\":[");
    for (int i = 0; i < TRIGGER_INPUTS; i++) out(i ? ",%d" : "%d", v->script_pol[i]);
    out("]");
    out(",\"patterns\":[");
    for (int p = 0; p < PATTERN_COUNT; p++) {
        scene_pattern_t* pt = &scene_state.patterns[p];
        out("%s{\"idx\":%d,\"len\":%d,\"wrap\":%d,\"start\":%d,\"end\":%d", p ? "," : "",
            pt->idx, pt->len, pt->wrap, pt->start, pt->end);
        out_int_array("val", pt->val, PATTERN_LENGTH);
        out("}");
    }
    out("]}\n");
}

static const char* log_type_name(emu_log_type_t t) {
    switch (t) {
        case LOG_CV: return "cv";
        case LOG_TR: return "tr";
        case LOG_II_TX: return "ii_tx";
        case LOG_II_RX: return "ii_rx";
    }
    return "?";
}

static void cmd_log(uint64_t since, int limit) {
    out("{\"ok\":true,\"entries\":[");
    int n = 0;
    const emu_log_entry_t* e;
    for (e = emu_log_from(since); e && n < limit; e = emu_log_after(e), n++) {
        out("%s{\"seq\":%llu,\"t\":%llu,\"type\":\"%s\"", n ? "," : "",
            (unsigned long long)e->seq, (unsigned long long)e->t, log_type_name(e->type));
        if (e->type == LOG_CV || e->type == LOG_TR)
            out(",\"ch\":%u,\"value\":%u}", e->ch, e->value);
        else {
            out(",\"addr\":%u,\"data\":", e->ch);
            out_hex(e->data, e->len);
            out("}");
        }
    }
    const emu_log_entry_t* oldest = emu_log_from(0);
    out("],\"next\":%llu,\"oldest\":%llu}\n",
        (unsigned long long)(e ? e->seq : emu_log_next_seq()),
        (unsigned long long)(oldest ? oldest->seq : emu_log_next_seq()));
}

static void cmd_screen(void) {
    out("{\"ok\":true,\"width\":%d,\"height\":%d,\"pixels\":\"", EMU_SCREEN_W,
        EMU_SCREEN_H);
    for (int y = 0; y < EMU_SCREEN_H; y++)
        for (int x = 0; x < EMU_SCREEN_W; x++) out("%x", emu_screen[y][x]);
    out("\"}\n");
}

static void cmd_screen_text(void) {
    char lines[8][64];
    emu_screen_text(lines);
    out("{\"ok\":true,\"lines\":[");
    for (int i = 0; i < 8; i++) {
        if (i) out(",");
        out_json_string(lines[i]);
    }
    out("]}\n");
}

static void set_hid_frame(const uint8_t* frame) {
    hid_parse_frame((u8*)frame, 8);
}

// keys <hold_ms> <frame> [<frame> ...]: apply each 8-byte HID report in turn,
// advancing hold_ms after each
static void cmd_keys(char* args) {
    if (!booted) return reply_err("not booted");
    char* tok = strtok(args, " ");
    if (!tok) return reply_err("usage: keys <hold_ms> <frame>...");
    long hold = parse_ms(tok);
    if (hold < 0) return reply_err("bad hold time %s", tok);
    while ((tok = strtok(NULL, " "))) {
        uint8_t frame[8];
        if (hex_decode(tok, frame, 8) != 8) return reply_err("bad frame %s", tok);
        set_hid_frame(frame);
        advance(hold);
    }
    reply_ok();
}

static void cmd_tr_in(int n, int v) {
    if (n < 1 || n > 8) return reply_err("bad input");
    bool nv = v != 0;
    if (emu_gpio[n - 1] == nv) return reply_ok();
    emu_gpio[n - 1] = nv;
    // the hardware main loop handles input events immediately, while the pin
    // still has this level (handler_Trigger reads it)
    if (booted) {
        post(kEventTrigger, n - 1);
        drain_events();
    }
    reply_ok();
}

static void cmd_button(int pressed) {
    bool level = !pressed;
    if (emu_gpio[EMU_PIN_NMI] == level) return reply_ok();
    emu_gpio[EMU_PIN_NMI] = level;
    if (booted) {
        post(kEventFront, level);
        drain_events();
    }
    reply_ok();
}

static void dispatch(char* line) {
    char* cmd = strtok(line, " ");
    char* rest = strtok(NULL, "");
    if (!cmd) return reply_err("empty command");
    if (!rest) rest = "";
    int a = 0, b = 0;

    if (!strcmp(cmd, "boot"))
        cmd_boot();
    else if (!strcmp(cmd, "advance")) {
        if (!booted) return reply_err("not booted");
        long ms = parse_ms(rest);
        if (ms < 0) return reply_err("usage: advance <0-%d>", MAX_ADVANCE_MS);
        advance(ms);
        reply_ok();
    }
    else if (!strcmp(cmd, "state"))
        cmd_state();
    else if (!strcmp(cmd, "vars"))
        cmd_vars();
    else if (!strcmp(cmd, "log")) {
        unsigned long long since = 0;
        a = 100000;
        sscanf(rest, "%llu %d", &since, &a);
        cmd_log(since, a);
    }
    else if (!strcmp(cmd, "screen"))
        cmd_screen();
    else if (!strcmp(cmd, "screen_text"))
        cmd_screen_text();
    else if (!strcmp(cmd, "keys"))
        cmd_keys(rest);
    else if (!strcmp(cmd, "tr_in") && sscanf(rest, "%d %d", &a, &b) == 2)
        cmd_tr_in(a, b);
    else if (!strcmp(cmd, "adc") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a < 0 || a > 1 || b < 0 || b > 4095) return reply_err("usage: adc <0|1> <0-4095>");
        emu_adc[a] = b;
        reply_ok();
    }
    else if (!strcmp(cmd, "button") && sscanf(rest, "%d", &a) == 1)
        cmd_button(a);
    else if (!strcmp(cmd, "ii_response")) {
        unsigned addr, icmd;
        char hex[2 * EMU_LOG_DATA_MAX + 2] = "";
        uint8_t data[EMU_LOG_DATA_MAX];
        if (sscanf(rest, "%u %u %33s", &addr, &icmd, hex) < 2)
            return reply_err("usage: ii_response <addr> <cmd> <hex>");
        int n = hex_decode(hex, data, sizeof(data));
        if (n < 0) return reply_err("bad hex");
        emu_ii_set_response(addr, icmd, data, n);
        reply_ok();
    }
    else if (!strcmp(cmd, "scene_load")) {
        char* hex = NULL;
        a = strtol(rest, &hex, 10);
        while (hex && *hex == ' ') hex++;
        if (booted) return reply_err("scene_load must come before boot");
        cmd_scene_load(a, hex ? hex : "");
    }
    else if (!strcmp(cmd, "scene_select") && sscanf(rest, "%d", &a) == 1) {
        if (booted) return reply_err("scene_select must come before boot");
        if (a < 0 || a >= SCENE_SLOTS) return reply_err("bad slot");
        if (!flash_ready) flash_format();
        flash_update_last_saved_scene(a);
        reply_ok();
    }
    else if (!strcmp(cmd, "scene_dump"))
        cmd_scene_dump(*rest ? rest : "live");
    else if (!strcmp(cmd, "nvram_load")) {
        if (booted) return reply_err("nvram_load must come before boot");
        cmd_nvram_load(rest);
    }
    else if (!strcmp(cmd, "nvram_save"))
        cmd_nvram_save(rest);
    else if (!strcmp(cmd, "info"))
        out("{\"ok\":true,\"scene_slots\":%d,\"scripts\":%d,\"nvram_size\":%zu}\n",
            SCENE_SLOTS, EDITABLE_SCRIPT_COUNT, sizeof(f));
    else if (!strcmp(cmd, "quit")) {
        reply_ok();
        fflush(stdout);
        exit(0);
    }
    else
        reply_err("unknown command or bad arguments: %s", cmd);
}

int main(int argc, char** argv) {
    // the firmware never seeds rand(), so fix the sequence regardless of libc
    srand(1);
    emu_gpio[EMU_PIN_NMI] = 1;

    char* line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n == 0)
            reply_err("empty command");
        else
            dispatch(line);
        fflush(stdout);
    }
    return 0;
}
