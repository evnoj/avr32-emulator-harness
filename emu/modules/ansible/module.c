// ansible: grid/arc/midi/teletype-follower apps, 2 trigger inputs, 2 keys, a
// mode (front) button, 4 CV and 4 TR outputs. Presets in libavr32 JSON.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emu.h"

#include "events.h"
#include "json/serdes.h"

#include "ansible_preset_docdef.h"
#include "main.h"

const char* const emu_module_name = "ansible";
// B02-B05
const uint8_t emu_tr_out_pins[] = { 34, 35, 36, 37 };
const int emu_tr_out_count = 4;

#define PIN_LED0 32  // B00, B01: mode LEDs
#define PIN_LED1 33
#define PIN_KEY2 38  // B06, active low
#define PIN_KEY1 39  // B07, active low
#define PIN_IN1 40   // B08
#define PIN_IN2 41   // B09
#define PIN_NORMAL 42  // B10: low when a cable is patched into IN1

////////////////////////////////////////////////////////////////////////////////
// stubs for module code that isn't emulated (ansible_usb_disk.c)

void set_mode_usb_disk(void) {}
void usb_disk_exit(void) {}
void usb_disk_skip_apps(bool skip) {}
void usb_disk_select_app(ansible_mode_t mode) {}

////////////////////////////////////////////////////////////////////////////////
// presets

static emu_buf_t json_out;
static emu_buf_t json_in;

static void json_puts(const char* src, size_t len) {
    emu_buf_write(&json_out, src, len);
}

static size_t json_gets(char* dst, size_t len) {
    size_t n = json_in.len - json_in.pos;
    if (n > len) n = len;
    memcpy(dst, json_in.buf + json_in.pos, n);
    json_in.pos += n;
    return n;
}

static void json_copy(char* dst, const char* src, size_t len) {
    memcpy(dst, src, len);
}

static void cmd_preset_dump(void) {
    if (!emu_booted) return emu_reply_err("not booted");
    emu_buf_free(&json_out);
    json_write_result_t r = json_write(json_puts, (void*)&f, &ansible_preset_docdef);
    if (r != JSON_WRITE_OK) {
        emu_buf_free(&json_out);
        return emu_reply_err("json_write failed");
    }
    emu_out("{\"ok\":true,\"json\":");
    emu_out_hex(json_out.buf, json_out.len);
    emu_out("}\n");
    emu_buf_free(&json_out);
}

// Loads a preset file into flash, as the USB disk mode does. The caller should
// then save nvram and boot a new emulator from it.
static void cmd_preset_load(const char* hex) {
    if (!emu_booted) return emu_reply_err("boot first, to initialize flash");
    emu_buf_free(&json_in);
    json_in.cap = strlen(hex) / 2 + 1;
    json_in.buf = malloc(json_in.cap);
    int n = emu_hex_decode(hex, json_in.buf, json_in.cap);
    if (n < 0) {
        emu_buf_free(&json_in);
        return emu_reply_err("bad hex");
    }
    json_in.len = n;
    char textbuf[64];
    jsmntok_t tokbuf[12];
    json_read_result_t r = json_read(json_gets, json_copy, (void*)&f, &ansible_preset_docdef,
                                     textbuf, sizeof(textbuf), tokbuf, 12);
    emu_buf_free(&json_in);
    if (r != JSON_READ_OK) return emu_reply_err("json_read failed (%d)", r);
    flash_unfresh();
    emu_reply_ok();
}

////////////////////////////////////////////////////////////////////////////////
// input

static void cmd_tr_in(int n, int v) {
    if (n < 1 || n > 2) return emu_reply_err("ansible inputs: 1-2");
    int pin = n == 1 ? PIN_IN1 : PIN_IN2;
    bool nv = v != 0;
    if (emu_gpio[pin] == nv) return emu_reply_ok();
    emu_gpio[pin] = nv;
    // pin change interrupt, both edges
    if (emu_booted) emu_interrupt_event(kEventTr, nv + (n == 2 ? 2 : 0));
    emu_reply_ok();
}

// keys and the front button are polled every 50ms by the key timer
static void cmd_button(const char* name, int pressed) {
    int pin;
    if (!strcmp(name, "key1"))
        pin = PIN_KEY1;
    else if (!strcmp(name, "key2"))
        pin = PIN_KEY2;
    else if (!strcmp(name, "front") || !strcmp(name, "mode"))
        pin = EMU_PIN_NMI;
    else
        return emu_reply_err("ansible buttons: key1, key2, front");
    emu_gpio[pin] = !pressed;
    emu_reply_ok();
}

////////////////////////////////////////////////////////////////////////////////
// module interface

static const char* mode_name(ansible_mode_t m) {
    switch (m) {
        case mArcLevels: return "levels";
        case mArcCycles: return "cycles";
        case mGridKria: return "kria";
        case mGridMP: return "mp";
        case mGridES: return "es";
        case mMidiStandard: return "midi_standard";
        case mMidiArp: return "midi_arp";
        case mTT: return "tt";
        case mUsbDisk: return "usb_disk";
    }
    return "unknown";
}

static const char* connected_name(connected_t c) {
    switch (c) {
        case conNONE: return "none";
        case conARC: return "arc";
        case conGRID: return "grid";
        case conMIDI: return "midi";
        case conFLASH: return "flash";
    }
    return "unknown";
}

void module_init(void) {
    // active low inputs with pull-ups
    emu_gpio[PIN_KEY1] = 1;
    emu_gpio[PIN_KEY2] = 1;
    emu_gpio[PIN_NORMAL] = 1;
}

void module_before_boot(void) {}
void module_after_boot(void) {}

void module_nvram(void** ptr, size_t* size) {
    *ptr = (void*)&f;
    *size = sizeof(f);
}

void module_state_json(void) {
    emu_out(",\"mode\":\"%s\",\"connected\":\"%s\",\"tr_in\":[%d,%d],\"in1_patched\":%d,"
            "\"leds\":[%d,%d],\"buttons\":{\"key1\":%d,\"key2\":%d,\"front\":%d}",
            emu_booted ? mode_name(ansible_mode) : "off", connected_name(connected),
            emu_gpio[PIN_IN1], emu_gpio[PIN_IN2], !emu_gpio[PIN_NORMAL], emu_gpio[PIN_LED0],
            emu_gpio[PIN_LED1], !emu_gpio[PIN_KEY1], !emu_gpio[PIN_KEY2],
            !emu_gpio[EMU_PIN_NMI]);
}

bool module_dispatch(const char* cmd, char* rest) {
    int a = 0, b = 0;
    char name[32];
    if (!strcmp(cmd, "tr_in") && sscanf(rest, "%d %d", &a, &b) == 2)
        cmd_tr_in(a, b);
    else if (!strcmp(cmd, "button") && sscanf(rest, "%31s %d", name, &a) == 2)
        cmd_button(name, a);
    else if (!strcmp(cmd, "patch") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a != 1) return emu_reply_err("only IN1 has jack detection"), true;
        emu_gpio[PIN_NORMAL] = !b;
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "preset_dump"))
        cmd_preset_dump();
    else if (!strcmp(cmd, "preset_load"))
        cmd_preset_load(rest);
    else if (!strcmp(cmd, "info"))
        emu_out("{\"ok\":true,\"module\":\"ansible\",\"nvram_size\":%zu}\n", sizeof(f));
    else
        return false;
    return true;
}
