// avr32-emu: headless emulator core for libavr32 based monome modules.
//
// The firmware's own main() runs unmodified on a separate stack. It yields back
// to the emulator whenever it waits on an empty event queue (event_next is
// wrapped), so its real main loop handles every event. Time is virtual: each
// tick runs the 1ms timer interrupt (process_timers), then the main loop.
//
// Reads one command per line on stdin and writes one JSON object per line on
// stdout. See emu/README.md for the protocol.

#include <execinfo.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include <valgrind/callgrind.h>
#include <valgrind/valgrind.h>

#include "emu.h"

#include "events.h"
#include "timers.h"

bool emu_booted = false;

////////////////////////////////////////////////////////////////////////////////
// output helpers

void emu_out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}

void emu_out_json_string(const char* s) {
    emu_out("\"");
    for (; *s; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\')
            emu_out("\\%c", c);
        else if (c < 0x20 || c >= 0x7f)
            emu_out("\\u%04x", c);
        else
            emu_out("%c", c);
    }
    emu_out("\"");
}

void emu_out_hex(const uint8_t* data, size_t len) {
    emu_out("\"");
    for (size_t i = 0; i < len; i++) emu_out("%02x", data[i]);
    emu_out("\"");
}

void emu_out_int_array(const char* name, const int16_t* v, int n) {
    emu_out(",\"%s\":[", name);
    for (int i = 0; i < n; i++) emu_out(i ? ",%d" : "%d", v[i]);
    emu_out("]");
}

void emu_reply_ok(void) {
    emu_out("{\"ok\":true}\n");
}

void emu_reply_err(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    emu_out("{\"ok\":false,\"error\":");
    emu_out_json_string(buf);
    emu_out("}\n");
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int emu_hex_decode(const char* hex, uint8_t* dst, size_t max) {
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

long emu_parse_ms(const char* s) {
    char* end;
    long v = strtol(s, &end, 10);
    if (end == s || (*end && *end != ' ') || v < 0 || v > MAX_ADVANCE_MS) return -1;
    return v;
}

void emu_buf_write(emu_buf_t* b, const void* data, size_t len) {
    if (b->len + len > b->cap) {
        b->cap = (b->len + len) * 2 + 64;
        b->buf = realloc(b->buf, b->cap);
    }
    memcpy(b->buf + b->len, data, len);
    b->len += len;
}

void emu_buf_free(emu_buf_t* b) {
    free(b->buf);
    b->buf = NULL;
    b->len = b->cap = b->pos = 0;
}

////////////////////////////////////////////////////////////////////////////////
// firmware runner

#define FIRMWARE_STACK_SIZE (8 << 20)

// the firmware's main(), renamed by the build
extern int firmware_main(void);

static ucontext_t host_ctx, firmware_ctx;
static bool in_firmware = false;
static bool firmware_returned = false;

static void firmware_entry(void) {
    firmware_main();
    firmware_returned = true;
}

u8 __real_event_next(event_t* e);
u8 __wrap_event_next(event_t* e) {
    if (!in_firmware) return __real_event_next(e);
    while (!__real_event_next(e)) swapcontext(&firmware_ctx, &host_ctx);
    return 1;
}

void emu_run_firmware(void) {
    if (!emu_booted || firmware_returned || in_firmware) return;
    in_firmware = true;
    CALLGRIND_TOGGLE_COLLECT;
    swapcontext(&host_ctx, &firmware_ctx);
    CALLGRIND_TOGGLE_COLLECT;
    in_firmware = false;
}

static void start_firmware(void) {
    char* stack = malloc(FIRMWARE_STACK_SIZE);
    VALGRIND_STACK_REGISTER(stack, stack + FIRMWARE_STACK_SIZE);
    getcontext(&firmware_ctx);
    firmware_ctx.uc_stack.ss_sp = stack;
    firmware_ctx.uc_stack.ss_size = FIRMWARE_STACK_SIZE;
    firmware_ctx.uc_link = &host_ctx;
    makecontext(&firmware_ctx, firmware_entry, 0);
    emu_booted = true;
    emu_run_firmware();
}

////////////////////////////////////////////////////////////////////////////////
// time

// noinline: profiles use this as the root of timer interrupt work
__attribute__((noinline)) static void timer_interrupt(void) {
    // collection is already on during busy waits in firmware code
    if (!in_firmware) CALLGRIND_TOGGLE_COLLECT;
    process_timers();
    if (!in_firmware) CALLGRIND_TOGGLE_COLLECT;
}

static uint32_t delay_us_remainder = 0;

void emu_delay_us(uint32_t us) {
    delay_us_remainder += us;
    while (delay_us_remainder >= 1000) {
        delay_us_remainder -= 1000;
        if (emu_bus_active()) emu_bus_tick();
        tcTicks++;
        timer_interrupt();
    }
}

void emu_delay_ms(uint32_t ms) {
    emu_delay_us(ms * 1000);
}

static void tick(bool drive_bus) {
    if (drive_bus) emu_bus_tick();
    tcTicks++;
    timer_interrupt();
    emu_run_firmware();
}

static void advance(uint32_t ms, bool drive_bus) {
    for (uint32_t i = 0; i < ms; i++) tick(drive_bus);
}

void emu_advance(uint32_t ms) {
    advance(ms, emu_bus_active());
}

void emu_post(uint8_t type, int32_t data) {
    event_t e = { .type = type, .data = data };
    event_post(&e);
}

void emu_interrupt_event(uint8_t type, int32_t data) {
    emu_post(type, data);
    emu_run_firmware();
}

////////////////////////////////////////////////////////////////////////////////
// commands

static void cmd_boot(void) {
    if (emu_booted) return emu_reply_err("already booted");
    module_before_boot();
    start_firmware();
    if (firmware_returned) return emu_reply_err("firmware main() returned");
    module_after_boot();
    emu_run_firmware();
    // profiles report boot separately from what follows
    CALLGRIND_DUMP_STATS_AT("boot");
    emu_reply_ok();
}

static void cmd_state(void) {
    emu_out("{\"ok\":true,\"module\":\"%s\",\"t\":%llu,\"booted\":%s,", emu_module_name,
            (unsigned long long)tcTicks, emu_booted ? "true" : "false");
    emu_out("\"cv\":[%u,%u,%u,%u],\"tr\":[", emu_dac[0], emu_dac[1], emu_dac[2], emu_dac[3]);
    for (int i = 0; i < emu_tr_out_count; i++)
        emu_out(i ? ",%d" : "%d", emu_gpio[emu_tr_out_pins[i]]);
    emu_out("],\"adc\":[%u,%u,%u,%u],\"ii_addr\":%d,\"event_drops\":%u,\"log_seq\":%llu",
            emu_adc[0], emu_adc[1], emu_adc[2], emu_adc[3], emu_ii_follower_addr,
            emu_event_drops, (unsigned long long)emu_log_next_seq());
    monome_dev_state_json();
    module_state_json();
    emu_out("}\n");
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
    emu_out("{\"ok\":true,\"entries\":[");
    int n = 0;
    const emu_log_entry_t* e;
    for (e = emu_log_from(since); e && n < limit; e = emu_log_after(e), n++) {
        emu_out("%s{\"seq\":%llu,\"t\":%llu,\"type\":\"%s\"", n ? "," : "",
                (unsigned long long)e->seq, (unsigned long long)e->t,
                log_type_name(e->type));
        if (e->type == LOG_CV || e->type == LOG_TR)
            emu_out(",\"ch\":%u,\"value\":%u}", e->ch, e->value);
        else {
            emu_out(",\"addr\":%u,\"data\":", e->ch);
            emu_out_hex(e->data, e->len);
            emu_out("}");
        }
    }
    const emu_log_entry_t* oldest = emu_log_from(0);
    emu_out("],\"next\":%llu,\"oldest\":%llu}\n",
            (unsigned long long)(e ? e->seq : emu_log_next_seq()),
            (unsigned long long)(oldest ? oldest->seq : emu_log_next_seq()));
}

static void cmd_nvram_load(const char* path) {
    void* ptr;
    size_t size;
    module_nvram(&ptr, &size);
    FILE* fp = fopen(path, "rb");
    if (!fp) return emu_reply_err("cannot open %s", path);
    size_t n = fread(ptr, 1, size, fp);
    fclose(fp);
    if (n != size) return emu_reply_err("nvram size mismatch: %zu != %zu", n, size);
    emu_reply_ok();
}

static void cmd_nvram_save(const char* path) {
    void* ptr;
    size_t size;
    module_nvram(&ptr, &size);
    FILE* fp = fopen(path, "wb");
    if (!fp) return emu_reply_err("cannot open %s", path);
    fwrite(ptr, 1, size, fp);
    fclose(fp);
    emu_reply_ok();
}

static void cmd_ii_write(char* rest) {
    unsigned addr;
    char hex[2 * 64 + 2] = "";
    uint8_t data[64];
    if (sscanf(rest, "%u %129s", &addr, hex) < 1) return emu_reply_err("usage: ii_write <addr> <hex>");
    int n = emu_hex_decode(hex, data, sizeof(data));
    if (n < 0) return emu_reply_err("bad hex");
    bool handled = emu_ii_follower_write(addr, data, n);
    emu_out("{\"ok\":true,\"handled\":%s}\n", handled ? "true" : "false");
}

static void cmd_ii_read(char* rest) {
    unsigned addr, len;
    uint8_t data[64];
    if (sscanf(rest, "%u %u", &addr, &len) != 2 || len > sizeof(data))
        return emu_reply_err("usage: ii_read <addr> <len>");
    bool handled = emu_ii_follower_read(addr, data, len);
    emu_out("{\"ok\":true,\"handled\":%s,\"data\":", handled ? "true" : "false");
    emu_out_hex(data, len);
    emu_out("}\n");
}

static void dispatch(char* line) {
    char* cmd = strtok(line, " ");
    char* rest = strtok(NULL, "");
    if (!cmd) return emu_reply_err("empty command");
    if (!rest) rest = "";
    int a = 0, b = 0;

    if (!strcmp(cmd, "hello"))
        emu_out("{\"ok\":true,\"backend\":\"native\",\"module\":\"%s\",\"protocol\":%d}\n", emu_module_name, EMU_PROTOCOL);
    else if (!strcmp(cmd, "boot"))
        cmd_boot();
    else if (!strcmp(cmd, "advance") || !strcmp(cmd, "follow")) {
        if (!emu_booted) return emu_reply_err("not booted");
        long ms = emu_parse_ms(rest);
        if (ms < 0) return emu_reply_err("usage: %s <0-%d>", cmd, MAX_ADVANCE_MS);
        // follow: advanced by another emulator in the rack, so don't drive the bus
        advance(ms, cmd[0] == 'a' && emu_bus_active());
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "state"))
        cmd_state();
    else if (!strcmp(cmd, "log")) {
        unsigned long long since = 0;
        a = 100000;
        sscanf(rest, "%llu %d", &since, &a);
        cmd_log(since, a);
    }
    else if (!strcmp(cmd, "adc") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a < 0 || a > 3 || b < 0 || b > 4095)
            return emu_reply_err("usage: adc <0-3> <0-4095>");
        emu_adc[a] = b;
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "ii_response")) {
        unsigned addr, icmd;
        char hex[2 * EMU_LOG_DATA_MAX + 2] = "";
        uint8_t data[EMU_LOG_DATA_MAX];
        if (sscanf(rest, "%u %u %33s", &addr, &icmd, hex) < 2)
            return emu_reply_err("usage: ii_response <addr> <cmd> <hex>");
        int n = emu_hex_decode(hex, data, sizeof(data));
        if (n < 0) return emu_reply_err("bad hex");
        emu_ii_set_response(addr, icmd, data, n);
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "ii_write"))
        cmd_ii_write(rest);
    else if (!strcmp(cmd, "ii_read"))
        cmd_ii_read(rest);
    else if (!strcmp(cmd, "nvram_load")) {
        if (emu_booted) return emu_reply_err("nvram_load must come before boot");
        cmd_nvram_load(rest);
    }
    else if (!strcmp(cmd, "nvram_save"))
        cmd_nvram_save(rest);
    else if (!strcmp(cmd, "bus") && sscanf(rest, "%d", &a) == 1) {
        if (!emu_bus_set_active(a)) return emu_reply_err("no bus channel (fd 3)");
        emu_reply_ok();
    }
    else if (!strcmp(cmd, "quit")) {
        emu_reply_ok();
        fflush(stdout);
        exit(0);
    }
    else if (monome_dev_dispatch(cmd, rest) || module_dispatch(cmd, rest)) {
    }
    else
        emu_reply_err("unknown command or bad arguments: %s", cmd);
}

void emu_command_line(char* line) {
    dispatch(line);
    fflush(stdout);
}

// x86 traps on integer division by zero; AVR32 doesn't. Report where it happened,
// since it's a firmware bug that the hardware hides.
static void on_sigfpe(int sig) {
    static const char msg[] = "emulator: SIGFPE (integer division by zero?) at:\n";
    write(2, msg, sizeof(msg) - 1);
    void* frames[32];
    int n = backtrace(frames, 32);
    backtrace_symbols_fd(frames, n, 2);
    _exit(3);
}

int main(int argc, char** argv) {
    signal(SIGFPE, on_sigfpe);
    // firmware never seeds rand(), so fix the sequence regardless of libc
    srand(1);
    emu_gpio[EMU_PIN_NMI] = 1;
    emu_bus_init();
    module_init();

    char* line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n == 0)
            emu_reply_err("empty command");
        else
            dispatch(line);
        fflush(stdout);
    }
    return 0;
}
