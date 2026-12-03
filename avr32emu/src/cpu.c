#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu.h"

#define F(i) (in->f[i])
#define R(i) (c->r[in->f[i]])
#define SF(i) (in->sf[i])

static const char *const cond_names[16] = {
    "eq", "ne", "hs", "lo", "ge", "lt", "mi", "pl", "ls", "gt", "le", "hi", "vs", "vc", "qs", "al",
};

const char *cpu_cond_name(int cond) { return cond_names[cond & 15]; }

struct cpu *cpu_new(struct bus *bus)
{
    struct cpu *c = calloc(1, sizeof *c);
    c->bus = bus;
    c->icache = calloc(FLASH_SIZE / 2, sizeof *c->icache);
    for (uint32_t i = 0; i < FLASH_SIZE / 2; i++)
        c->icache[i].opc = 0xffff;
    decode_init();
    cpu_reset(c);
    return c;
}

void cpu_reset(struct cpu *c)
{
    memset(c->r, 0, sizeof c->r);
    memset(c->sysreg, 0, sizeof c->sysreg);
    /* supervisor mode, global interrupt and exception masks set; ASF only ever
     * clears GM, so the per-level masks must start clear */
    c->sr = SR_GM | SR_EM | (MODE_SUP << SR_M_SHIFT);
    c->r[15] = FLASH_BASE;
    c->sp_app = c->sp_sys = 0;
    c->sleeping = false;
    c->stop = STOP_NONE;
    c->cycles = c->insns = 0;
    /* CONFIG0: AVR32A, UC3 core; firmware doesn't inspect it today */
    c->sysreg[SYSREG_CONFIG0] = 0x00000001;
    c->probes.stack_min = 0xffffffffu;
}

static void stop(struct cpu *c, enum cpu_stop why, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->stop_msg, sizeof c->stop_msg, fmt, ap);
    va_end(ap);
    c->stop = why;
}

/* ---- flags ---------------------------------------------------------- */

static inline void setf(struct cpu *c, uint32_t mask, bool on)
{
    if (on) c->sr |= mask;
    else c->sr &= ~mask;
}

static inline void flags_nz(struct cpu *c, uint32_t res)
{
    setf(c, SR_N, res >> 31);
    setf(c, SR_Z, res == 0);
}

/* bfextu/bfexts/bfins and the casts: N, Z and C = RES[31] */
static inline void flags_nzc31(struct cpu *c, uint32_t res)
{
    flags_nz(c, res);
    setf(c, SR_C, res >> 31);
}

static inline void flags_add(struct cpu *c, uint32_t a, uint32_t b, uint32_t res)
{
    setf(c, SR_C, res < a);
    setf(c, SR_V, ((a ^ res) & (b ^ res)) >> 31);
    flags_nz(c, res);
}

/* res = a - b: C is the borrow */
static inline void flags_sub(struct cpu *c, uint32_t a, uint32_t b, uint32_t res)
{
    setf(c, SR_C, a < b);
    setf(c, SR_V, ((a ^ b) & (a ^ res)) >> 31);
    flags_nz(c, res);
}

static inline void flags_sub_width(struct cpu *c, uint32_t a, uint32_t b, int bits)
{
    uint32_t mask = bits == 32 ? ~0u : (1u << bits) - 1;
    a &= mask;
    b &= mask;
    uint32_t res = (a - b) & mask;
    uint32_t sign = 1u << (bits - 1);
    setf(c, SR_C, a < b);
    setf(c, SR_V, ((a ^ b) & (a ^ res)) & sign);
    setf(c, SR_N, res & sign);
    setf(c, SR_Z, res == 0);
}

static bool cond_true(uint32_t sr, int cond)
{
    bool C = sr & SR_C, Z = sr & SR_Z, N = sr & SR_N, V = sr & SR_V, Q = sr & SR_Q;
    switch (cond & 15) {
    case 0: return Z;
    case 1: return !Z;
    case 2: return !C;
    case 3: return C;
    case 4: return N == V;
    case 5: return N != V;
    case 6: return N;
    case 7: return !N;
    case 8: return C || Z;
    case 9: return !Z && N == V;
    case 10: return Z || N != V;
    case 11: return !C && !Z;
    case 12: return V;
    case 13: return !V;
    case 14: return Q;
    default: return true;
    }
}

/* ---- memory ---------------------------------------------------------- */

static inline int mode(struct cpu *c) { return (c->sr & SR_M_MASK) >> SR_M_SHIFT; }

static bool load(struct cpu *c, uint32_t addr, int size, uint32_t *val)
{
    if (addr < 4 && c->probes.enabled)
        cpu_probe(c, PROBE_NULL_ACCESS, 0, addr, 0);
    if (addr & (size - 1)) {
        cpu_raise_exception(c, EXC_DATA_ADDR_READ, c->pc);
        return false;
    }
    c->bus->fault = false;
    *val = bus_read(c->bus, addr, size);
    if (c->bus->fault) {
        c->sysreg[SYSREG_BEAR] = addr;
        cpu_raise_exception(c, EXC_BUS_ERROR_DATA, c->pc);
        return false;
    }
    if (addr - FLASH_BASE < FLASH_SIZE)
        c->cycles++;   /* flash wait state at 60 MHz */
    return true;
}

static bool store(struct cpu *c, uint32_t addr, int size, uint32_t val)
{
    if (c->probes.enabled) {
        if (addr < 4)
            cpu_probe(c, PROBE_NULL_ACCESS, 1, addr, val);
    }
    if (addr & (size - 1)) {
        cpu_raise_exception(c, EXC_DATA_ADDR_WRITE, c->pc);
        return false;
    }
    c->bus->fault = false;
    bus_write(c->bus, addr, val, size);
    if (c->bus->fault) {
        c->sysreg[SYSREG_BEAR] = addr;
        cpu_raise_exception(c, EXC_BUS_ERROR_DATA, c->pc);
        return false;
    }
    return true;
}

static inline void wr(struct cpu *c, int r, uint32_t v)
{
    c->r[r] = v;
    if (r == 15) {
        c->pc_written = true;
        c->cycles += 2;   /* pipeline flush */
        if (v - FLASH_BASE < FLASH_SIZE)
            c->cycles++;
    }
}

static inline void jump(struct cpu *c, uint32_t target)
{
    c->r[15] = target;
    c->pc_written = true;
    if (target - FLASH_BASE < FLASH_SIZE)
        c->cycles++;
}

/* ---- events ---------------------------------------------------------- */

static void set_mode(struct cpu *c, int new_mode)
{
    int old = mode(c);
    if (old == MODE_APP && new_mode != MODE_APP) {
        c->sp_app = c->r[13];
        c->r[13] = c->sp_sys;
    } else if (old != MODE_APP && new_mode == MODE_APP) {
        c->sp_sys = c->r[13];
        c->r[13] = c->sp_app;
    }
    c->sr = (c->sr & ~SR_M_MASK) | ((uint32_t)new_mode << SR_M_SHIFT);
}

/* AVR32A event entry. Interrupts push R8-R12, LR, PC and SR on the system
 * stack (SR ends up at sp[0]); exceptions and NMI push only PC and SR. */
static void enter_event(struct cpu *c, uint32_t target, uint32_t ret_pc, int new_mode, uint32_t mask_bits)
{
    uint32_t saved_sr = c->sr;
    bool irq = new_mode >= MODE_INT0 && new_mode <= MODE_INT3;
    int nwords = irq ? 8 : 2;
    set_mode(c, new_mode);
    uint32_t sp = c->r[13] - 4u * (uint32_t)nwords;
    uint8_t *p = bus_ptr(c->bus, sp, 4u * (uint32_t)nwords);
    if (!p) {
        stop(c, STOP_DOUBLE_FAULT, "event entry with system stack outside RAM (sp=%08x)", sp);
        return;
    }
    const uint32_t frame[8] = { saved_sr, ret_pc, c->r[14], c->r[12], c->r[11], c->r[10], c->r[9], c->r[8] };
    for (int i = 0; i < nwords; i++) {
        p[i * 4] = (uint8_t)(frame[i] >> 24);
        p[i * 4 + 1] = (uint8_t)(frame[i] >> 16);
        p[i * 4 + 2] = (uint8_t)(frame[i] >> 8);
        p[i * 4 + 3] = (uint8_t)frame[i];
    }
    c->r[13] = sp;
    c->sr |= mask_bits;
    c->sleeping = false;
    jump(c, target);
    c->cycles += (uint64_t)nwords + 2;
}

static void do_rete(struct cpu *c)
{
    int cur = mode(c);
    bool irq = cur >= MODE_INT0 && cur <= MODE_INT3;
    int nwords = irq ? 8 : 2;
    uint32_t sp = c->r[13];
    uint8_t *p = bus_ptr(c->bus, sp, 4u * (uint32_t)nwords);
    if (!p) {
        stop(c, STOP_DOUBLE_FAULT, "rete with system stack outside RAM (sp=%08x)", sp);
        return;
    }
    uint32_t frame[8] = { 0 };
    for (int i = 0; i < nwords; i++)
        frame[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    c->r[13] = sp + 4u * (uint32_t)nwords;
    if (irq) {
        c->r[14] = frame[2];
        c->r[12] = frame[3];
        c->r[11] = frame[4];
        c->r[10] = frame[5];
        c->r[9] = frame[6];
        c->r[8] = frame[7];
    }
    uint32_t new_sr = frame[0] & ~SR_L;
    int new_mode = (new_sr & SR_M_MASK) >> SR_M_SHIFT;
    if (irq && new_mode < MODE_INT0 && c->probes.irq_entered) {
        uint64_t dur = c->cycles - c->probes.irq_entered;
        if (dur > c->probes.max_irq_cycles) {
            c->probes.max_irq_cycles = dur;
            c->probes.max_irq_pc = frame[1];
        }
        c->probes.irq_entered = 0;
    }
    set_mode(c, new_mode);
    c->sr = new_sr;
    jump(c, frame[1]);
    c->cycles += irq ? 10 : 3;   /* rete: 12 / 5 cycles */
}

void cpu_probe(struct cpu *c, enum probe_kind kind, uint8_t exc, uint32_t addr, uint32_t value)
{
    struct probes *p = &c->probes;
    p->total[kind]++;
    for (int i = 0; i < p->nevents; i++)
        if (p->events[i].kind == kind && p->events[i].pc == c->pc && p->events[i].exc == exc) {
            p->events[i].count++;
            return;
        }
    if (p->nevents < PROBE_MAX_EVENTS)
        p->events[p->nevents++] = (struct probe_event){ (uint8_t)kind, exc, c->pc, addr, value, c->cycles, 1 };
}

void cpu_raise_exception(struct cpu *c, enum exc e, uint32_t return_pc)
{
    if (c->probes.enabled && c->probes.total[PROBE_EXCEPTION] < 2000) {
        /* on hardware this is a freeze (the firmware's handlers spin); record
         * it and step over the instruction so the hunt can continue; an
         * exception storm means the firmware is lost and gets the normal stop */
        cpu_probe(c, PROBE_EXCEPTION, (uint8_t)e, c->sysreg[SYSREG_BEAR], 0);
        c->pc_written = true;
        c->r[15] = c->pc + 2;   /* corrected to the real size by the caller's fetch */
        c->probe_skip = true;
        return;
    }
    if (c->sr & SR_EM) {
        stop(c, STOP_DOUBLE_FAULT, "exception 0x%02x at pc=%08x while exceptions masked (BEAR=%08x)", e, return_pc,
             c->sysreg[SYSREG_BEAR]);
        return;
    }
    c->sysreg[SYSREG_ECR] = (uint32_t)e >> 2;
    c->exceptions_taken++;
    enter_event(c, c->sysreg[SYSREG_EVBA] + (uint32_t)e, return_pc, MODE_EXC, SR_EM | SR_GM);
}

static void take_interrupt(struct cpu *c, int level, uint32_t autovector)
{
    uint32_t masks = 0;
    for (int i = 0; i <= level; i++)
        masks |= SR_I0M << i;
    c->irqs_taken[level]++;
    if (!c->probes.irq_entered)
        c->probes.irq_entered = c->cycles;
    enter_event(c, c->sysreg[SYSREG_EVBA] + autovector, c->r[15], MODE_INT0 + level, masks);
}

/* ---- helpers for instruction groups ----------------------------------- */

static inline uint32_t retval(struct cpu *c, uint32_t field)
{
    if (field < 13) return c->r[field];
    if (field == 13) return 0;
    if (field == 14) return 0xffffffffu;
    return 1;
}

static inline uint32_t bpart(uint32_t v, int part)
{
    return (v >> (8 * part)) & 0xff;
}

static inline uint32_t hpart(uint32_t v, int top)
{
    return top ? v >> 16 : v & 0xffff;
}

static inline int32_t sext(uint32_t v, int bits)
{
    uint32_t sh = 32 - (uint32_t)bits;
    return (int32_t)(v << sh) >> sh;
}

static void shift_flags(struct cpu *c, uint32_t res, int carry_bit)
{
    flags_nz(c, res);
    setf(c, SR_C, carry_bit);   /* a shift by 0 clears C */
}

static uint32_t do_lsl(struct cpu *c, uint32_t v, uint32_t sa)
{
    sa &= 31;
    uint32_t res = v << sa;
    shift_flags(c, res, sa ? (v >> (32 - sa)) & 1 : 0);
    return res;
}

static uint32_t do_lsr(struct cpu *c, uint32_t v, uint32_t sa)
{
    sa &= 31;
    uint32_t res = v >> sa;
    shift_flags(c, res, sa ? (v >> (sa - 1)) & 1 : 0);
    return res;
}

static uint32_t do_asr(struct cpu *c, uint32_t v, uint32_t sa)
{
    sa &= 31;
    uint32_t res = (uint32_t)((int32_t)v >> sa);
    shift_flags(c, res, sa ? (v >> (sa - 1)) & 1 : 0);
    return res;
}

/* Signed saturation of a 64-bit value to `bits` bits (bits == 0 → 32). */
static int64_t sat_signed(struct cpu *c, int64_t v, int bits)
{
    if (bits == 0) bits = 32;
    int64_t hi = ((int64_t)1 << (bits - 1)) - 1, lo = -((int64_t)1 << (bits - 1));
    if (v > hi) { c->sr |= SR_Q; return hi; }
    if (v < lo) { c->sr |= SR_Q; return lo; }
    return v;
}

static int64_t sat_unsigned(struct cpu *c, int64_t v, int bits)
{
    if (bits == 0) bits = 32;
    int64_t hi = ((int64_t)1 << bits) - 1;
    if (v > hi) { c->sr |= SR_Q; return hi; }
    if (v < 0) { c->sr |= SR_Q; return 0; }
    return v;
}

/* Returns set Z and N from R12 so callers can branch on the result directly. */
static inline void flags_return(struct cpu *c)
{
    /* "flags are set as the result of CP R12, 0" */
    setf(c, SR_Z, c->r[12] == 0);
    setf(c, SR_N, c->r[12] >> 31);
    setf(c, SR_C, false);
    setf(c, SR_V, false);
}

/* ldm/popm style multi-register load: the highest register comes from the
 * lowest address (PC, LR, SP, R12, R11 ... R0 in ascending memory) */
static bool load_regs(struct cpu *c, uint32_t *addr, uint32_t mask, int from, int to)
{
    for (int i = to; i >= from; i--) {
        if (!(mask & (1u << i)))
            continue;
        uint32_t v;
        if (!load(c, *addr, 4, &v))
            return false;
        *addr += 4;
        wr(c, i, v);
        c->cycles++;
    }
    return true;
}

/* pushm / stm --Rp: R0 is pushed first, so it lands at the highest address */
static bool store_regs_desc(struct cpu *c, uint32_t *addr, uint32_t mask)
{
    for (int i = 0; i < 16; i++) {
        if (!(mask & (1u << i)))
            continue;
        *addr -= 4;
        if (!store(c, *addr, 4, c->r[i]))
            return false;
        c->cycles++;
    }
    return true;
}

static uint32_t reglist8_to16(uint32_t m8)
{
    uint32_t m = 0;
    if (m8 & 0x01) m |= 0x000f;
    if (m8 & 0x02) m |= 0x00f0;
    if (m8 & 0x04) m |= 0x0300;
    if (m8 & 0x08) m |= 0x0400;
    if (m8 & 0x10) m |= 0x0800;
    if (m8 & 0x20) m |= 0x1000;
    if (m8 & 0x40) m |= 0x4000;
    if (m8 & 0x80) m |= 0x8000;
    return m;
}

static uint32_t read_sysreg(struct cpu *c, uint32_t n)
{
    if (n == SYSREG_SR) return c->sr;
    if (n < SYSREG__COUNT) return c->sysreg[n];
    return 0;
}

static void write_sysreg(struct cpu *c, uint32_t n, uint32_t v)
{
    if (n == SYSREG_SR) {
        int new_mode = (v & SR_M_MASK) >> SR_M_SHIFT;
        set_mode(c, new_mode);
        c->sr = v;
        return;
    }
    if (n < SYSREG__COUNT)
        c->sysreg[n] = v;
}

/* ---- execute --------------------------------------------------------- */

#define LOAD(addr, size, dst) do { if (!load(c, (addr), (size), &(dst))) return; } while (0)
#define STORE(addr, size, val) do { if (!store(c, (addr), (size), (val))) return; } while (0)

static void exec_load(struct cpu *c, uint32_t addr, int size, bool sign, int rd)
{
    uint32_t v;
    if (!load(c, addr, size, &v))
        return;
    if (sign)
        v = (uint32_t)sext(v, size * 8);
    wr(c, rd, v);
}

static void exec_ld_d(struct cpu *c, uint32_t addr, int rd)
{
    uint32_t hi, lo;
    rd &= 14;
    c->cycles++;
    if (!load(c, addr, 4, &hi) || !load(c, addr + 4, 4, &lo))
        return;
    wr(c, rd + 1, hi);
    wr(c, rd, lo);
}

static void exec_st_d(struct cpu *c, uint32_t addr, int rs)
{
    rs &= 14;
    c->cycles++;
    if (!store(c, addr, 4, c->r[rs + 1]))
        return;
    store(c, addr + 4, 4, c->r[rs]);
}

static void execute(struct cpu *c, const struct insn *in)
{
    uint32_t pc = c->pc;
    int opc = in->opc;
    uint32_t t;

    switch (opc) {
    /* -- arithmetic -- */
    case OPC_ABS: {
        int32_t v = (int32_t)R(0);
        R(0) = v < 0 ? (uint32_t)-v : (uint32_t)v;
        setf(c, SR_Z, R(0) == 0);
        return;
    }
    case OPC_ACR: {
        uint32_t a = R(0), cin = c->sr & SR_C, res = a + cin;
        setf(c, SR_C, res < a);
        setf(c, SR_V, ((a ^ res) & (cin ^ res)) >> 31);
        setf(c, SR_N, res >> 31);
        setf(c, SR_Z, res == 0 && (c->sr & SR_Z));
        R(0) = res;
        return;
    }
    case OPC_SCR: {
        uint32_t a = R(0), cin = c->sr & SR_C, res = a - cin;
        setf(c, SR_C, a < cin);
        setf(c, SR_V, ((a ^ cin) & (a ^ res)) >> 31);
        setf(c, SR_N, res >> 31);
        setf(c, SR_Z, res == 0 && (c->sr & SR_Z));
        R(0) = res;
        return;
    }
    case OPC_ADC: {
        uint32_t a = R(1), b = R(2), cin = c->sr & SR_C;
        uint64_t wide = (uint64_t)a + b + cin;
        uint32_t res = (uint32_t)wide;
        setf(c, SR_C, wide >> 32);
        setf(c, SR_V, ((a ^ res) & (b ^ res)) >> 31);
        setf(c, SR_N, res >> 31);
        setf(c, SR_Z, res == 0 && (c->sr & SR_Z));
        R(0) = res;
        return;
    }
    case OPC_SBC: {
        uint32_t a = R(1), b = R(2), cin = c->sr & SR_C;
        uint64_t wide = (uint64_t)a - b - cin;
        uint32_t res = (uint32_t)wide;
        setf(c, SR_C, (wide >> 32) & 1);
        setf(c, SR_V, ((a ^ b) & (a ^ res)) >> 31);
        setf(c, SR_N, res >> 31);
        setf(c, SR_Z, res == 0 && (c->sr & SR_Z));
        R(0) = res;
        return;
    }
    case OPC_ADD1: {
        uint32_t a = R(0), b = R(1), res = a + b;
        flags_add(c, a, b, res);
        R(0) = res;
        return;
    }
    case OPC_ADD2: {
        uint32_t a = R(1), b = R(2) << F(3), res = a + b;
        flags_add(c, a, b, res);
        wr(c, F(0), res);
        return;
    }
    case OPC_ADDABS: {
        int32_t v = (int32_t)R(2);
        uint32_t a = R(1), b = v < 0 ? (uint32_t)-v : (uint32_t)v, res = a + b;
        flags_add(c, a, b, res);
        wr(c, F(0), res);
        return;
    }
    case OPC_SUB1: {
        uint32_t a = R(0), b = R(1), res = a - b;
        flags_sub(c, a, b, res);
        R(0) = res;
        return;
    }
    case OPC_SUB2: {
        uint32_t a = R(1), b = R(2) << F(3), res = a - b;
        flags_sub(c, a, b, res);
        wr(c, F(0), res);
        return;
    }
    case OPC_SUB5: {
        uint32_t a = R(1), b = (uint32_t)SF(2), res = a - b;
        flags_sub(c, a, b, res);
        wr(c, F(0), res);
        return;
    }
    case OPC_SUB3_SP: {
        uint32_t a = c->r[13], b = (uint32_t)SF(1) << 2, res = a - b;
        flags_sub(c, a, b, res);
        c->r[13] = res;
        return;
    }
    case OPC_SUB3:
    case OPC_SUB4: {
        uint32_t a = R(0), b = (uint32_t)SF(1), res = a - b;
        flags_sub(c, a, b, res);
        wr(c, F(0), res);
        return;
    }
    case OPC_RSUB1: {
        uint32_t a = R(1), b = R(0), res = a - b;
        flags_sub(c, a, b, res);
        R(0) = res;
        return;
    }
    case OPC_RSUB2: {
        uint32_t a = (uint32_t)SF(2), b = R(1), res = a - b;
        flags_sub(c, a, b, res);
        wr(c, F(0), res);
        return;
    }
    case OPC_NEG: {
        uint32_t b = R(0), res = 0 - b;
        flags_sub(c, 0, b, res);
        R(0) = res;
        return;
    }
    case OPC_CP_W1: flags_sub_width(c, R(0), R(1), 32); return;
    case OPC_CP_W2:
    case OPC_CP_W3: flags_sub_width(c, R(0), (uint32_t)SF(1), 32); return;
    case OPC_CP_B: flags_sub_width(c, R(0), R(1), 8); return;
    case OPC_CP_H: flags_sub_width(c, R(0), R(1), 16); return;
    case OPC_CPC1:
    case OPC_CPC2: {
        uint32_t a = R(0), b = opc == OPC_CPC1 ? R(1) : 0, cin = c->sr & SR_C;
        uint64_t wide = (uint64_t)a - b - cin;
        uint32_t res = (uint32_t)wide;
        setf(c, SR_C, (wide >> 32) & 1);
        setf(c, SR_V, ((a ^ b) & (a ^ res)) >> 31);
        setf(c, SR_N, res >> 31);
        setf(c, SR_Z, res == 0 && (c->sr & SR_Z));
        return;
    }
    case OPC_MAX: wr(c, F(0), (int32_t)R(1) > (int32_t)R(2) ? R(1) : R(2)); return;
    case OPC_MIN: wr(c, F(0), (int32_t)R(1) < (int32_t)R(2) ? R(1) : R(2)); return;
    case OPC_SATSUB_W1:
    case OPC_SATSUB_W2: {
        uint32_t a = R(1), b = opc == OPC_SATSUB_W1 ? R(2) : (uint32_t)SF(2);
        int64_t wide = (int64_t)(int32_t)a - (int32_t)b;
        uint32_t res = (uint32_t)sat_signed(c, wide, 32);
        setf(c, SR_V, wide != (int32_t)wide);
        flags_nz(c, res);
        setf(c, SR_C, false);
        wr(c, F(0), res);
        return;
    }
    case OPC_SATADD_W: {
        uint32_t a = R(1), b = R(2);
        int64_t wide = (int64_t)(int32_t)a + (int32_t)b;
        uint32_t res = (uint32_t)sat_signed(c, wide, 32);
        setf(c, SR_V, wide != (int32_t)wide);
        flags_nz(c, res);
        setf(c, SR_C, false);
        wr(c, F(0), res);
        return;
    }
    case OPC_SATRNDS:
    case OPC_SATS: {
        /* fields [RY, K5E (sa), S5 (bp)] */
        int64_t v = (int32_t)R(0);
        uint32_t sa = F(1);
        if (sa) {
            if (opc == OPC_SATRNDS)
                v += (int64_t)1 << (sa - 1);
            v >>= sa;
        }
        R(0) = (uint32_t)sat_signed(c, v, (int)F(2));
        return;
    }
    case OPC_SATRNDU:
    case OPC_SATU: {
        int64_t v = (int32_t)R(0);
        uint32_t sa = F(1);
        if (sa) {
            if (opc == OPC_SATRNDU)
                v += (int64_t)1 << (sa - 1);
            v >>= sa;
        }
        R(0) = (uint32_t)sat_unsigned(c, v, (int)F(2));
        return;
    }

    /* -- multiply / divide -- */
    case OPC_MUL1: R(0) = R(0) * R(1); return;
    case OPC_MUL2: wr(c, F(0), R(1) * R(2)); return;
    case OPC_MUL3: wr(c, F(0), R(1) * (uint32_t)SF(2)); return;
    case OPC_MULU_D: {
        uint64_t p = (uint64_t)R(1) * R(2);
        int rd = F(0) & 14;
        c->r[rd] = (uint32_t)p;
        c->r[rd + 1] = (uint32_t)(p >> 32);
        c->cycles += 1;   /* mulu.d: 2 cycles */
        return;
    }
    case OPC_MULSD: {
        int64_t p = (int64_t)(int32_t)R(1) * (int32_t)R(2);
        int rd = F(0) & 14;
        c->r[rd] = (uint32_t)p;
        c->r[rd + 1] = (uint32_t)((uint64_t)p >> 32);
        c->cycles += 1;   /* muls.d: 2 cycles */
        return;
    }
    case OPC_MAC: wr(c, F(0), R(0) + R(1) * R(2)); c->cycles += 1; return;   /* 1-2 cycles */
    case OPC_MACUD: {
        int rd = F(0) & 14;
        uint64_t acc = (uint64_t)c->r[rd + 1] << 32 | c->r[rd];
        acc += (uint64_t)R(1) * R(2);
        c->r[rd] = (uint32_t)acc;
        c->r[rd + 1] = (uint32_t)(acc >> 32);
        c->cycles += 2;   /* macu.d: 3-4 cycles */
        return;
    }
    case OPC_MACS_D: {
        int rd = F(0) & 14;
        int64_t acc = (int64_t)((uint64_t)c->r[rd + 1] << 32 | c->r[rd]);
        acc += (int64_t)(int32_t)R(1) * (int32_t)R(2);
        c->r[rd] = (uint32_t)acc;
        c->r[rd + 1] = (uint32_t)((uint64_t)acc >> 32);
        c->cycles += 2;
        return;
    }
    case OPC_MULHH_W: {
        /* fields [RD_E, RX, X, RY, Y] */
        int32_t a = sext(hpart(R(1), (int)F(2)), 16), b = sext(hpart(R(3), (int)F(4)), 16);
        wr(c, F(0), (uint32_t)(a * b));
        return;
    }
    case OPC_MULNHH_W: {
        int32_t a = sext(hpart(R(1), (int)F(2)), 16), b = sext(hpart(R(3), (int)F(4)), 16);
        wr(c, F(0), (uint32_t)(-(a * b)));
        return;
    }
    case OPC_MACHH_W: {
        int32_t a = sext(hpart(R(1), (int)F(2)), 16), b = sext(hpart(R(3), (int)F(4)), 16);
        wr(c, F(0), R(0) + (uint32_t)(a * b));
        return;
    }
    case OPC_DIVS:
    case OPC_DIVU: {
        int rd = F(0) & 14;
        uint32_t a = R(1), b = R(2), q, r;
        if (b == 0) {
            if (c->probes.enabled)
                cpu_probe(c, PROBE_DIV_ZERO, 0, 0, a);
            else
                fprintf(stderr, "cpu: division by zero at pc=%08x\n", pc);
            q = 0;
            r = a;
        } else if (opc == OPC_DIVU) {
            q = a / b;
            r = a % b;
        } else if (a == 0x80000000u && b == 0xffffffffu) {
            q = 0x80000000u;
            r = 0;
        } else {
            q = (uint32_t)((int32_t)a / (int32_t)b);
            r = (uint32_t)((int32_t)a % (int32_t)b);
        }
        c->r[rd] = q;
        c->r[rd + 1] = r;
        c->cycles += 34;
        return;
    }

    /* -- logic -- */
    case OPC_AND1: R(0) &= R(1); flags_nz(c, R(0)); return;
    case OPC_AND2: t = R(1) & (R(2) << F(3)); wr(c, F(0), t); flags_nz(c, t); return;
    case OPC_AND3: t = R(1) & (R(2) >> F(3)); wr(c, F(0), t); flags_nz(c, t); return;
    case OPC_ANDH: R(0) &= (F(1) << 16) | 0xffff; flags_nz(c, R(0)); return;
    case OPC_ANDH_COH: R(0) &= F(1) << 16; flags_nz(c, R(0)); return;
    case OPC_ANDL: R(0) &= 0xffff0000u | F(1); flags_nz(c, R(0)); return;
    case OPC_ANDL_COH: R(0) &= F(1); flags_nz(c, R(0)); return;
    case OPC_ANDN: R(0) &= ~R(1); flags_nz(c, R(0)); return;
    case OPC_OR1: R(0) |= R(1); flags_nz(c, R(0)); return;
    case OPC_OR2: t = R(1) | (R(2) << F(3)); wr(c, F(0), t); flags_nz(c, t); return;
    case OPC_OR3: t = R(1) | (R(2) >> F(3)); wr(c, F(0), t); flags_nz(c, t); return;
    case OPC_ORH: R(0) |= F(1) << 16; flags_nz(c, R(0)); return;
    case OPC_ORL: R(0) |= F(1); flags_nz(c, R(0)); return;
    case OPC_EOR1: R(0) ^= R(1); flags_nz(c, R(0)); return;
    case OPC_EOR2: t = R(1) ^ (R(2) << F(3)); wr(c, F(0), t); flags_nz(c, t); return;
    case OPC_EOR3: t = R(1) ^ (R(2) >> F(3)); wr(c, F(0), t); flags_nz(c, t); return;
    case OPC_EORH: R(0) ^= F(1) << 16; flags_nz(c, R(0)); return;
    case OPC_EORL: R(0) ^= F(1); flags_nz(c, R(0)); return;
    case OPC_COM: R(0) = ~R(0); setf(c, SR_Z, R(0) == 0); return;
    case OPC_TST: flags_nz(c, R(0) & R(1)); return;
    case OPC_TNBZ: {
        uint32_t v = R(0);
        setf(c, SR_Z, !(v & 0xff) || !(v & 0xff00) || !(v & 0xff0000) || !(v & 0xff000000));
        return;
    }

    /* -- shifts, bits -- */
    case OPC_LSL1: wr(c, F(0), do_lsl(c, R(1), R(2))); return;
    case OPC_LSL3: wr(c, F(0), do_lsl(c, R(1), F(2))); return;
    case OPC_LSL2: R(0) = do_lsl(c, R(0), F(1)); return;
    case OPC_LSR1: wr(c, F(0), do_lsr(c, R(1), R(2))); return;
    case OPC_LSR3: wr(c, F(0), do_lsr(c, R(1), F(2))); return;
    case OPC_LSR2: R(0) = do_lsr(c, R(0), F(1)); return;
    case OPC_ASR1: wr(c, F(0), do_asr(c, R(1), R(2))); return;
    case OPC_ASR3: wr(c, F(0), do_asr(c, R(1), F(2))); return;
    case OPC_ASR2: R(0) = do_asr(c, R(0), F(1)); return;
    case OPC_ROL: {
        uint32_t v = R(0), cin = c->sr & SR_C;
        R(0) = (v << 1) | cin;
        setf(c, SR_C, v >> 31);
        flags_nz(c, R(0));
        return;
    }
    case OPC_ROR: {
        uint32_t v = R(0), cin = c->sr & SR_C;
        R(0) = (v >> 1) | (cin << 31);
        setf(c, SR_C, v & 1);
        flags_nz(c, R(0));
        return;
    }
    case OPC_BLD: {
        /* Z is the bit itself: gcc compiles `while (!(x & bit))` to `bld; brne` */
        bool bit = (R(0) >> F(1)) & 1;
        setf(c, SR_C, bit);
        setf(c, SR_Z, bit);
        return;
    }
    case OPC_BST:
        if (c->sr & SR_C) R(0) |= 1u << F(1);
        else R(0) &= ~(1u << F(1));
        return;
    case OPC_SBR: R(0) |= 1u << F(1); setf(c, SR_Z, false); return;
    case OPC_CBR: R(0) &= ~(1u << F(1)); setf(c, SR_Z, R(0) == 0); return;
    case OPC_CLZ: {
        uint32_t v = R(1), n = v ? (uint32_t)__builtin_clz(v) : 32;
        R(0) = n;
        setf(c, SR_Z, n == 0);
        setf(c, SR_C, n == 32);
        return;
    }
    case OPC_BREV: {
        uint32_t v = R(0), r = 0;
        for (int i = 0; i < 32; i++)
            if (v & (1u << i))
                r |= 1u << (31 - i);
        R(0) = r;
        setf(c, SR_Z, r == 0);
        return;
    }
    case OPC_SWAP_B: {
        uint32_t v = R(0);
        R(0) = v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24;
        return;
    }
    case OPC_SWAP_BH: {
        uint32_t v = R(0);
        R(0) = (v & 0x00ff00ff) << 8 | (v >> 8 & 0x00ff00ff);
        return;
    }
    case OPC_SWAP_H: R(0) = R(0) << 16 | R(0) >> 16; return;
    case OPC_CASTS_B: R(0) = (uint32_t)sext(R(0), 8); flags_nzc31(c, R(0)); return;
    case OPC_CASTS_H: R(0) = (uint32_t)sext(R(0), 16); flags_nzc31(c, R(0)); return;
    case OPC_CASTU_B: R(0) &= 0xff; flags_nzc31(c, R(0)); return;
    case OPC_CASTU_H: R(0) &= 0xffff; flags_nzc31(c, R(0)); return;
    case OPC_BFEXTU:
    case OPC_BFEXTS: {
        /* fields [RX (Rd), RY (Rs), S5 (bp), K5E (w)] */
        uint32_t bp = F(2), w = F(3);
        uint32_t v = R(1) >> bp;
        if (w && w < 32)
            v &= (1u << w) - 1;
        if (opc == OPC_BFEXTS && w && w < 32)
            v = (uint32_t)sext(v, (int)w);
        wr(c, F(0), v);
        flags_nzc31(c, v);
        return;
    }
    case OPC_BFINS: {
        uint32_t bp = F(2), w = F(3);
        uint32_t mask = (w >= 32 ? ~0u : (1u << w) - 1) << bp;
        uint32_t v = (R(0) & ~mask) | ((R(1) << bp) & mask);
        wr(c, F(0), v);
        flags_nzc31(c, v);
        return;
    }

    /* -- moves -- */
    case OPC_MOV3: wr(c, F(0), R(1)); return;
    case OPC_MOV1:
    case OPC_MOV2: wr(c, F(0), (uint32_t)SF(1)); return;
    case OPC_MOVH: R(0) = F(1) << 16; return;
    case OPC_MOVEQ1 ... OPC_MOVAL1:
        if (cond_true(c->sr, opc - OPC_MOVEQ1))
            wr(c, F(0), R(1));
        return;
    case OPC_MOVEQ2 ... OPC_MOVAL2:
        if (cond_true(c->sr, opc - OPC_MOVEQ2))
            wr(c, F(0), (uint32_t)SF(1));
        return;
    case OPC_SREQ ... OPC_SRAL:
        R(0) = cond_true(c->sr, opc - OPC_SREQ);
        return;

    /* -- conditional ALU (no flag update) -- */
    case OPC_SUBEQ ... OPC_SUBAL:
        if (cond_true(c->sr, opc - OPC_SUBEQ))
            R(0) -= (uint32_t)SF(1);
        return;
    case OPC_SUBFEQ ... OPC_SUBFAL:
        if (cond_true(c->sr, opc - OPC_SUBFEQ)) {
            uint32_t a = R(0), b = (uint32_t)SF(1), res = a - b;
            flags_sub(c, a, b, res);
            R(0) = res;
        }
        return;
    case OPC_RSUBEQ ... OPC_RSUBAL:
        if (cond_true(c->sr, opc - OPC_RSUBEQ))
            R(0) = (uint32_t)SF(1) - R(0);
        return;
    case OPC_ADDEQ ... OPC_ADDAL:
        if (cond_true(c->sr, opc - OPC_ADDEQ))
            wr(c, F(0), R(1) + R(2));
        return;
    case OPC_SUB2EQ ... OPC_SUB2AL:
        if (cond_true(c->sr, opc - OPC_SUB2EQ))
            wr(c, F(0), R(1) - R(2));
        return;
    case OPC_ANDEQ ... OPC_ANDAL:
        if (cond_true(c->sr, opc - OPC_ANDEQ))
            wr(c, F(0), R(1) & R(2));
        return;
    case OPC_OREQ ... OPC_ORAL:
        if (cond_true(c->sr, opc - OPC_OREQ))
            wr(c, F(0), R(1) | R(2));
        return;
    case OPC_EOREQ ... OPC_EORAL:
        if (cond_true(c->sr, opc - OPC_EOREQ))
            wr(c, F(0), R(1) ^ R(2));
        return;

    /* -- branches -- */
    case OPC_BREQ1 ... OPC_BRPL1:
        if (cond_true(c->sr, opc - OPC_BREQ1))
            jump(c, (pc & ~1u) + ((uint32_t)SF(0) << 1));
        return;
    case OPC_BREQ2 ... OPC_BRAL:
        if (cond_true(c->sr, opc - OPC_BREQ2))
            jump(c, (pc & ~1u) + ((uint32_t)SF(0) << 1));
        return;
    case OPC_RJMP: jump(c, (pc & ~1u) + ((uint32_t)SF(0) << 1)); return;
    case OPC_RCALL1:
    case OPC_RCALL2:
        c->r[14] = pc + in->size;
        jump(c, (pc & ~1u) + ((uint32_t)SF(0) << 1));
        c->cycles += 2;   /* calls: 4 cycles */
        return;
    case OPC_ICALL:
        t = R(0);
        c->r[14] = pc + 2;
        jump(c, t);
        c->cycles += 2;
        return;
    case OPC_MCALL: {
        /* fields [RX (Rp), K16 (disp)] */
        uint32_t addr = (R(0) & ~3u) + ((uint32_t)SF(1) << 2), target;
        LOAD(addr, 4, target);
        c->r[14] = pc + 4;
        jump(c, target);
        c->cycles += 2;
        return;
    }
    case OPC_RETEQ ... OPC_RETAL:
        if (cond_true(c->sr, opc - OPC_RETEQ)) {
            c->r[12] = retval(c, F(0));
            flags_return(c);
            jump(c, c->r[14]);
        }
        return;
    case OPC_RETE: do_rete(c); return;
    case OPC_RETS:
        /* only the supervisor-mode form (a plain return to LR) is supported */
        jump(c, c->r[14]);
        return;

    /* -- system -- */
    case OPC_NOP: return;
    case OPC_CSRF: c->sr &= ~(1u << F(0)); if (F(0) >= 16) c->cycles += 2; return;
    case OPC_SSRF: c->sr |= 1u << F(0); if (F(0) >= 16) c->cycles += 2; return;
    case OPC_CSRFCZ: setf(c, SR_C, c->sr & (1u << F(0))); setf(c, SR_Z, c->sr & (1u << F(0))); c->sr &= ~(1u << F(0)); return;
    case OPC_MFSR: R(0) = read_sysreg(c, F(1)); return;
    case OPC_MTSR: write_sysreg(c, F(0), R(1)); if (F(0) == SYSREG_SR) c->cycles += 2; return;
    case OPC_MUSFR: c->sr = (c->sr & ~0xfu) | (R(0) & 0xf); return;
    case OPC_MUSTR: R(0) = c->sr & 0xf; return;
    case OPC_SLEEP:
        c->sleeping = true;
        c->sleep_mode = (int)F(0);
        return;
    case OPC_SYNC:
    case OPC_FRS:
    case OPC_CACHE:
    case OPC_PREF:
        return;
    case OPC_BREAKPOINT:
        /* with no debugger attached the OCD treats this as a nop */
        if (c->stop_on_breakpoint)
            stop(c, STOP_BREAKPOINT, "breakpoint at pc=%08x", pc);
        return;
    case OPC_SCALL:
        /* supervisor-mode scall acts as a call to EVBA+0x100 */
        c->r[14] = pc + 2;
        jump(c, c->sysreg[SYSREG_EVBA] + EXC_SCALL);
        return;

    /* -- loads -- */
    case OPC_LD_W1: exec_load(c, R(1), 4, false, (int)F(0)); if (!c->stop) R(1) += 4; return;
    case OPC_LD_SH1: exec_load(c, R(1), 2, true, (int)F(0)); R(1) += 2; return;
    case OPC_LD_UH1: exec_load(c, R(1), 2, false, (int)F(0)); R(1) += 2; return;
    case OPC_LD_UB1: exec_load(c, R(1), 1, false, (int)F(0)); R(1) += 1; return;
    case OPC_LD_W2: R(1) -= 4; exec_load(c, R(1), 4, false, (int)F(0)); return;
    case OPC_LD_SH2: R(1) -= 2; exec_load(c, R(1), 2, true, (int)F(0)); return;
    case OPC_LD_UH2: R(1) -= 2; exec_load(c, R(1), 2, false, (int)F(0)); return;
    case OPC_LD_UB2: R(1) -= 1; exec_load(c, R(1), 1, false, (int)F(0)); return;
    case OPC_LD_W3: exec_load(c, R(1) + (F(2) << 2), 4, false, (int)F(0)); return;
    case OPC_LD_SH3: exec_load(c, R(1) + (F(2) << 1), 2, true, (int)F(0)); return;
    case OPC_LD_UH3: exec_load(c, R(1) + (F(2) << 1), 2, false, (int)F(0)); return;
    case OPC_LD_UB3: exec_load(c, R(1) + F(2), 1, false, (int)F(0)); return;
    case OPC_LD_W4: exec_load(c, R(1) + (uint32_t)SF(2), 4, false, (int)F(0)); return;
    case OPC_LD_SH4: exec_load(c, R(1) + (uint32_t)SF(2), 2, true, (int)F(0)); return;
    case OPC_LD_UH4: exec_load(c, R(1) + (uint32_t)SF(2), 2, false, (int)F(0)); return;
    case OPC_LD_SB1: exec_load(c, R(1) + (uint32_t)SF(2), 1, true, (int)F(0)); return;
    case OPC_LD_UB4: exec_load(c, R(1) + (uint32_t)SF(2), 1, false, (int)F(0)); return;
    /* indexed: fields [RD_E, RX (Rb), RY (Ri), K2 (sa)] */
    case OPC_LD_W5: exec_load(c, R(1) + (R(2) << F(3)), 4, false, (int)F(0)); return;
    case OPC_LD_SH5: exec_load(c, R(1) + (R(2) << F(3)), 2, true, (int)F(0)); return;
    case OPC_LD_UH5: exec_load(c, R(1) + (R(2) << F(3)), 2, false, (int)F(0)); return;
    case OPC_LD_SB2: exec_load(c, R(1) + (R(2) << F(3)), 1, true, (int)F(0)); return;
    case OPC_LD_UB5: exec_load(c, R(1) + (R(2) << F(3)), 1, false, (int)F(0)); return;
    case OPC_LD_W6: {
        /* ld.w Rd, Rb[Ri:part << 2] */
        uint32_t addr = R(1) + (bpart(R(2), (int)F(3)) << 2);
        exec_load(c, addr, 4, false, (int)F(0));
        return;
    }
    case OPC_LD_D1: exec_ld_d(c, R(1), (int)F(0) << 1); if (!c->stop) R(1) += 8; return;
    case OPC_LD_D2: R(1) -= 8; exec_ld_d(c, R(1), (int)F(0) << 1); return;
    case OPC_LD_D3: exec_ld_d(c, R(1), (int)F(0) << 1); return;
    case OPC_LD_D4: exec_ld_d(c, R(1) + (uint32_t)SF(2), (int)F(0) << 1); return;
    case OPC_LD_D5: exec_ld_d(c, R(1) + (R(2) << F(3)), (int)F(0) << 1); return;
    case OPC_LDDPC: exec_load(c, (pc & ~3u) + (F(1) << 2), 4, false, (int)F(0)); return;
    case OPC_LDDPC_EXT: exec_load(c, (pc & ~3u) + ((uint32_t)SF(1) << 2), 4, false, (int)F(0)); return;
    case OPC_LDDSP: exec_load(c, (c->r[13] & ~3u) + (F(1) << 2), 4, false, (int)F(0)); return;
    case OPC_LDINS_B: {
        /* fields [RY (Rd), PART2_K12 (part), RX (Rp), K12 (disp)] */
        uint32_t v;
        LOAD(R(2) + (uint32_t)SF(3), 1, v);
        int part = (int)F(1);
        R(0) = (R(0) & ~(0xffu << (8 * part))) | (v << (8 * part));
        return;
    }
    case OPC_LDINS_H: {
        uint32_t v;
        LOAD(R(2) + ((uint32_t)SF(3) << 1), 2, v);
        if (F(1)) R(0) = (R(0) & 0xffff) | (v << 16);
        else R(0) = (R(0) & 0xffff0000u) | v;
        return;
    }
    case OPC_LDSWP_W: {
        uint32_t v;
        LOAD(R(1) + ((uint32_t)SF(2) << 2), 4, v);
        R(0) = v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24;
        return;
    }
    case OPC_LDSWP_SH:
    case OPC_LDSWP_UH: {
        uint32_t v;
        LOAD(R(1) + ((uint32_t)SF(2) << 1), 2, v);
        v = (v << 8 & 0xff00) | v >> 8;
        R(0) = opc == OPC_LDSWP_SH ? (uint32_t)sext(v, 16) : v;
        return;
    }
    case OPC_LDM: {
        /* fields [RY (Rp), W, K16 (list)] */
        uint32_t rp = F(0), list = F(2), addr = rp == 15 ? c->r[13] : R(0);
        bool ret_form = rp == 15 && (list & 0x8000);
        c->cycles += (F(1) ? 1 : 0) + ((list & 0x8000) ? 2 : 0);
        uint32_t load_list = ret_form ? list & ~0x5000u : list;
        if (!load_regs(c, &addr, load_list, 0, 15))
            return;
        if (ret_form) {
            c->r[12] = (list & 0x4000) ? 0xffffffffu : (list & 0x1000) ? 1 : 0;
            if (F(1)) c->r[13] = addr;
        } else if (F(1) && !(list & (1u << rp))) {
            R(0) = addr;
        }
        if (list & 0x8000)
            flags_return(c);
        return;
    }
    case OPC_LDMTS:
    case OPC_LDMTS_PU: {
        uint32_t addr = R(0), list = F(1), sp_save = c->r[13];
        if (mode(c) != MODE_APP) {
            c->r[13] = c->sp_app;
            if (!load_regs(c, &addr, list, 0, 15)) { c->r[13] = sp_save; return; }
            c->sp_app = c->r[13];
            c->r[13] = sp_save;
        } else if (!load_regs(c, &addr, list, 0, 15)) {
            return;
        }
        if (opc == OPC_LDMTS_PU) R(0) = addr;
        return;
    }
    case OPC_POPM: {
        uint32_t m9 = F(0), m8 = m9 >> 1, list = reglist8_to16(m8), addr = c->r[13];
        c->cycles += (m8 & 0x80) ? 3 : 1;
        bool ret_form = (m9 & 0x101) == 0x101;
        if (ret_form)
            list &= ~0x5000u;
        if (!load_regs(c, &addr, list, 0, 15))
            return;
        c->r[13] = addr;
        if (ret_form)
            c->r[12] = (m8 & 0x40) ? 0xffffffffu : (m8 & 0x20) ? 1 : 0;
        if (m8 & 0x80)
            flags_return(c);
        return;
    }
    case OPC_POPM_E: {
        uint32_t list = F(0), addr = c->r[13];
        if (!load_regs(c, &addr, list, 0, 15))
            return;
        c->r[13] = addr;
        if (list & 0x8000)
            flags_return(c);
        return;
    }

    /* -- stores -- */
    case OPC_ST_W1: STORE(R(0), 4, R(1)); R(0) += 4; return;
    case OPC_ST_H1: STORE(R(0), 2, R(1)); R(0) += 2; return;
    case OPC_ST_B1: STORE(R(0), 1, R(1)); R(0) += 1; return;
    case OPC_ST_W2: t = R(0) - 4; STORE(t, 4, R(1)); R(0) = t; return;
    case OPC_ST_H2: t = R(0) - 2; STORE(t, 2, R(1)); R(0) = t; return;
    case OPC_ST_B2: t = R(0) - 1; STORE(t, 1, R(1)); R(0) = t; return;
    /* fields [RX (Rp), K (disp), RY (Rs)] */
    case OPC_ST_W3: STORE(R(0) + (F(1) << 2), 4, R(2)); return;
    case OPC_ST_H3: STORE(R(0) + (F(1) << 1), 2, R(2)); return;
    case OPC_ST_B3: STORE(R(0) + F(1), 1, R(2)); return;
    case OPC_ST_W4: STORE(R(0) + (uint32_t)SF(1), 4, R(2)); return;
    case OPC_ST_H4: STORE(R(0) + (uint32_t)SF(1), 2, R(2)); return;
    case OPC_ST_B4: STORE(R(0) + (uint32_t)SF(1), 1, R(2)); return;
    /* indexed: fields [RX (Rb), RY (Ri), K2 (sa), RD_E (Rs)] */
    case OPC_ST_W5: STORE(R(0) + (R(1) << F(2)), 4, R(3)); return;
    case OPC_ST_H5: STORE(R(0) + (R(1) << F(2)), 2, R(3)); return;
    case OPC_ST_B5: STORE(R(0) + (R(1) << F(2)), 1, R(3)); return;
    case OPC_ST_D1: exec_st_d(c, R(0), (int)F(1) << 1); if (!c->stop) R(0) += 8; return;
    case OPC_ST_D2: t = R(0) - 8; exec_st_d(c, t, (int)F(1) << 1); R(0) = t; return;
    case OPC_ST_D3: exec_st_d(c, R(0), (int)F(1) << 1); return;
    case OPC_ST_D4: exec_st_d(c, R(0) + (uint32_t)SF(1), (int)F(2) << 1); return;
    case OPC_ST_D5: exec_st_d(c, R(0) + (R(1) << F(2)), (int)F(3) << 1); return;
    case OPC_STDSP: STORE((c->r[13] & ~3u) + (F(0) << 2), 4, R(1)); return;
    case OPC_STCOND: {
        /* fields [RX (Rp), K16, RY (Rs)] */
        if (c->sr & SR_L) {
            STORE(R(0) + (uint32_t)SF(1), 4, R(2));
            c->sr &= ~SR_L;
            setf(c, SR_Z, true);
        } else {
            setf(c, SR_Z, false);
        }
        return;
    }
    case OPC_STHH_W1: {
        /* fields [RD_E (Rp), K8E2 (disp), RX, X2, RY, Y2] */
        uint32_t v = hpart(R(2), (int)F(3)) << 16 | hpart(R(4), (int)F(5));
        STORE(R(0) + (F(1) << 2), 4, v);
        return;
    }
    case OPC_STHH_W2: {
        /* fields [RD_E (Rb), CRD_RI (Ri), K2 (sa), RX, X2, RY, Y2] */
        uint32_t v = hpart(R(3), (int)F(4)) << 16 | hpart(R(5), (int)F(6));
        STORE(R(0) + (R(1) << F(2)), 4, v);
        return;
    }
    case OPC_STSWP_W: {
        uint32_t v = R(0);
        v = v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24;
        /* fields [RX (Rp), K12, RY (Rs)]? binutils: STSWP_W [RX, K12, RY] */
        STORE(R(0) + ((uint32_t)SF(1) << 2), 4, v);
        return;
    }
    case OPC_STM:
    case OPC_STM_PU: {
        /* fields [RY (Rp), K16 (list)] */
        uint32_t addr = R(0);
        if (opc == OPC_STM_PU) {
            if (!store_regs_desc(c, &addr, F(1)))
                return;
            R(0) = addr;
        } else {
            for (int i = 15; i >= 0; i--) {
                if (!(F(1) & (1u << i)))
                    continue;
                STORE(addr, 4, c->r[i]);
                addr += 4;
            }
        }
        return;
    }
    case OPC_STMTS:
    case OPC_STMTS_PU: {
        uint32_t addr = R(0), sp_save = c->r[13];
        if (mode(c) != MODE_APP) c->r[13] = c->sp_app;
        bool ok;
        if (opc == OPC_STMTS_PU) {
            ok = store_regs_desc(c, &addr, F(1));
        } else {
            ok = true;
            for (int i = 15; i >= 0 && ok; i--) {
                if (!(F(1) & (1u << i)))
                    continue;
                ok = store(c, addr, 4, c->r[i]);
                addr += 4;
            }
        }
        c->r[13] = sp_save;
        if (ok && opc == OPC_STMTS_PU) R(0) = addr;
        return;
    }
    case OPC_PUSHM: {
        uint32_t addr = c->r[13];
        c->cycles++;
        if (!store_regs_desc(c, &addr, reglist8_to16(F(0))))
            return;
        c->r[13] = addr;
        return;
    }
    case OPC_PUSHM_E: {
        uint32_t addr = c->r[13];
        if (!store_regs_desc(c, &addr, F(0)))
            return;
        c->r[13] = addr;
        return;
    }

    /* -- conditional loads/stores: fields [RY (Rd), RX (Rp), K9E] / [RX, K9E, RY] -- */
    case OPC_LD_WEQ ... OPC_LD_WAL:
        if (cond_true(c->sr, opc - OPC_LD_WEQ)) exec_load(c, R(1) + (F(2) << 2), 4, false, (int)F(0));
        return;
    case OPC_LD_SHEQ ... OPC_LD_SHAL:
        if (cond_true(c->sr, opc - OPC_LD_SHEQ)) exec_load(c, R(1) + (F(2) << 1), 2, true, (int)F(0));
        return;
    case OPC_LD_UHEQ ... OPC_LD_UHAL:
        if (cond_true(c->sr, opc - OPC_LD_UHEQ)) exec_load(c, R(1) + (F(2) << 1), 2, false, (int)F(0));
        return;
    case OPC_LD_SBEQ ... OPC_LD_SBAL:
        if (cond_true(c->sr, opc - OPC_LD_SBEQ)) exec_load(c, R(1) + F(2), 1, true, (int)F(0));
        return;
    case OPC_LD_UBEQ ... OPC_LD_UBAL:
        if (cond_true(c->sr, opc - OPC_LD_UBEQ)) exec_load(c, R(1) + F(2), 1, false, (int)F(0));
        return;
    case OPC_ST_WEQ ... OPC_ST_WAL:
        if (cond_true(c->sr, opc - OPC_ST_WEQ)) STORE(R(0) + (F(1) << 2), 4, R(2));
        return;
    case OPC_ST_HEQ ... OPC_ST_HAL:
        if (cond_true(c->sr, opc - OPC_ST_HEQ)) STORE(R(0) + (F(1) << 1), 2, R(2));
        return;
    case OPC_ST_BEQ ... OPC_ST_BAL:
        if (cond_true(c->sr, opc - OPC_ST_BEQ)) STORE(R(0) + F(1), 1, R(2));
        return;

    /* -- coprocessor: none on UC3B -- */
    case OPC_COP:
    case OPC_LDC_D1: case OPC_LDC_D2: case OPC_LDC_D3:
    case OPC_LDC_W1: case OPC_LDC_W2: case OPC_LDC_W3:
    case OPC_LDC0_D: case OPC_LDC0_W:
    case OPC_LDCM_D: case OPC_LDCM_D_PU: case OPC_LDCM_W: case OPC_LDCM_W_PU:
    case OPC_STC_D1: case OPC_STC_D2: case OPC_STC_D3:
    case OPC_STC_W1: case OPC_STC_W2: case OPC_STC_W3:
    case OPC_STC0_D: case OPC_STC0_W:
    case OPC_STCM_D: case OPC_STCM_D_PU: case OPC_STCM_W: case OPC_STCM_W_PU:
    case OPC_MVCR_D: case OPC_MVCR_W: case OPC_MVRC_D: case OPC_MVRC_W:
        cpu_raise_exception(c, EXC_COPROC_ABSENT, pc);
        return;

    default:
        break;
    }
    if (opc >= OPC__COUNT)
        cpu_raise_exception(c, EXC_ILLEGAL_OPCODE, pc);
    else
        stop(c, STOP_UNIMPLEMENTED, "unimplemented instruction %s at pc=%08x", avr32_opcodes[opc].name, pc);
}

/* ---- hooks -------------------------------------------------------------- */

static inline unsigned hook_bit(uint32_t pc) { return (pc >> 1) & (CPU_HOOK_FILTER_BITS - 1); }

static inline struct cpu_hook *find_hook(struct cpu *c, uint32_t pc)
{
    if (!(c->hook_filter[hook_bit(pc) >> 3] & (1u << (hook_bit(pc) & 7))))
        return NULL;
    for (int i = 0; i < c->nhooks; i++)
        if (c->hooks[i].addr == pc)
            return &c->hooks[i];
    return NULL;
}

static void rebuild_hook_filter(struct cpu *c)
{
    memset(c->hook_filter, 0, sizeof c->hook_filter);
    for (int i = 0; i < c->nhooks; i++)
        c->hook_filter[hook_bit(c->hooks[i].addr) >> 3] |= (uint8_t)(1u << (hook_bit(c->hooks[i].addr) & 7));
}

void cpu_add_hook(struct cpu *c, uint32_t addr, cpu_hook_fn fn, void *ctx)
{
    if (c->nhooks >= CPU_HOOK_MAX) {
        fprintf(stderr, "cpu: too many hooks\n");
        exit(1);
    }
    c->hooks[c->nhooks++] = (struct cpu_hook){ addr, fn, ctx };
    rebuild_hook_filter(c);
}

void cpu_remove_hook(struct cpu *c, uint32_t addr)
{
    for (int i = 0; i < c->nhooks; i++)
        if (c->hooks[i].addr == addr) {
            c->hooks[i] = c->hooks[--c->nhooks];
            rebuild_hook_filter(c);
            return;
        }
}

void cpu_hook_return(struct cpu *c, uint32_t r12)
{
    /* like ret: callers may branch on the flags of the return value */
    c->r[12] = r12;
    flags_return(c);
    jump(c, c->r[14]);
}

/* ---- fetch / step ----------------------------------------------------- */

static const struct insn *fetch(struct cpu *c, uint32_t pc, struct insn *tmp)
{
    if (pc & 1) {
        cpu_raise_exception(c, EXC_INSN_ADDR, pc);
        return NULL;
    }
    if (pc - FLASH_BASE < FLASH_SIZE) {
        if (c->icache_gen != c->bus->flash_gen) {
            for (uint32_t i = 0; i < FLASH_SIZE / 2; i++)
                c->icache[i].opc = 0xffff;
            c->icache_gen = c->bus->flash_gen;
        }
        struct insn *e = &c->icache[(pc - FLASH_BASE) >> 1];
        if (e->opc == 0xffff) {
            const uint8_t *p = c->bus->flash + (pc - FLASH_BASE);
            uint32_t word = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16;
            if (pc - FLASH_BASE + 4 <= FLASH_SIZE)
                word |= (uint32_t)p[2] << 8 | p[3];
            decode(word, e);
        }
        return e;
    }
    uint8_t *p = bus_ptr(c->bus, pc, 4);
    if (!p) {
        c->sysreg[SYSREG_BEAR] = pc;
        cpu_raise_exception(c, EXC_BUS_ERROR_INSN, pc);
        return NULL;
    }
    uint32_t word = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    decode(word, tmp);
    return tmp;
}

int cpu_step(struct cpu *c)
{
    if (c->stop)
        return 0;
    uint64_t start = c->cycles;

    /* COUNT/COMPARE */
    c->sysreg[SYSREG_COUNT] = (uint32_t)c->cycles;
    if (!(c->sr & SR_GM) && c->irq.pending && (!c->irq.any_pending || *c->irq.any_pending)) {
        uint32_t av;
        int level = c->irq.pending(c->irq.ctx, c->sr, &av);
        if (level >= 0) {
            take_interrupt(c, level, av);
            return (int)(c->cycles - start);
        }
    }
    if (c->sleeping) {
        c->cycles++;
        return 1;
    }

    uint32_t pc = c->r[15];
    c->pc = pc;
    c->pc_written = false;
    if (c->nhooks) {
        struct cpu_hook *h = find_hook(c, pc);
        if (h && h->fn(c, h->ctx) == HOOK_HANDLED) {
            c->cycles++;
            return (int)(c->cycles - start);
        }
    }
    struct insn tmp;
    const struct insn *in = fetch(c, pc, &tmp);
    if (!in)
        return (int)(c->cycles - start);
    if (c->trace && c->insns >= c->trace_from) {
        char buf[128];
        disasm(in, pc, buf, sizeof buf);
        fprintf(stderr, "%08x: %-36s sr=%08x r12=%08x sp=%08x lr=%08x\n", pc, buf, c->sr, c->r[12], c->r[13], c->r[14]);
    }
    c->probe_skip = false;
    execute(c, in);
    c->insns++;
    c->cycles++;
    if (c->probe_skip)
        c->r[15] = pc + in->size;
    else if (!c->pc_written && !c->stop)
        c->r[15] = pc + in->size;
    if (c->r[13] < c->probes.stack_min) {
        c->probes.stack_min = c->r[13];
        c->probes.stack_min_pc = c->r[15];
    }
    return (int)(c->cycles - start);
}

uint64_t cpu_run(struct cpu *c, uint64_t cycles)
{
    uint64_t end = c->cycles + cycles, start = c->cycles;
    while (c->cycles < end && !c->stop)
        cpu_step(c);
    return c->cycles - start;
}

void cpu_dump(struct cpu *c)
{
    for (int i = 0; i < 16; i++)
        fprintf(stderr, "%s%s=%08x", i % 4 ? " " : i ? "\n" : "", (const char *[]){ "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc" }[i], c->r[i]);
    fprintf(stderr, "\nsr=%08x [%s%s%s%s%s] mode=%d cycles=%" PRIu64 " insns=%" PRIu64 "\n", c->sr,
            c->sr & SR_C ? "C" : "-", c->sr & SR_Z ? "Z" : "-", c->sr & SR_N ? "N" : "-", c->sr & SR_V ? "V" : "-",
            c->sr & SR_GM ? " GM" : "", mode(c), c->cycles, c->insns);
    fprintf(stderr, "interrupts taken: INT0=%" PRIu64 " INT1=%" PRIu64 " INT2=%" PRIu64 " INT3=%" PRIu64 "; exceptions=%" PRIu64 "\n",
            c->irqs_taken[0], c->irqs_taken[1], c->irqs_taken[2], c->irqs_taken[3], c->exceptions_taken);
}
