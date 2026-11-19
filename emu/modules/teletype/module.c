// teletype: screen, USB keyboard, 8 trigger inputs, IN and PARAM, scenes.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emu.h"

#include "events.h"
#include "hid.h"

#include "flash.h"
#include "globals.h"
#include "scene_serialization.h"
#include "teletype.h"

const char* const emu_module_name = "teletype";
// B08-B11
const uint8_t emu_tr_out_pins[] = { 40, 41, 42, 43 };
const int emu_tr_out_count = 4;

extern nvram_data_t f;
// file-scope static in module/main.c, made global by the build (objcopy)
extern tele_mode_t emu_main_mode;

void emu_screen_text(char lines[8][64]);

////////////////////////////////////////////////////////////////////////////////
// stubs for module code that isn't emulated

void tele_usb_disk(void) {}
void handler_usb_PollADC(int32_t data) {}
void handler_usb_Front(int32_t data) {}
void handler_usb_ScreenRefresh(int32_t data) {}

u8 get_revision(void) {
    return 0;
}

////////////////////////////////////////////////////////////////////////////////
// scenes

static void mb_write_buffer(void* self, uint8_t* buffer, uint16_t size) {
    emu_buf_write(self, buffer, size);
}

static void mb_write_char(void* self, uint8_t c) {
    emu_buf_write(self, &c, 1);
}

static uint16_t mb_read_char(void* self) {
    emu_buf_t* b = self;
    return b->pos < b->len ? b->buf[b->pos++] : 0;
}

static bool mb_eof(void* self) {
    emu_buf_t* b = self;
    return b->pos >= b->len;
}

static void mb_print_dbg(const char* s) {}

static void flash_format(void) {
    // flash_prepare() only formats while the front button is held
    emu_gpio[EMU_PIN_NMI] = 0;
    flash_prepare();
    emu_gpio[EMU_PIN_NMI] = 1;
}

static void ensure_flash(void) {
    if (is_flash_fresh()) flash_format();
}

static void cmd_scene_load(int slot, const char* hex) {
    if (emu_booted) return emu_reply_err("scene_load must come before boot");
    if (slot < 0 || slot >= SCENE_SLOTS) return emu_reply_err("bad slot");
    ensure_flash();
    emu_buf_t b = { 0 };
    b.cap = strlen(hex) / 2 + 1;
    b.buf = malloc(b.cap);
    int n = emu_hex_decode(hex, b.buf, b.cap);
    if (n < 0) {
        emu_buf_free(&b);
        return emu_reply_err("bad hex");
    }
    b.len = n;
    tt_deserializer_t d = {
        .read_char = mb_read_char, .eof = mb_eof, .print_dbg = mb_print_dbg, .data = &b
    };
    static scene_state_t scene;
    static char text[SCENE_TEXT_LINES][SCENE_TEXT_CHARS];
    ss_init(&scene);
    memset(text, 0, sizeof(text));
    deserialize_scene(&d, &scene, &text);
    flash_write(slot, &scene, &text);
    emu_buf_free(&b);
    emu_reply_ok();
}

static void cmd_scene_dump(const char* which) {
    static scene_state_t scene;
    static char text[SCENE_TEXT_LINES][SCENE_TEXT_CHARS];
    emu_buf_t b = { 0 };
    tt_serializer_t s = { .write_buffer = mb_write_buffer,
                          .write_char = mb_write_char,
                          .print_dbg = mb_print_dbg,
                          .data = &b };
    if (!strcmp(which, "live")) {
        if (!emu_booted) return emu_reply_err("not booted");
        serialize_scene(&s, &scene_state, &scene_text);
    }
    else {
        int slot = atoi(which);
        if (slot < 0 || slot >= SCENE_SLOTS) return emu_reply_err("bad slot");
        ensure_flash();
        ss_init(&scene);
        memset(text, 0, sizeof(text));
        flash_read(slot, &scene, &text, 1, 1, 1);
        serialize_scene(&s, &scene, &text);
    }
    emu_out("{\"ok\":true,\"scene\":");
    emu_out_hex(b.buf, b.len);
    emu_out("}\n");
    emu_buf_free(&b);
}

////////////////////////////////////////////////////////////////////////////////
// observation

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

static void cmd_vars(void) {
    if (!emu_booted) return emu_reply_err("not booted");
    scene_variables_t* v = &scene_state.variables;
    emu_out("{\"ok\":true,\"a\":%d,\"b\":%d,\"c\":%d,\"d\":%d,\"x\":%d,\"y\":%d,"
            "\"z\":%d,\"t\":%d,\"m\":%d,\"m_act\":%d,\"in\":%d,\"param\":%d,"
            "\"scene\":%d,\"o\":%d,\"drunk\":%d,\"flip\":%d,\"seed\":%d",
            v->a, v->b, v->c, v->d, v->x, v->y, v->z, v->t, v->m, v->m_act, v->in,
            v->param, v->scene, v->o, v->drunk, v->flip, v->seed);
    emu_out_int_array("cv", v->cv, CV_COUNT);
    emu_out_int_array("cv_off", v->cv_off, CV_COUNT);
    emu_out_int_array("cv_slew", v->cv_slew, CV_COUNT);
    emu_out_int_array("tr", v->tr, TR_COUNT);
    emu_out_int_array("tr_time", v->tr_time, TR_COUNT);
    emu_out_int_array("j", v->j, TOTAL_SCRIPT_COUNT);
    emu_out_int_array("k", v->k, TOTAL_SCRIPT_COUNT);
    emu_out(",\"mutes\":[");
    for (int i = 0; i < TRIGGER_INPUTS; i++) emu_out(i ? ",%d" : "%d", v->mutes[i]);
    emu_out("],\"script_pol\":[");
    for (int i = 0; i < TRIGGER_INPUTS; i++) emu_out(i ? ",%d" : "%d", v->script_pol[i]);
    emu_out("]");
    emu_out(",\"patterns\":[");
    for (int p = 0; p < PATTERN_COUNT; p++) {
        scene_pattern_t* pt = &scene_state.patterns[p];
        emu_out("%s{\"idx\":%d,\"len\":%d,\"wrap\":%d,\"start\":%d,\"end\":%d", p ? "," : "",
                pt->idx, pt->len, pt->wrap, pt->start, pt->end);
        emu_out_int_array("val", pt->val, PATTERN_LENGTH);
        emu_out("}");
    }
    emu_out("]}\n");
}

static void cmd_screen(void) {
    emu_out("{\"ok\":true,\"width\":%d,\"height\":%d,\"pixels\":\"", EMU_SCREEN_W,
            EMU_SCREEN_H);
    for (int y = 0; y < EMU_SCREEN_H; y++)
        for (int x = 0; x < EMU_SCREEN_W; x++) emu_out("%x", emu_screen[y][x]);
    emu_out("\"}\n");
}

static void cmd_screen_text(void) {
    char lines[8][64];
    emu_screen_text(lines);
    emu_out("{\"ok\":true,\"lines\":[");
    for (int i = 0; i < 8; i++) {
        if (i) emu_out(",");
        emu_out_json_string(lines[i]);
    }
    emu_out("]}\n");
}

////////////////////////////////////////////////////////////////////////////////
// input

// keys <hold_ms> <frame> [<frame> ...]: apply each 8-byte HID report in turn,
// advancing hold_ms after each
static void cmd_keys(char* args) {
    if (!emu_booted) return emu_reply_err("not booted");
    char* tok = strtok(args, " ");
    if (!tok) return emu_reply_err("usage: keys <hold_ms> <frame>...");
    long hold = emu_parse_ms(tok);
    if (hold < 0) return emu_reply_err("bad hold time %s", tok);
    while ((tok = strtok(NULL, " "))) {
        uint8_t frame[8];
        if (emu_hex_decode(tok, frame, 8) != 8) return emu_reply_err("bad frame %s", tok);
        hid_parse_frame(frame, 8);
        emu_advance(hold);
    }
    emu_reply_ok();
}

static void cmd_tr_in(int n, int v) {
    if (n < 1 || n > 8) return emu_reply_err("bad input");
    bool nv = v != 0;
    if (emu_gpio[n - 1] == nv) return emu_reply_ok();
    emu_gpio[n - 1] = nv;
    // handler_Trigger reads the pin level, so handle the event right away
    if (emu_booted) emu_interrupt_event(kEventTrigger, n - 1);
    emu_reply_ok();
}

static void cmd_button(const char* name, int pressed) {
    if (strcmp(name, "front")) return emu_reply_err("teletype buttons: front");
    bool level = !pressed;
    if (emu_gpio[EMU_PIN_NMI] == level) return emu_reply_ok();
    emu_gpio[EMU_PIN_NMI] = level;
    if (emu_booted) emu_interrupt_event(kEventFront, level);
    emu_reply_ok();
}

////////////////////////////////////////////////////////////////////////////////
// module interface

void module_init(void) {}

void module_before_boot(void) {
    ensure_flash();
}

void module_after_boot(void) {
    emu_post(kEventHidConnect, 0);
}

void module_nvram(void** ptr, size_t* size) {
    *ptr = &f;
    *size = sizeof(f);
}

void module_state_json(void) {
    emu_out(",\"mode\":\"%s\",\"tr_in\":[", emu_booted ? mode_name(emu_main_mode) : "off");
    for (int i = 0; i < 8; i++) emu_out(i ? ",%d" : "%d", emu_gpio[i]);
    emu_out("],\"buttons\":{\"front\":%d}", !emu_gpio[EMU_PIN_NMI]);
}

bool module_dispatch(const char* cmd, char* rest) {
    int a = 0, b = 0;
    char name[32];
    if (!strcmp(cmd, "keys"))
        cmd_keys(rest);
    else if (!strcmp(cmd, "tr_in") && sscanf(rest, "%d %d", &a, &b) == 2)
        cmd_tr_in(a, b);
    else if (!strcmp(cmd, "button") && sscanf(rest, "%31s %d", name, &a) == 2)
        cmd_button(name, a);
    else if (!strcmp(cmd, "screen"))
        cmd_screen();
    else if (!strcmp(cmd, "screen_text"))
        cmd_screen_text();
    else if (!strcmp(cmd, "vars"))
        cmd_vars();
    else if (!strcmp(cmd, "scene_load")) {
        char* hex = NULL;
        a = strtol(rest, &hex, 10);
        while (hex && *hex == ' ') hex++;
        cmd_scene_load(a, hex ? hex : "");
    }
    else if (!strcmp(cmd, "scene_select") && sscanf(rest, "%d", &a) == 1) {
        if (emu_booted) return emu_reply_err("scene_select must come before boot"), true;
        if (a < 0 || a >= SCENE_SLOTS) return emu_reply_err("bad slot"), true;
        ensure_flash();
        flash_update_last_saved_scene(a);
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "scene_dump"))
        cmd_scene_dump(*rest ? rest : "live");
    else if (!strcmp(cmd, "info")) {
        emu_out("{\"ok\":true,\"module\":\"teletype\",\"scene_slots\":%d,\"scripts\":%d,"
                "\"nvram_size\":%zu}\n",
                SCENE_SLOTS, EDITABLE_SCRIPT_COUNT, sizeof(f));
    }
    else
        return false;
    return true;
}
