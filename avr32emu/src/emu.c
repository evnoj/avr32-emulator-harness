#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "emu.h"

#define MAX_ADVANCE_MS 600000

void emu_out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}

void emu_out_hex(const uint8_t *data, size_t len)
{
    fputc('"', stdout);
    for (size_t i = 0; i < len; i++)
        fprintf(stdout, "%02x", data[i]);
    fputc('"', stdout);
}

void emu_reply_ok(void) { emu_out("{\"ok\":true}\n"); }

static void out_json_string(const char *s)
{
    fputc('"', stdout);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            fprintf(stdout, "\\%c", *s);
        else if ((unsigned char)*s < 0x20)
            fprintf(stdout, "\\u%04x", *s);
        else
            fputc(*s, stdout);
    }
    fputc('"', stdout);
}

void emu_reply_err(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    emu_out("{\"ok\":false,\"error\":");
    out_json_string(buf);
    emu_out("}\n");
}

int emu_hex_decode(const char *hex, uint8_t *dst, size_t max)
{
    size_t n = strlen(hex);
    if (n % 2 || n / 2 > max)
        return -1;
    for (size_t i = 0; i < n; i += 2) {
        char b[3] = { hex[i], hex[i + 1], 0 }, *end;
        dst[i / 2] = (uint8_t)strtoul(b, &end, 16);
        if (*end)
            return -1;
    }
    return (int)(n / 2);
}

static void run_cycles(struct emu *e, uint64_t cycles);
static int hook_event_next(struct cpu *c, void *ctx);
static int hook_event_post(struct cpu *c, void *ctx);

/* ---- i2c leader side ---------------------------------------------------------- */

static int i2c_write(void *ctx, uint8_t addr, const uint8_t *data, int len)
{
    struct emu *e = ctx;
    if (len >= 1)
        e->ii_last_cmd[addr & 0x7f] = data[0];
    emu_log(e, LOG_II_TX, addr, 0, data, (uint8_t)(len > LOG_DATA_MAX ? LOG_DATA_MAX : len));
    rackbus_tx(e, addr, data, len);
    return 0;
}

static int i2c_read(void *ctx, uint8_t addr, uint8_t *buf, int maxlen)
{
    struct emu *e = ctx;
    if (rackbus_active()) {
        /* followers in the rack answer with the length the firmware asked for;
         * the TWI model hands out what the firmware reads, so ask for plenty */
        int n = rackbus_rx(e, addr, buf, maxlen < 32 ? maxlen : 32);
        if (n > 0) {
            emu_log(e, LOG_II_RX, addr, 0, buf, (uint8_t)(n > LOG_DATA_MAX ? LOG_DATA_MAX : n));
            return n;
        }
    }
    for (int i = 0; i < e->nii_responses; i++) {
        struct ii_response *r = &e->ii_responses[i];
        if (r->addr == addr && r->cmd == e->ii_last_cmd[addr & 0x7f]) {
            int n = r->len < maxlen ? r->len : maxlen;
            memcpy(buf, r->data, (size_t)n);
            emu_log(e, LOG_II_RX, addr, 0, buf, (uint8_t)n);
            return n;
        }
    }
    /* nobody answered: the firmware keeps its zeroed buffer. Log the attempt
     * as the native harness does, with those zeros. */
    uint8_t zeros[LOG_DATA_MAX] = { 0 };
    uint32_t n = emu_read_var(e, "twi.c", "twi_rx_nb_bytes");   /* the ASF driver's request length */
    if (n == 0xffffffffu || n > LOG_DATA_MAX)
        n = 2;
    emu_log(e, LOG_II_RX, addr, 0, zeros, (uint8_t)n);
    return -1;
}

static void ii_set_response(struct emu *e, uint8_t addr, uint8_t cmd, const uint8_t *data, int len)
{
    struct ii_response *r = NULL;
    for (int i = 0; i < e->nii_responses; i++)
        if (e->ii_responses[i].addr == addr && e->ii_responses[i].cmd == cmd)
            r = &e->ii_responses[i];
    if (!r) {
        if (e->nii_responses == 64)
            return;
        r = &e->ii_responses[e->nii_responses++];
    }
    *r = (struct ii_response){ .addr = addr, .cmd = cmd, .len = (uint8_t)len };
    memcpy(r->data, data, (size_t)len);
}

/* runs the firmware until an injected follower transaction completes */
static bool run_slave_transaction(struct emu *e)
{
    uint64_t budget = e->soc->cpu->cycles + 2000000;
    while (!soc_twi_slave_done(e->soc) && e->soc->cpu->cycles < budget && !e->soc->cpu->stop)
        run_cycles(e, 1000);
    return soc_twi_slave_done(e->soc);
}

bool emu_follower_write(struct emu *e, uint8_t addr, const uint8_t *data, int len)
{
    return e->booted && soc_twi_slave_write(e->soc, addr, data, len) && run_slave_transaction(e);
}

bool emu_follower_read(struct emu *e, uint8_t addr, uint8_t *data, int len)
{
    if (!e->booted || !soc_twi_slave_read(e->soc, addr, len) || !run_slave_transaction(e))
        return false;
    int n = soc_twi_slave_data(e->soc, data, len);
    if (n < len)
        memset(data + n, 0, (size_t)(len - n));
    return true;
}

/* ---- construction --------------------------------------------------------- */

#define CALL_RETURN_ADDR (SCRATCH_BASE + SCRATCH_SIZE - 4)

static int call_return_hook(struct cpu *c, void *ctx) { c->stop = STOP_HOST; return HOOK_HANDLED; }


struct emu *emu_new(struct soc *soc, const char *elf_path, const struct board *board)
{
    struct emu *e = calloc(1, sizeof *e);
    e->soc = soc;
    e->board = board;
    e->log = calloc(LOG_CAP, sizeof *e->log);
    soc->i2c = (struct i2c_ops){ i2c_write, i2c_read, e };
    rackbus_init();
    if (elf_load(elf_path, soc->bus, &e->elf))
        return NULL;
    soc->elf = &e->elf;
    soc->board = board->soc_ops;
    soc->board_ctx = e;
    e->sym_event_next = elf_lookup(&e->elf, "event_next");
    e->sym_tcticks = elf_lookup(&e->elf, "tcTicks");
    cpu_add_hook(soc->cpu, CALL_RETURN_ADDR, call_return_hook, e);
    e->sym_putidx = elf_lookup_in(&e->elf, "events.c", "putIdx");
    e->sym_getidx = elf_lookup_in(&e->elf, "events.c", "getIdx");
    if (e->sym_event_next && e->sym_putidx)
        cpu_add_hook(soc->cpu, e->sym_event_next, hook_event_next, e);
    uint32_t post = elf_lookup(&e->elf, "event_post");
    if (post && e->sym_putidx)
        cpu_add_hook(soc->cpu, post, hook_event_post, e);
    /* stack region from the ELF: the linker's .stack output section */
    soc->cpu->probes.stack_limit = elf_lookup(&e->elf, "_stack");
    if (e->elf.debug_info.data && e->elf.debug_abbrev.data)
        e->dwarf = dwarf_load(e->elf.debug_info.data, e->elf.debug_info.len, e->elf.debug_abbrev.data,
                              e->elf.debug_abbrev.len, e->elf.debug_str.data, e->elf.debug_str.len);
    monome_dev_init(e);
    if (board->init)
        board->init(e);
    return e;
}

uint64_t emu_time_ms(struct emu *e)
{
    if (!e->sym_tcticks)
        return e->soc->cpu->cycles * 1000 / (e->soc->cpu_hz ? e->soc->cpu_hz : 1);
    uint8_t *p = bus_ptr(e->soc->bus, e->sym_tcticks, 8);
    if (!p)
        return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

void emu_log(struct emu *e, enum log_type type, uint8_t ch, uint16_t value, const uint8_t *data, uint8_t len)
{
    struct log_entry *le = &e->log[e->log_seq % LOG_CAP];
    *le = (struct log_entry){ .seq = e->log_seq, .t = emu_time_ms(e), .type = (uint8_t)type, .ch = ch, .value = value };
    if (data && len) {
        if (len > LOG_DATA_MAX)
            len = LOG_DATA_MAX;
        memcpy(le->data, data, len);
        le->len = len;
    }
    e->log_seq++;
    if (e->log_n < LOG_CAP)
        e->log_n++;
}

/* ---- injected calls ---------------------------------------------------------- */

uint32_t emu_call(struct emu *e, uint32_t fn, uint32_t r12, uint32_t r11, uint32_t r10)
{
    uint32_t args[3] = { r12, r11, r10 };
    return emu_call_n(e, fn, 3, args);
}

uint32_t emu_host_fn(struct emu *e, cpu_hook_fn fn, void *ctx)
{
    uint32_t addr = emu_scratch_alloc(e, 4);
    cpu_add_hook(e->soc->cpu, addr, fn, ctx);
    return addr;
}

void emu_init_runtime(struct emu *e)
{
    if (e->booted || e->runtime_ready)
        return;
    for (int i = 0; i < e->elf.nsegs; i++) {
        const struct elf_segment *sg = &e->elf.segs[i];
        if (sg->vaddr == sg->paddr || !sg->filesz)
            continue;
        uint8_t *src = bus_ptr(e->soc->bus, sg->paddr, sg->filesz), *dst = bus_ptr(e->soc->bus, sg->vaddr, sg->filesz);
        if (src && dst)
            memcpy(dst, src, sg->filesz);
    }
    e->soc->cpu->r[13] = SRAM_BASE + SRAM_SIZE;
    e->runtime_ready = true;
}

uint64_t emu_call_budget = 50000000;

uint32_t emu_call_n(struct emu *e, uint32_t fn, int nargs, const uint32_t *args)
{
    struct cpu *c = e->soc->cpu;
    struct cpu saved = *c;
    for (int i = 0; i < nargs && i < 5; i++)
        c->r[12 - i] = args[i];
    if (nargs > 5) {
        /* stack arguments: the sixth at sp[0] */
        c->r[13] -= 4u * (uint32_t)(nargs - 5);
        for (int i = 5; i < nargs; i++) {
            uint8_t *p = bus_ptr(e->soc->bus, c->r[13] + 4u * (uint32_t)(i - 5), 4);
            if (p) {
                p[0] = (uint8_t)(args[i] >> 24); p[1] = (uint8_t)(args[i] >> 16);
                p[2] = (uint8_t)(args[i] >> 8); p[3] = (uint8_t)args[i];
            }
        }
    }
    c->r[14] = CALL_RETURN_ADDR;
    c->r[15] = fn;
    c->pc_written = false;
    c->stop = STOP_NONE;
    uint64_t budget = c->cycles + emu_call_budget;
    while (!c->stop && c->cycles < budget)
        cpu_step(c);
    uint32_t result = c->r[12];
    if (c->stop != STOP_HOST)
        fprintf(stderr, "emu_call(%08x): %s\n", fn, c->stop ? c->stop_msg : "did not return");
    /* keep time and counters, restore everything else */
    uint64_t cycles = c->cycles, insns = c->insns;
    *c = saved;
    c->cycles = cycles;
    c->insns = insns;
    c->sysreg[SYSREG_COUNT] = (uint32_t)cycles;
    return result;
}

uint32_t emu_scratch_alloc(struct emu *e, uint32_t size)
{
    uint32_t a = SCRATCH_BASE + e->scratch_next;
    e->scratch_next += (size + 3) & ~3u;
    if (e->scratch_next > SCRATCH_SIZE - 16) {
        fprintf(stderr, "emu: out of scratch RAM\n");
        exit(1);
    }
    return a;
}

/* ---- running ---------------------------------------------------------------- */

static void run_cycles(struct emu *e, uint64_t cycles)
{
    struct soc *s = e->soc;
    uint64_t end = s->cpu->cycles + cycles;
    while (s->cpu->cycles < end && !s->cpu->stop) {
        if (s->cpu->cycles >= s->next_event)
            soc_run(s, 1);
        else
            soc_run(s, end - s->cpu->cycles < s->next_event - s->cpu->cycles ? end - s->cpu->cycles : s->next_event - s->cpu->cycles);
        if (e->stop_at_event_next && s->cpu->r[15] == e->sym_event_next)
            break;
    }
}

static void advance(struct emu *e, uint32_t ms, bool drive_bus)
{
    if (!drive_bus) {
        run_cycles(e, (uint64_t)ms * e->soc->cpu_hz / 1000);
        return;
    }
    for (uint32_t i = 0; i < ms && !e->soc->cpu->stop; i++) {
        rackbus_tick(e);
        run_cycles(e, e->soc->cpu_hz / 1000);
        rackbus_poll_addr(e);
    }
}

void emu_advance_ms(struct emu *e, uint32_t ms)
{
    advance(e, ms, rackbus_active());
}

static int hook_event_next(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    if (e->sym_putidx && e->sym_getidx)
        e->event_loop_idle = emu_read_guest32(e, e->sym_putidx) == emu_read_guest32(e, e->sym_getidx);
    /* longest main-loop iteration: how long the UI can stall */
    if (e->last_event_next_cycles && c->cycles - e->last_event_next_cycles > e->max_loop_cycles) {
        e->max_loop_cycles = c->cycles - e->last_event_next_cycles;
        e->max_loop_pc_hint = c->r[14];
    }
    e->last_event_next_cycles = c->cycles;
    e->event_next_calls++;
    return HOOK_CONTINUE;
}

/* u8 event_post(event_t *e): the queue holds MAX_EVENTS-1 entries */
static int hook_event_post(struct cpu *c, void *ctx)
{
    struct emu *e = ctx;
    e->event_posts++;
    if (e->sym_putidx && e->sym_getidx) {
        uint32_t put = emu_read_guest32(e, e->sym_putidx), get = emu_read_guest32(e, e->sym_getidx);
        if ((put + 1) % 40 == get) {
            uint8_t *ev = bus_ptr(e->soc->bus, c->r[12], 1);
            cpu_probe(c, PROBE_EVENT_DROP, 0, c->r[12], ev ? ev[0] : 0xff);
        }
    }
    return HOOK_CONTINUE;
}

bool emu_run_until_idle(struct emu *e, uint32_t max_ms)
{
    if (!e->sym_putidx)
        return false;
    e->event_loop_idle = false;
    uint64_t end = e->soc->cpu->cycles + (uint64_t)max_ms * e->soc->cpu_hz / 1000;
    while (!e->event_loop_idle && e->soc->cpu->cycles < end && !e->soc->cpu->stop)
        run_cycles(e, 500);
    if (getenv("EMU_MONOME_DEBUG"))   /* not a hot path */
        fprintf(stderr, "idle after %llu cycles (t=%llu)\n", (unsigned long long)(e->soc->cpu->cycles - (end - (uint64_t)max_ms * e->soc->cpu_hz / 1000)),
                (unsigned long long)emu_time_ms(e));
    return e->event_loop_idle;
}

bool emu_run_until(struct emu *e, bool (*pred)(void *ctx), void *ctx, uint32_t max_ms)
{
    for (uint32_t i = 0; i < max_ms && !e->soc->cpu->stop; i++) {
        if (pred(ctx))
            return true;
        run_cycles(e, e->soc->cpu_hz / 1000);
    }
    return pred(ctx);
}

bool emu_boot(struct emu *e, char *err, size_t errlen)
{
    if (e->board->before_boot)
        e->board->before_boot(e);
    if (!e->sym_event_next) {
        snprintf(err, errlen, "firmware has no event_next symbol");
        return false;
    }
    e->stop_at_event_next = true;
    /* the slow-clock phase before the PLL is up makes "cycles" a poor budget;
     * run in chunks until the main loop is reached */
    for (int i = 0; i < 200 && !e->soc->cpu->stop && e->soc->cpu->r[15] != e->sym_event_next; i++)
        run_cycles(e, 10000000);
    e->stop_at_event_next = false;
    if (e->soc->cpu->stop) {
        snprintf(err, errlen, "firmware stopped during boot: %s", e->soc->cpu->stop_msg);
        return false;
    }
    if (e->soc->cpu->r[15] != e->sym_event_next) {
        snprintf(err, errlen, "firmware did not reach its event loop");
        return false;
    }
    e->booted = true;
    if (e->board->after_boot)
        e->board->after_boot(e);
    return true;
}

uint32_t emu_read_var(struct emu *e, const char *file, const char *name)
{
    uint32_t addr = file ? elf_lookup_in(&e->elf, file, name) : elf_lookup(&e->elf, name);
    for (int i = 0; i < e->elf.nsyms; i++) {
        const struct elf_symbol *sy = &e->elf.syms[i];
        if (sy->addr != addr || strcmp(sy->name, name))
            continue;
        uint32_t size = sy->size ? sy->size : 1;
        if (size > 4) size = 4;
        uint8_t *p = bus_ptr(e->soc->bus, addr, size);
        if (!p) return 0xffffffffu;
        uint32_t v = 0;
        for (uint32_t k = 0; k < size; k++) v = v << 8 | p[k];
        return v;
    }
    return 0xffffffffu;
}

void emu_write_guest(struct emu *e, uint32_t addr, const void *src, size_t len)
{
    uint8_t *p = bus_ptr(e->soc->bus, addr, (uint32_t)len);
    if (p)
        memcpy(p, src, len);
}

void emu_write_guest32(struct emu *e, uint32_t addr, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    emu_write_guest(e, addr, b, 4);
}

uint32_t emu_read_guest32(struct emu *e, uint32_t addr)
{
    uint8_t *p = bus_ptr(e->soc->bus, addr, 4);
    return p ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3] : 0;
}

/* ---- typed memory access through DWARF ---------------------------------------- */

int64_t emu_read_scalar(struct emu *e, uint32_t addr, const struct dw_type *t)
{
    uint32_t size = t->size ? t->size : 1;
    if (size > 8) size = 8;
    uint8_t *p = bus_ptr(e->soc->bus, addr, size);
    if (!p)
        return 0;
    uint64_t v = 0;
    for (uint32_t i = 0; i < size; i++)
        v = v << 8 | p[i];
    if (t->is_signed && size < 8 && (v & ((uint64_t)1 << (size * 8 - 1))))
        v |= ~(uint64_t)0 << (size * 8);
    return (int64_t)v;
}

static void json_value(struct emu *e, uint32_t addr, const struct dw_type *t, int depth)
{
    switch (t->kind) {
    case DW_BASE: case DW_ENUM: case DW_POINTER: {
        int64_t v = emu_read_scalar(e, addr, t);
        if (t->is_bool) emu_out(v ? "1" : "0");
        else emu_out("%lld", (long long)v);
        return;
    }
    case DW_ARRAY:
        if (t->elem && t->elem->kind == DW_BASE && t->elem->size == 1 && !t->elem->is_bool && t->elem->name &&
            strstr(t->elem->name, "char")) {
            /* char arrays as strings */
            char s[256];
            uint32_t n = t->count < sizeof s - 1 ? t->count : sizeof s - 1;
            uint8_t *p = bus_ptr(e->soc->bus, addr, n);
            uint32_t len = 0;
            while (p && len < n && p[len]) len++;
            memcpy(s, p ? (char *)p : "", len);
            s[len] = 0;
            out_json_string(s);
            return;
        }
        emu_out("[");
        for (uint32_t i = 0; i < t->count && i < 4096; i++) {
            if (i) emu_out(",");
            json_value(e, addr + i * t->elem->size, t->elem, depth + 1);
        }
        emu_out("]");
        return;
    case DW_STRUCT: case DW_UNION:
        emu_out("{");
        for (int i = 0; i < t->nmembers; i++) {
            if (i) emu_out(",");
            emu_out("\"%s\":", t->members[i].name ? t->members[i].name : "?");
            json_value(e, addr + t->members[i].offset, t->members[i].type, depth + 1);
        }
        emu_out("}");
        return;
    default:
        emu_out("null");
    }
}

bool emu_json_var(struct emu *e, const char *expr)
{
    uint32_t addr;
    const struct dw_type *t;
    if (!e->dwarf || !dwarf_resolve(e->dwarf, expr, &addr, &t))
        return false;
    json_value(e, addr, t, 0);
    return true;
}

/* ---- commands --------------------------------------------------------------- */

static void cmd_state(struct emu *e)
{
    struct soc *s = e->soc;
    emu_out("{\"ok\":true,\"module\":\"%s\",\"t\":%" PRIu64 ",\"booted\":%s,", e->board->name, emu_time_ms(e),
            e->booted ? "true" : "false");
    emu_out("\"cv\":[%u,%u,%u,%u],\"tr\":[", e->dac[0], e->dac[1], e->dac[2], e->dac[3]);
    for (int i = 0; i < e->board->ntr; i++)
        emu_out(i ? ",%d" : "%d", soc_gpio_get_output(s, e->board->tr_pins[i]));
    emu_out("],\"adc\":[%u,%u,%u,%u],\"ii_addr\":%d,\"event_drops\":%u,\"log_seq\":%" PRIu64, e->adc[0], e->adc[1],
            e->adc[2], e->adc[3], soc_twi_slave_addr(s), 0, e->log_seq);
    monome_dev_state_json(e);
    emu_out(",\"cycles\":%" PRIu64 ",\"insns\":%" PRIu64 ",\"irqs\":%" PRIu64, s->cpu->cycles, s->cpu->insns,
            s->cpu->irqs_taken[0] + s->cpu->irqs_taken[1] + s->cpu->irqs_taken[2] + s->cpu->irqs_taken[3]);
    if (e->board->state_json)
        e->board->state_json(e);
    emu_out("}\n");
}

static const char *log_type_name(int t)
{
    switch (t) {
    case LOG_CV: return "cv";
    case LOG_TR: return "tr";
    case LOG_II_TX: return "ii_tx";
    case LOG_II_RX: return "ii_rx";
    }
    return "?";
}

static void cmd_log(struct emu *e, uint64_t since, int limit)
{
    uint64_t oldest = e->log_seq - e->log_n;
    if (since < oldest)
        since = oldest;
    emu_out("{\"ok\":true,\"entries\":[");
    int n = 0;
    uint64_t seq = since;
    for (; seq < e->log_seq && n < limit; seq++, n++) {
        const struct log_entry *le = &e->log[seq % LOG_CAP];
        emu_out("%s{\"seq\":%" PRIu64 ",\"t\":%" PRIu64 ",\"type\":\"%s\"", n ? "," : "", le->seq, le->t, log_type_name(le->type));
        if (le->type == LOG_CV || le->type == LOG_TR) {
            emu_out(",\"ch\":%u,\"value\":%u}", le->ch, le->value);
        } else {
            emu_out(",\"addr\":%u,\"data\":", le->ch);
            emu_out_hex(le->data, le->len);
            emu_out("}");
        }
    }
    emu_out("],\"next\":%" PRIu64 ",\"oldest\":%" PRIu64 "}\n", seq, oldest);
}

static void cmd_nvram(struct emu *e, const char *path, bool save)
{
    uint32_t addr, size;
    if (!e->board->nvram || !e->board->nvram(e, &addr, &size))
        return emu_reply_err("module has no nvram");
    uint8_t *p = bus_ptr(e->soc->bus, addr, size);
    if (!p)
        return emu_reply_err("nvram outside memory");
    FILE *fp = fopen(path, save ? "wb" : "rb");
    if (!fp)
        return emu_reply_err("cannot open %s", path);
    size_t n = save ? fwrite(p, 1, size, fp) : fread(p, 1, size, fp);
    fclose(fp);
    if (n != size)
        return emu_reply_err("nvram size mismatch: %zu != %u", n, size);
    if (!save)
        e->soc->bus->flash_gen++;
    emu_reply_ok();
}

static long parse_ms(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (end == s || v < 0 || v > MAX_ADVANCE_MS)
        return -1;
    while (*end == ' ')
        end++;
    if (*end && strcmp(end, "ms"))
        return -1;
    return v;
}

static void dispatch(struct emu *e, char *line)
{
    char *cmd = strtok(line, " ");
    char *rest = strtok(NULL, "");
    if (!cmd)
        return emu_reply_err("empty command");
    if (!rest)
        rest = "";
    int a = 0, b = 0;

    if (!strcmp(cmd, "boot")) {
        if (e->booted)
            return emu_reply_err("already booted");
        char err[256];
        if (!emu_boot(e, err, sizeof err))
            return emu_reply_err("%s", err);
        emu_reply_ok();
    } else if (!strcmp(cmd, "advance") || !strcmp(cmd, "follow")) {
        if (!e->booted)
            return emu_reply_err("not booted");
        long ms = parse_ms(rest);
        if (ms < 0)
            return emu_reply_err("usage: %s <0-%d>", cmd, MAX_ADVANCE_MS);
        /* follow: advanced by another emulator in the rack, so don't drive the bus */
        advance(e, (uint32_t)ms, cmd[0] == 'a' && rackbus_active());
        if (e->soc->cpu->stop)
            return emu_reply_err("firmware stopped: %s", e->soc->cpu->stop_msg);
        emu_reply_ok();
    } else if (!strcmp(cmd, "state")) {
        cmd_state(e);
    } else if (!strcmp(cmd, "log")) {
        unsigned long long since = 0;
        a = 100000;
        sscanf(rest, "%llu %d", &since, &a);
        cmd_log(e, since, a);
    } else if (!strcmp(cmd, "adc") && sscanf(rest, "%d %d", &a, &b) == 2) {
        if (a < 0 || a > 3 || b < 0 || b > 4095)
            return emu_reply_err("usage: adc <0-3> <0-4095>");
        e->adc[a] = (uint16_t)b;
        emu_reply_ok();
    } else if (!strcmp(cmd, "ii_response")) {
        unsigned addr, icmd;
        char hex[2 * LOG_DATA_MAX + 2] = "";
        uint8_t data[LOG_DATA_MAX];
        if (sscanf(rest, "%u %u %33s", &addr, &icmd, hex) < 2)
            return emu_reply_err("usage: ii_response <addr> <cmd> <hex>");
        int n = emu_hex_decode(hex, data, sizeof data);
        if (n < 0)
            return emu_reply_err("bad hex");
        ii_set_response(e, (uint8_t)addr, (uint8_t)icmd, data, n);
        emu_reply_ok();
    } else if (!strcmp(cmd, "ii_write")) {
        unsigned addr;
        char hex[2 * 64 + 2] = "";
        uint8_t data[64];
        if (sscanf(rest, "%u %129s", &addr, hex) < 1)
            return emu_reply_err("usage: ii_write <addr> <hex>");
        int n = emu_hex_decode(hex, data, sizeof data);
        if (n < 0)
            return emu_reply_err("bad hex");
        bool handled = n > 0 && emu_follower_write(e, (uint8_t)addr, data, n);
        emu_out("{\"ok\":true,\"handled\":%s}\n", handled ? "true" : "false");
    } else if (!strcmp(cmd, "ii_read")) {
        unsigned addr, len;
        uint8_t data[64];
        if (sscanf(rest, "%u %u", &addr, &len) != 2 || len > sizeof data || len == 0)
            return emu_reply_err("usage: ii_read <addr> <len>");
        bool handled = emu_follower_read(e, (uint8_t)addr, data, (int)len);
        emu_out("{\"ok\":true,\"handled\":%s,\"data\":", handled ? "true" : "false");
        emu_out_hex(data, handled ? len : 0);
        emu_out("}\n");
    } else if (!strcmp(cmd, "nvram_load")) {
        if (e->booted)
            return emu_reply_err("nvram_load must come before boot");
        cmd_nvram(e, rest, false);
    } else if (!strcmp(cmd, "nvram_save")) {
        cmd_nvram(e, rest, true);
    } else if (!strcmp(cmd, "bus") && sscanf(rest, "%d", &a) == 1) {
        if (!rackbus_set_active(e, a != 0))
            return emu_reply_err("no bus channel (fd 3)");
        emu_reply_ok();
    } else if (!strcmp(cmd, "quit")) {
        emu_reply_ok();
        fflush(stdout);
        exit(0);
    } else if (!strcmp(cmd, "sym") && *rest) {
        /* debugging: address, size and current bytes of a firmware symbol */
        emu_out("{\"ok\":true,\"symbols\":[");
        int n = 0;
        for (int i = 0; i < e->elf.nsyms; i++) {
            if (strcmp(e->elf.syms[i].name, rest))
                continue;
            const struct elf_symbol *sy = &e->elf.syms[i];
            uint32_t size = sy->size > 16 ? 16 : sy->size;
            uint8_t *p = bus_ptr(e->soc->bus, sy->addr, size ? size : 1);
            emu_out("%s{\"addr\":%u,\"size\":%u,\"file\":\"%s\",\"bytes\":", n++ ? "," : "", sy->addr, sy->size, sy->file ? sy->file : "");
            emu_out_hex(p ? p : (uint8_t *)"", p ? size : 0);
            emu_out("}");
        }
        emu_out("]}\n");
    } else if (!strcmp(cmd, "read") && *rest) {
        /* debugging: JSON value of a firmware variable, by DWARF type */
        if (!e->dwarf)
            return emu_reply_err("firmware has no DWARF 2 debug info");
        emu_out("{\"ok\":true,\"value\":");
        if (!emu_json_var(e, rest)) {
            emu_out("null}\n");
            return emu_reply_err("unknown variable or field: %s", rest);
        }
        emu_out("}\n");
    } else if (!strcmp(cmd, "type") && *rest) {
        /* debugging: layout of a struct type */
        const struct dw_type *t = e->dwarf ? dwarf_struct(e->dwarf, rest) : NULL;
        if (!t)
            return emu_reply_err("unknown type %s", rest);
        emu_out("{\"ok\":true,\"size\":%u,\"kind\":%d,\"members\":[", t->size, (int)t->kind);
        for (int i = 0; i < t->nmembers; i++)
            emu_out("%s{\"name\":\"%s\",\"offset\":%u,\"size\":%u,\"kind\":%d}", i ? "," : "",
                    t->members[i].name ? t->members[i].name : "?", t->members[i].offset, t->members[i].type->size,
                    (int)t->members[i].type->kind);
        emu_out("]}\n");
    } else if (!strcmp(cmd, "hello")) {
        emu_out("{\"ok\":true,\"backend\":\"avr32\",\"module\":\"%s\",\"protocol\":%d}\n", e->board->name, EMU_PROTOCOL);
    } else if (!strcmp(cmd, "probe") && sscanf(rest, "%d", &a) == 1) {
        e->soc->cpu->probes.enabled = a != 0;
        e->soc->cpu->probes.stack_min = 0xffffffffu;
        e->max_loop_cycles = 0;
        emu_reply_ok();
    } else if (!strcmp(cmd, "probes")) {
        struct probes *p = &e->soc->cpu->probes;
        static const char *const names[] = { "?", "exception", "null_access", "div_zero", "flash_write", "event_drop" };
        static const char *const excn[] = { [0x00] = "unrecoverable", [0x08] = "bus_error_data", [0x0c] = "bus_error_insn",
                                            [0x14] = "insn_address", [0x1c] = "breakpoint", [0x20] = "illegal_opcode",
                                            [0x24] = "unimplemented", [0x28] = "privilege", [0x30] = "coproc_absent",
                                            [0x34] = "data_address_read", [0x38] = "data_address_write" };
        char sym[96], sym2[96];
        uint32_t hz = e->soc->cpu_hz ? e->soc->cpu_hz : 1;
        emu_out("{\"ok\":true,\"enabled\":%s,\"stack_min\":%u,\"stack_limit\":%u,\"stack_free\":%d,"
                "\"stack_min_at\":\"%s\",\"max_irq_us\":%.1f,\"max_irq_return\":\"%s\",\"max_loop_ms\":%.2f,\"max_loop_caller\":\"%s\","
                "\"event_posts\":%" PRIu64 ",\"loop_iterations\":%" PRIu64 ",\"counts\":{",
                p->enabled ? "true" : "false", p->stack_min, p->stack_limit,
                p->stack_min == 0xffffffffu ? -1 : (int)p->stack_min - (int)p->stack_limit,
                soc_symbol(e->soc, p->stack_min_pc, sym, sizeof sym),
                p->max_irq_cycles * 1e6 / hz, soc_symbol(e->soc, p->max_irq_pc, sym, sizeof sym),
                e->max_loop_cycles * 1e3 / hz, soc_symbol(e->soc, e->max_loop_pc_hint, sym2, sizeof sym2), e->event_posts, e->event_next_calls);
        for (int k = 1; k <= 5; k++)
            if (k != PROBE_FLASH_WRITE)
                emu_out("%s\"%s\":%" PRIu64, k > 1 ? "," : "", names[k], p->total[k]);
        emu_out("},\"events\":[");
        for (int i = 0; i < p->nevents; i++) {
            struct probe_event *ev = &p->events[i];
            emu_out("%s{\"kind\":\"%s\"", i ? "," : "", names[ev->kind]);
            if (ev->kind == PROBE_EXCEPTION)
                emu_out(",\"exception\":\"%s\"", ev->exc < 0x40 && excn[ev->exc] ? excn[ev->exc] : "other");
            if (ev->kind == PROBE_NULL_ACCESS)
                emu_out(",\"access\":\"%s\"", ev->exc ? "write" : "read");
            emu_out(",\"pc\":%u,\"where\":\"%s\",\"addr\":%u,\"value\":%u,\"t_ms\":%.1f,\"count\":%u}", ev->pc,
                    soc_symbol(e->soc, ev->pc, sym, sizeof sym), ev->addr, ev->value, ev->cycles * 1e3 / hz, ev->count);
        }
        emu_out("]}\n");
    } else if (!strcmp(cmd, "cpu")) {
        cpu_dump(e->soc->cpu);
        emu_reply_ok();
    } else if (monome_dev_dispatch(e, cmd, rest)) {
    } else if (e->board->dispatch && e->board->dispatch(e, cmd, rest)) {
    } else {
        emu_reply_err("unknown command or bad arguments: %s", cmd);
    }
}

void emu_command_loop(struct emu *e, FILE *in)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, in)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = 0;
        if (n == 0)
            emu_reply_err("empty command");
        else
            dispatch(e, line);
        fflush(stdout);
    }
    free(line);
}
