#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "soc.h"

#define BIT(n) (1u << (n))

const char *soc_symbol(struct soc *s, uint32_t addr, char *buf, size_t len)
{
    uint32_t off = 0;
    const char *sym = s->elf ? elf_symbolize(s->elf, addr, &off) : NULL;
    if (sym)
        snprintf(buf, len, "%s+0x%x", sym, off);
    else
        snprintf(buf, len, "%08x", addr);
    return buf;
}

static void plog(struct soc *s, const char *fmt, ...)
{
    if (!s->log_periph)
        return;
    char sym[96], caller[96];
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%10" PRIu64 "] %-28s <- %-24s ", s->cpu->cycles, soc_symbol(s, s->cpu->pc, sym, sizeof sym),
            soc_symbol(s, s->cpu->r[14], caller, sizeof caller));
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---- INTC ------------------------------------------------------------- */

void soc_irq(struct soc *s, int irq, bool level)
{
    int grp = irq / 32, line = irq % 32;
    if (level)
        s->intc.irr[grp] |= BIT(line);
    else
        s->intc.irr[grp] &= ~BIT(line);
    if (s->intc.irr[grp])
        s->intc.pending |= (uint64_t)1 << grp;
    else
        s->intc.pending &= ~((uint64_t)1 << grp);
}

static int intc_pending(void *ctx, uint32_t sr, uint32_t *autovector)
{
    struct soc *s = ctx;
    int best_level = -1, best_grp = -1;
    if (!s->intc.pending)
        return -1;
    for (uint64_t m = s->intc.pending; m; m &= m - 1) {
        int g = __builtin_ctzll(m);
        int level = (int)(s->intc.ipr[g] >> 30);
        if (sr & (SR_I0M << level))
            continue;
        if (level > best_level) {
            best_level = level;
            best_grp = g;
        }
    }
    if (best_grp < 0)
        return -1;
    s->intc.icr[3 - best_level] = (uint32_t)best_grp;
    *autovector = s->intc.ipr[best_grp] & 0x3fff;
    return best_level;
}

static uint32_t intc_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - INTC_BASE;
    if (off < 0x100) return s->intc.ipr[off / 4];
    if (off < 0x200) return s->intc.irr[(off - 0x100) / 4];
    if (off < 0x210) return s->intc.icr[(off - 0x200) / 4];
    return 0;
}

static void intc_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - INTC_BASE;
    if (off < 0x100)
        s->intc.ipr[off / 4] = val;
}

/* ---- PM --------------------------------------------------------------- */

enum { PM_MCCTRL = 0x00, PM_CKSEL = 0x04, PM_CPUMASK = 0x08, PM_HSBMASK = 0x0c, PM_PBAMASK = 0x10, PM_PBBMASK = 0x14,
       PM_PLL0 = 0x20, PM_PLL1 = 0x24, PM_OSCCTRL0 = 0x28, PM_OSCCTRL1 = 0x2c, PM_OSCCTRL32 = 0x30,
       PM_IER = 0x40, PM_IDR = 0x44, PM_IMR = 0x48, PM_ISR = 0x4c, PM_ICR = 0x50, PM_POSCSR = 0x54, PM_GCCTRL = 0x60,
       PM_RCCR = 0xc0, PM_BGCR = 0xc4, PM_VREGCR = 0xc8, PM_BOD = 0xd0, PM_RCAUSE = 0x140, PM_AWEN = 0x144, PM_GPLP = 0x200 };

#define OSC0_HZ 12000000u

static void pm_update_clocks(struct soc *s)
{
    uint32_t mcctrl = s->pm_regs[PM_MCCTRL / 4], cksel = s->pm_regs[PM_CKSEL / 4];
    uint32_t main_hz;
    switch (mcctrl & 3) {
    case 0: main_hz = 115000; break;        /* slow RC oscillator */
    case 1: main_hz = OSC0_HZ; break;
    default: {
        uint32_t pll0 = s->pm_regs[PM_PLL0 / 4];
        uint32_t mul = ((pll0 >> 16) & 0xf) + 1, div = (pll0 >> 8) & 0xf;
        uint32_t f = div ? OSC0_HZ * mul / div : OSC0_HZ * 2 * mul;
        if (pll0 & BIT(2)) f /= 2;          /* PLLOPT[0]: output divider */
        main_hz = f;
    }
    }
    uint32_t cpudiv = (cksel & BIT(7)) ? ((cksel & 7) + 1) : 0;
    uint32_t pbadiv = (cksel & BIT(23)) ? (((cksel >> 16) & 7) + 1) : 0;
    s->cpu_hz = main_hz >> cpudiv;
    s->pba_hz = main_hz >> pbadiv;
}

static uint32_t pm_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - PM_BASE;
    if (off == PM_POSCSR) {
        uint32_t v = BIT(5) | BIT(6) | BIT(3) | BIT(4);   /* CKRDY MSKRDY VOK VMRDY */
        if (s->pm_regs[PM_MCCTRL / 4] & BIT(2)) v |= BIT(7);          /* OSC0RDY */
        if (s->pm_regs[PM_MCCTRL / 4] & BIT(3)) v |= BIT(8);          /* OSC1RDY */
        if (s->pm_regs[PM_OSCCTRL32 / 4] & BIT(0)) v |= BIT(9);       /* OSC32RDY */
        if (s->pm_regs[PM_PLL0 / 4] & BIT(0)) v |= BIT(0);            /* LOCK0 */
        if (s->pm_regs[PM_PLL1 / 4] & BIT(0)) v |= BIT(1);            /* LOCK1 */
        return v;
    }
    if (off == PM_ISR) return pm_read(ctx, PM_BASE + PM_POSCSR, 4) & s->pm_regs[PM_IMR / 4];
    if (off == PM_RCAUSE) return BIT(0);  /* power-on reset */
    if (off / 4 < sizeof s->pm_regs / sizeof s->pm_regs[0])
        return s->pm_regs[off / 4];
    return 0;
}

static void pm_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - PM_BASE;
    if (off == PM_IER) { s->pm_regs[PM_IMR / 4] |= val; return; }
    if (off == PM_IDR) { s->pm_regs[PM_IMR / 4] &= ~val; return; }
    if (off == PM_ICR || off == PM_ISR) return;
    if (off / 4 < sizeof s->pm_regs / sizeof s->pm_regs[0])
        s->pm_regs[off / 4] = val;
    if (off == PM_MCCTRL || off == PM_CKSEL || off == PM_PLL0) {
        pm_update_clocks(s);
        plog(s, "pm: clocks cpu=%u pba=%u", s->cpu_hz, s->pba_hz);
    }
}

/* ---- FLASHC ----------------------------------------------------------- */

enum { FLASHC_FCR = 0x00, FLASHC_FCMD = 0x04, FLASHC_FSR = 0x08, FLASHC_FGPFRHI = 0x0c, FLASHC_FGPFRLO = 0x10 };
#define FLASH_PAGE 512u

static uint32_t flashc_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    switch (addr - FLASHC_BASE) {
    case FLASHC_FCR: return s->flashc.fcr;
    /* PAGEN tracks the last page-buffer write; ASF relies on reading it back */
    case FLASHC_FCMD: return s->flashc.pagebuf_page << 8;
    case FLASHC_FSR: return BIT(0) | (6u << 13);   /* FRDY, FSZ = 512 KB */
    case FLASHC_FGPFRHI: return 0xffffffffu;
    case FLASHC_FGPFRLO: return 0xffffffffu;
    default: return 0;
    }
}

static void flashc_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - FLASHC_BASE;
    if (off == FLASHC_FCR) {
        s->flashc.fcr = val;
        return;
    }
    if (off != FLASHC_FCMD)
        return;
    uint32_t cmd = val & 0x3f, pagen = (val >> 8) & 0xffff;
    /* PAGEN = -1 selects the page the buffer was last loaded for (ASF uses this) */
    if (pagen == 0xffff)
        pagen = s->flashc.pagebuf_page;
    if ((val >> 24) != 0xa5) {
        plog(s, "flashc: bad key in FCMD %08x", val);
        return;
    }
    uint8_t *flash = s->bus->flash, *userpage = s->bus->userpage;
    switch (cmd) {
    case 0: break;                                                /* NOP */
    case 1: {                                                     /* WP: write page */
        uint8_t *dst = flash + (pagen % (FLASH_SIZE / FLASH_PAGE)) * FLASH_PAGE;
        for (uint32_t i = 0; i < FLASH_PAGE; i++)
            dst[i] &= s->flashc.pagebuf[i];
        memset(s->flashc.pagebuf, 0xff, FLASH_PAGE);
        s->bus->flash_gen++;
        plog(s, "flashc: write page %u", pagen);
        break;
    }
    case 2:                                                       /* EP: erase page */
        memset(flash + (pagen % (FLASH_SIZE / FLASH_PAGE)) * FLASH_PAGE, 0xff, FLASH_PAGE);
        s->bus->flash_gen++;
        plog(s, "flashc: erase page %u", pagen);
        break;
    case 3: memset(s->flashc.pagebuf, 0xff, FLASH_PAGE); break;   /* CPB */
    case 13:                                                      /* EUP: erase user page */
        memset(userpage, 0xff, USERPAGE_SIZE);
        break;
    case 14:                                                      /* WUP: write user page */
        for (uint32_t i = 0; i < USERPAGE_SIZE; i++)
            userpage[i] &= s->flashc.pagebuf[i];
        memset(s->flashc.pagebuf, 0xff, FLASH_PAGE);
        break;
    case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 15: case 16: case 17:
        break;                                                    /* lock/fuse/quick-read commands: no-ops */
    default:
        plog(s, "flashc: unknown command %u", cmd);
    }
}

/* Writes into the flash address range land in the page buffer, not the array. */
static void flashc_pagebuf_write(struct soc *s, uint32_t addr, uint32_t val, int size)
{
    uint32_t off = addr & (FLASH_PAGE - 1);
    s->flashc.pagebuf_user = addr >= USERPAGE_BASE;
    if (!s->flashc.pagebuf_user)
        s->flashc.pagebuf_page = (addr - FLASH_BASE) / FLASH_PAGE;
    for (int i = size - 1; i >= 0; i--) {
        s->flashc.pagebuf[off + (uint32_t)i] = (uint8_t)val;
        val >>= 8;
    }
}

/* ---- GPIO -------------------------------------------------------------- */

enum { GPIO_GPER = 0x00, GPIO_PMR0 = 0x10, GPIO_PMR1 = 0x20, GPIO_ODER = 0x40, GPIO_OVR = 0x50, GPIO_PVR = 0x60,
       GPIO_PUER = 0x70, GPIO_ODMER = 0x80, GPIO_IER = 0x90, GPIO_IMR0 = 0xa0, GPIO_IMR1 = 0xb0, GPIO_GFER = 0xc0,
       GPIO_IFR = 0xd0 };

static uint32_t gpio_pvr(struct soc *s, int port)
{
    struct gpio_port *p = &s->gpio[port];
    /* driven outputs read back their value; everything else reads the external level */
    return (p->ovr & p->oder & p->gper) | (p->input & ~(p->oder & p->gper));
}

static void gpio_check_interrupts(struct soc *s, int port)
{
    struct gpio_port *p = &s->gpio[port];
    uint32_t pvr = gpio_pvr(s, port), changed = pvr ^ p->last_pvr;
    p->last_pvr = pvr;
    uint32_t trig = 0;
    for (int b = 0; b < 32; b++) {
        uint32_t m = BIT(b);
        if (!(changed & m) || !(p->ier & m))
            continue;
        /* IMR0/IMR1: 00 pin change, 01 rising, 10 falling */
        int mode = ((p->imr1 & m) ? 2 : 0) | ((p->imr0 & m) ? 1 : 0);
        bool rising = pvr & m;
        if (mode == 0 || (mode == 1 && rising) || (mode == 2 && !rising))
            trig |= m;
    }
    p->ifr |= trig;
    for (int line = 0; line < 4; line++) {
        uint32_t m = 0xffu << (line * 8);
        soc_irq(s, IRQ_GPIO(port * 4 + line), (p->ifr & p->ier & m) != 0);
    }
}

void soc_gpio_set_input(struct soc *s, int pin, bool level)
{
    struct gpio_port *p = &s->gpio[pin / 32];
    uint32_t m = BIT(pin % 32);
    if (level) p->input |= m;
    else p->input &= ~m;
    gpio_check_interrupts(s, pin / 32);
}

bool soc_gpio_get_output(struct soc *s, int pin)
{
    struct gpio_port *p = &s->gpio[pin / 32];
    return (p->ovr >> (pin % 32)) & 1;
}

static uint32_t gpio_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - GPIO_BASE;
    int port = (int)(off / 0x100);
    if (port > 1)
        return 0;
    struct gpio_port *p = &s->gpio[port];
    switch ((off & 0xff) & ~0xcu) {   /* S/C/T aliases read as the base register */
    case GPIO_GPER: return p->gper;
    case GPIO_PMR0: return p->pmr0;
    case GPIO_PMR1: return p->pmr1;
    case GPIO_ODER: return p->oder;
    case GPIO_OVR: return p->ovr;
    case GPIO_PVR: return gpio_pvr(s, port);
    case GPIO_PUER: return p->puer;
    case GPIO_ODMER: return p->odmer;
    case GPIO_IER: return p->ier;
    case GPIO_IMR0: return p->imr0;
    case GPIO_IMR1: return p->imr1;
    case GPIO_GFER: return p->gfer;
    case GPIO_IFR: return p->ifr;
    default: return 0;
    }
}

static void rw_sct(uint32_t *reg, uint32_t kind, uint32_t val)
{
    switch (kind) {
    case 0: *reg = val; break;
    case 4: *reg |= val; break;
    case 8: *reg &= ~val; break;
    case 0xc: *reg ^= val; break;
    }
}

static void gpio_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - GPIO_BASE;
    int port = (int)(off / 0x100);
    if (port > 1)
        return;
    struct gpio_port *p = &s->gpio[port];
    uint32_t reg = (off & 0xff) & ~0xcu, kind = off & 0xc;
    uint32_t old_out = p->ovr & p->oder & p->gper;
    switch (reg) {
    case GPIO_GPER: rw_sct(&p->gper, kind, val); break;
    case GPIO_PMR0: rw_sct(&p->pmr0, kind, val); break;
    case GPIO_PMR1: rw_sct(&p->pmr1, kind, val); break;
    case GPIO_ODER: rw_sct(&p->oder, kind, val); break;
    case GPIO_OVR: rw_sct(&p->ovr, kind, val); break;
    case GPIO_PUER: rw_sct(&p->puer, kind, val); break;
    case GPIO_ODMER: rw_sct(&p->odmer, kind, val); break;
    case GPIO_IER: rw_sct(&p->ier, kind, val); break;
    case GPIO_IMR0: rw_sct(&p->imr0, kind, val); break;
    case GPIO_IMR1: rw_sct(&p->imr1, kind, val); break;
    case GPIO_GFER: rw_sct(&p->gfer, kind, val); break;
    case GPIO_IFR:
        if (kind == 8) p->ifr &= ~val;   /* IFRC */
        break;
    default: return;
    }
    uint32_t new_out = p->ovr & p->oder & p->gper, diff = old_out ^ new_out;
    if (diff && s->board && s->board->gpio_out)
        for (int b = 0; b < 32; b++)
            if (diff & BIT(b))
                s->board->gpio_out(s, port * 32 + b, (new_out >> b) & 1);
    gpio_check_interrupts(s, port);
}

/* ---- TC ---------------------------------------------------------------- */

enum { TC_CCR = 0x00, TC_CMR = 0x04, TC_CV = 0x10, TC_RA = 0x14, TC_RB = 0x18, TC_RC = 0x1c, TC_SR = 0x20, TC_IER = 0x24,
       TC_IDR = 0x28, TC_IMR = 0x2c, TC_BCR = 0xc0, TC_BMR = 0xc4 };

static uint32_t tc_clock_div(struct soc *s, int ch)
{
    static const uint32_t divs[8] = { 1, 2, 8, 32, 128, 1, 1, 1 };
    return divs[s->tc[ch].cmr & 7];
}

static void tc_update_irq(struct soc *s, int ch)
{
    soc_irq(s, IRQ_TC(ch), (s->tc[ch].sr & s->tc[ch].imr & 0xff) != 0);
}

/* Advance channel counters to the current cycle. */
static void tc_tick(struct soc *s)
{
    for (int ch = 0; ch < 3; ch++) {
        struct tc_channel *t = &s->tc[ch];
        if (!t->clken)
            continue;
        uint32_t div = tc_clock_div(s, ch);
        /* cycles per timer tick; PBA runs at the CPU clock on these boards */
        uint64_t cyc_per_tick = (uint64_t)div * s->cpu_hz / s->pba_hz;
        if (!cyc_per_tick)
            cyc_per_tick = 1;
        while (t->next_tick <= s->cpu->cycles) {
            t->next_tick += cyc_per_tick;
            t->cv = (t->cv + 1) & 0xffff;
            bool wave = t->cmr & BIT(15);
            uint32_t wavsel = (t->cmr >> 13) & 3;
            bool rc_trig = wave ? (wavsel == 2 || wavsel == 3) : (t->cmr & BIT(14));
            if (t->cv == t->rc) {
                t->sr |= BIT(4);   /* CPCS */
                if (rc_trig)
                    t->cv = 0;
                if (t->cmr & BIT(6) && wave) t->clken = false;   /* CPCSTOP */
            }
            if (t->cv == 0 && !rc_trig)
                t->sr |= BIT(0);   /* COVFS */
            if (t->cv == t->ra) t->sr |= BIT(2);
            if (t->cv == t->rb) t->sr |= BIT(3);
        }
        tc_update_irq(s, ch);
        if (t->next_tick < s->next_event)
            s->next_event = t->next_tick;
    }
}

static uint32_t tc_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - TC_BASE;
    if (off >= 0xc0)
        return 0;
    int ch = (int)(off / 0x40);
    struct tc_channel *t = &s->tc[ch];
    tc_tick(s);
    switch (off & 0x3f) {
    case TC_CMR: return t->cmr;
    case TC_CV: return t->cv;
    case TC_RA: return t->ra;
    case TC_RB: return t->rb;
    case TC_RC: return t->rc;
    case TC_SR: {
        uint32_t v = t->sr | (t->clken ? BIT(16) : 0);
        t->sr = 0;            /* status bits clear on read */
        tc_update_irq(s, ch);
        return v;
    }
    case TC_IMR: return t->imr;
    default: return 0;
    }
}

static void tc_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - TC_BASE;
    if (off == TC_BCR) {
        if (val & 1)
            for (int ch = 0; ch < 3; ch++)
                if (s->tc[ch].clken) s->tc[ch].cv = 0;
        return;
    }
    if (off >= 0xc0)
        return;
    int ch = (int)(off / 0x40);
    struct tc_channel *t = &s->tc[ch];
    tc_tick(s);
    switch (off & 0x3f) {
    case TC_CCR:
        if (val & BIT(0)) {
            t->clken = true;
            t->next_tick = s->cpu->cycles + 1;
            if (t->next_tick < s->next_event) s->next_event = t->next_tick;
        }
        if (val & BIT(1)) t->clken = false;
        if (val & BIT(2)) t->cv = 0;
        break;
    case TC_CMR: t->cmr = val; break;
    case TC_RA: t->ra = val & 0xffff; break;
    case TC_RB: t->rb = val & 0xffff; break;
    case TC_RC: t->rc = val & 0xffff; break;
    case TC_IER: t->imr |= val; tc_update_irq(s, ch); break;
    case TC_IDR: t->imr &= ~val; tc_update_irq(s, ch); break;
    }
}

/* ---- SPI ---------------------------------------------------------------- */

enum { SPI_CR = 0x00, SPI_MR = 0x04, SPI_RDR = 0x08, SPI_TDR = 0x0c, SPI_SR = 0x10, SPI_IER = 0x14, SPI_IDR = 0x18,
       SPI_IMR = 0x1c, SPI_CSR0 = 0x30 };

static int spi_pcs_to_cs(uint32_t pcs)
{
    /* PCS is active-low one-hot-ish: 0xxx → 0, 10xx → 1, 110x → 2, 1110 → 3 */
    if (!(pcs & 1)) return 0;
    if (!(pcs & 2)) return 1;
    if (!(pcs & 4)) return 2;
    if (!(pcs & 8)) return 3;
    return -1;
}

static void spi_select(struct soc *s, int cs)
{
    if (cs == s->spi.cur_cs)
        return;
    if (s->spi.cur_cs >= 0 && s->board && s->board->spi_cs_change)
        s->board->spi_cs_change(s, s->spi.cur_cs, false);
    s->spi.cur_cs = cs;
    if (cs >= 0 && s->board && s->board->spi_cs_change)
        s->board->spi_cs_change(s, cs, true);
}

static uint32_t spi_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    switch (addr - SPI_BASE) {
    case SPI_MR: return s->spi.mr;
    case SPI_RDR: {
        uint32_t v = s->spi.rdr;
        s->spi.rdrf = false;
        return v;
    }
    case SPI_SR: {
        uint32_t v = BIT(1) | BIT(9);   /* TDRE, TXEMPTY: transfers complete instantly */
        if (s->spi.rdrf) v |= BIT(0);
        if (s->spi.enabled) v |= BIT(16);
        return v;
    }
    case SPI_IMR: return s->spi.imr;
    case SPI_CSR0: case SPI_CSR0 + 4: case SPI_CSR0 + 8: case SPI_CSR0 + 12:
        return s->spi.csr[(addr - SPI_BASE - SPI_CSR0) / 4];
    default: return 0;
    }
}

static void spi_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - SPI_BASE;
    switch (off) {
    case SPI_CR:
        if (val & BIT(0)) s->spi.enabled = true;
        if (val & BIT(1)) s->spi.enabled = false;
        if (val & BIT(7)) { s->spi.enabled = false; s->spi.mr = 0; }
        if (val & BIT(24)) spi_select(s, -1);   /* LASTXFER */
        break;
    case SPI_MR: s->spi.mr = val; break;
    case SPI_TDR: {
        bool ps = s->spi.mr & BIT(1);
        uint32_t pcs = ps ? (val >> 16) & 0xf : (s->spi.mr >> 16) & 0xf;
        int cs = spi_pcs_to_cs(pcs);
        spi_select(s, cs);
        uint32_t csr = cs >= 0 ? s->spi.csr[cs] : 0;
        int bits = 8 + (int)((csr >> 4) & 0xf);
        uint32_t data = val & ((bits >= 32) ? 0xffffffffu : (BIT(bits) - 1));
        uint32_t miso = 0;
        if (cs >= 0 && s->board && s->board->spi_xfer)
            miso = s->board->spi_xfer(s, cs, data, bits);
        s->spi.rdr = miso | (pcs << 16);
        s->spi.rdrf = true;
        /* chip select is released after the transfer unless CSAAT holds it */
        bool csaat = csr & BIT(3);
        if ((val & BIT(24)) || !csaat)
            spi_select(s, -1);
        break;
    }
    case SPI_IER: s->spi.imr |= val; break;
    case SPI_IDR: s->spi.imr &= ~val; break;
    case SPI_CSR0: case SPI_CSR0 + 4: case SPI_CSR0 + 8: case SPI_CSR0 + 12:
        s->spi.csr[(off - SPI_CSR0) / 4] = val;
        break;
    }
}

/* ---- USART --------------------------------------------------------------- */

enum { US_CR = 0x00, US_MR = 0x04, US_IER = 0x08, US_IDR = 0x0c, US_IMR = 0x10, US_CSR = 0x14, US_RHR = 0x18, US_THR = 0x1c,
       US_BRGR = 0x20 };

static void usart_update_irq(struct soc *s, int n)
{
    struct usart *u = &s->usart[n];
    uint32_t csr = BIT(1) | BIT(9) | (u->rxrdy ? BIT(0) : 0);
    static const int irqs[3] = { IRQ_USART0, IRQ_USART1, IRQ_USART2 };
    soc_irq(s, irqs[n], (csr & u->imr) != 0);
}

void soc_usart_rx(struct soc *s, int n, uint8_t byte)
{
    s->usart[n].rhr = byte;
    s->usart[n].rxrdy = true;
    usart_update_irq(s, n);
}

static uint32_t usart_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    int n = (int)((addr - USART0_BASE) / 0x400);
    struct usart *u = &s->usart[n];
    switch (addr & 0x3ff) {
    case US_MR: return u->mr;
    case US_IMR: return u->imr;
    case US_CSR: return BIT(1) | BIT(9) | (u->rxrdy ? BIT(0) : 0);
    case US_RHR: u->rxrdy = false; usart_update_irq(s, n); return u->rhr;
    case US_BRGR: return u->brgr;
    default: return 0;
    }
}

static void usart_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    int n = (int)((addr - USART0_BASE) / 0x400);
    struct usart *u = &s->usart[n];
    switch (addr & 0x3ff) {
    case US_CR: u->cr = val; break;
    case US_MR: u->mr = val; break;
    case US_IER: u->imr |= val; usart_update_irq(s, n); break;
    case US_IDR: u->imr &= ~val; usart_update_irq(s, n); break;
    case US_THR:
        if (s->board && s->board->usart_tx)
            s->board->usart_tx(s, n, (uint8_t)val);
        break;
    case US_BRGR: u->brgr = val; break;
    }
}

/* ---- TWI ---------------------------------------------------------------------- */

enum { TWI_CR = 0x00, TWI_MMR = 0x04, TWI_SMR = 0x08, TWI_IADR = 0x0c, TWI_CWGR = 0x10, TWI_SR = 0x20, TWI_IER = 0x24,
       TWI_IDR = 0x28, TWI_IMR = 0x2c, TWI_RHR = 0x30, TWI_THR = 0x34 };
#define TWI_TXCOMP BIT(0)
#define TWI_RXRDY  BIT(1)
#define TWI_TXRDY  BIT(2)
#define TWI_SVREAD BIT(3)
#define TWI_SVACC  BIT(4)
#define TWI_NACK   BIT(8)
#define TWI_EOSACC BIT(11)

static uint32_t twi_status(struct twi *t)
{
    return (t->txcomp ? TWI_TXCOMP : 0) | (t->rxrdy ? TWI_RXRDY : 0) | (t->txrdy ? TWI_TXRDY : 0) |
           (t->svread ? TWI_SVREAD : 0) | (t->svacc ? TWI_SVACC : 0) | (t->nack ? TWI_NACK : 0) |
           (t->eosacc ? TWI_EOSACC : 0);
}

static void twi_update_irq(struct soc *s)
{
    soc_irq(s, IRQ_TWI, (twi_status(&s->twi) & s->twi.imr) != 0);
}

/* the leader write finishes: the hardware sends STOP once THR runs dry */
static void twi_master_write_done(struct soc *s)
{
    struct twi *t = &s->twi;
    if (!t->tx_active)
        return;
    t->tx_active = false;
    int rc = -1;
    if (s->i2c.write)
        rc = s->i2c.write(s->i2c.ctx, (uint8_t)((t->mmr >> 16) & 0x7f), t->tx, t->txlen);
    if (rc != 0)
        t->nack = true;
    t->txlen = 0;
    t->txcomp = true;
    twi_update_irq(s);
}

static void twi_master_read_start(struct soc *s)
{
    struct twi *t = &s->twi;
    uint8_t addr = (uint8_t)((t->mmr >> 16) & 0x7f);
    t->rxlen = s->i2c.read ? s->i2c.read(s->i2c.ctx, addr, t->rx, (int)sizeof t->rx) : -1;
    t->rxpos = 0;
    if (t->rxlen < 0) {
        t->rxlen = 0;
        t->nack = true;
        t->txcomp = true;
    } else {
        t->rx_active = true;
        t->rxrdy = t->rxlen > 0;
        if (!t->rxlen)
            t->txcomp = true;
    }
    twi_update_irq(s);
}

bool soc_twi_slave_write(struct soc *s, uint8_t addr, const uint8_t *data, int len)
{
    struct twi *t = &s->twi;
    if (!t->sven || addr != ((t->smr >> 16) & 0x7f) || len <= 0 || len > (int)sizeof t->sbuf)
        return false;
    memcpy(t->sbuf, data, (size_t)len);
    t->slen = len;
    t->spos = 0;
    t->slave_rx = true;
    t->slave_done = false;
    t->svacc = true;
    t->svread = false;
    t->rxrdy = true;   /* first byte is in RHR */
    twi_update_irq(s);
    return true;
}

bool soc_twi_slave_read(struct soc *s, uint8_t addr, int len)
{
    struct twi *t = &s->twi;
    if (!t->sven || addr != ((t->smr >> 16) & 0x7f) || len <= 0 || len > (int)sizeof t->sbuf)
        return false;
    t->swant = len;
    t->slen = 0;
    t->slave_tx = true;
    t->slave_done = false;
    t->svacc = true;
    t->svread = true;
    t->txrdy = true;
    twi_update_irq(s);
    return true;
}

bool soc_twi_slave_done(struct soc *s) { return s->twi.slave_done; }

int soc_twi_slave_data(struct soc *s, uint8_t *out, int max)
{
    int n = s->twi.slen < max ? s->twi.slen : max;
    memcpy(out, s->twi.sbuf, (size_t)n);
    return n;
}

int soc_twi_slave_addr(struct soc *s)
{
    return s->twi.sven ? (int)((s->twi.smr >> 16) & 0x7f) : -1;
}

static void twi_debug(struct soc *s, const char *what, uint32_t v)
{
    static int on = -1;
    if (on < 0) on = getenv("EMU_TWI_DEBUG") != NULL;
    if (!on) return;
    struct twi *t = &s->twi;
    char sym[96];
    fprintf(stderr, "twi %-6s %08x sr=%03x imr=%03x %s%s%s slen=%d spos=%d @%s\n", what, v, twi_status(t), t->imr,
            t->slave_rx ? "RX " : "", t->slave_tx ? "TX " : "", t->slave_done ? "DONE " : "", t->slen, t->spos,
            soc_symbol(s, s->cpu->pc, sym, sizeof sym));
}

static uint32_t twi_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    struct twi *t = &s->twi;
    twi_debug(s, "rd", addr - TWI_BASE);
    switch (addr - TWI_BASE) {
    case TWI_MMR: return t->mmr;
    case TWI_SMR: return t->smr;
    case TWI_IADR: return t->iadr;
    case TWI_CWGR: return t->cwgr;
    case TWI_SR: {
        uint32_t v = twi_status(t);
        /* clear-on-read bits */
        if (t->eosacc) {
            t->eosacc = false;
            t->slave_done = true;
        }
        t->nack = false;
        t->txcomp = false;
        if (t->eosacc_next) {
            /* the leader's STOP arrives after the NACK the ISR just saw */
            t->eosacc_next = false;
            t->eosacc = true;
        }
        twi_update_irq(s);
        return v;
    }
    case TWI_IMR: return t->imr;
    case TWI_RHR: {
        uint8_t v = 0xff;
        if (t->slave_rx) {
            v = t->sbuf[t->spos < t->slen ? t->spos : t->slen - 1];
            if (t->spos < t->slen)
                t->spos++;
            if (t->spos >= t->slen) {
                /* STOP from the leader */
                t->rxrdy = false;
                t->svacc = false;
                t->slave_rx = false;
                t->eosacc = true;
            }
        } else if (t->rx_active) {
            v = t->rxpos < t->rxlen ? t->rx[t->rxpos++] : 0xff;
            if (t->rxpos >= t->rxlen) {
                t->rxrdy = false;
                t->rx_active = false;
                t->txcomp = true;
            }
        }
        twi_update_irq(s);
        return v;
    }
    default: return 0;
    }
}

static void twi_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    struct twi *t = &s->twi;
    twi_debug(s, "wr", (addr - TWI_BASE) << 24 | (val & 0xffffff));
    switch (addr - TWI_BASE) {
    case TWI_CR:
        if (val & BIT(7)) {   /* SWRST */
            uint32_t cwgr = t->cwgr;
            memset(t, 0, sizeof *t);
            t->cwgr = cwgr;
            t->txrdy = true;
            t->txcomp = true;
        }
        if (val & BIT(2)) { t->msen = true; t->txrdy = true; }
        if (val & BIT(3)) t->msen = false;
        if (val & BIT(4)) t->sven = true;
        if (val & BIT(5)) t->sven = false;
        if ((val & BIT(0)) && t->msen && (t->mmr & BIT(12)))   /* START of a leader read */
            twi_master_read_start(s);
        if ((val & BIT(1)) && t->tx_active)                     /* explicit STOP */
            twi_master_write_done(s);
        twi_update_irq(s);
        break;
    case TWI_MMR: t->mmr = val; break;
    case TWI_SMR: t->smr = val; break;
    case TWI_IADR: t->iadr = val; break;
    case TWI_CWGR: t->cwgr = val; break;
    case TWI_IER:
        t->imr |= val;
        /* the ASF leader write enables TXCOMP after its last byte: that is when
         * the real controller runs out of data and sends STOP */
        if ((val & TWI_TXCOMP) && t->tx_active)
            twi_master_write_done(s);
        twi_update_irq(s);
        break;
    case TWI_IDR: t->imr &= ~val; twi_update_irq(s); break;
    case TWI_THR:
        if (t->slave_tx) {
            if (t->slen < (int)sizeof t->sbuf)
                t->sbuf[t->slen++] = (uint8_t)val;
            if (t->slen >= t->swant) {
                /* the leader NACKs the last byte, then stops */
                t->slave_tx = false;
                t->svacc = false;
                t->nack = true;
                t->eosacc_next = true;
            }
        } else if (t->msen) {
            if (!t->tx_active) {
                t->tx_active = true;
                t->txlen = 0;
                t->txcomp = false;
            }
            if (t->txlen < (int)sizeof t->tx)
                t->tx[t->txlen++] = (uint8_t)val;
            t->txrdy = true;   /* byte accepted immediately */
        }
        twi_update_irq(s);
        break;
    }
}

/* ---- ADC ---------------------------------------------------------------- */

enum { ADC_CR = 0x00, ADC_MR = 0x04, ADC_CHER = 0x10, ADC_CHDR = 0x14, ADC_CHSR = 0x18, ADC_SR = 0x1c, ADC_LCDR = 0x20,
       ADC_IER = 0x24, ADC_IDR = 0x28, ADC_IMR = 0x2c, ADC_CDR0 = 0x30 };

static uint32_t adc_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    uint32_t off = addr - ADC_BASE;
    if (off >= ADC_CDR0 && off < ADC_CDR0 + 32) {
        int ch = (int)((off - ADC_CDR0) / 4);
        s->adc.sr &= ~BIT(ch);
        return s->adc.cdr[ch];
    }
    switch (off) {
    case ADC_MR: return s->adc.mr;
    case ADC_CHSR: return s->adc.cher;
    case ADC_SR: return s->adc.sr;
    case ADC_IMR: return s->adc.imr;
    default: return 0;
    }
}

static void adc_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    switch (addr - ADC_BASE) {
    case ADC_CR:
        if (val & BIT(1)) {
            for (int ch = 0; ch < 8; ch++) {
                if (!(s->adc.cher & BIT(ch)))
                    continue;
                s->adc.cdr[ch] = s->board && s->board->adc_sample ? s->board->adc_sample(s, ch) & 0x3ff : 0;
                s->adc.sr |= BIT(ch) | BIT(16);
            }
        }
        break;
    case ADC_MR: s->adc.mr = val; break;
    case ADC_CHER: s->adc.cher |= val; break;
    case ADC_CHDR: s->adc.cher &= ~val; break;
    case ADC_IER: s->adc.imr |= val; break;
    case ADC_IDR: s->adc.imr &= ~val; break;
    }
}

/* ---- register-file stubs --------------------------------------------------- */

static uint32_t stub_read(void *ctx, uint32_t addr, int size)
{
    struct stub *st = ctx;
    return st->regs[((addr - st->base) & 0xfff) / 4];
}

static void stub_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct stub *st = ctx;
    st->regs[((addr - st->base) & 0xfff) / 4] = val;
}

/* USBB: just enough for uhc_start() to run; USBSTA.CLKUSABLE reads set */
static uint32_t usbb_read(void *ctx, uint32_t addr, int size)
{
    struct stub *st = ctx;
    uint32_t off = addr - USBB_BASE;
    if (off == 0x804) return st->regs[0x804 / 4] | BIT(14);
    if (off == 0x818) return 0x310;          /* UVERS */
    if (off == 0x81c) return 0x7;            /* UFEATURES: 7 pipes */
    return st->regs[(off & 0xfff) / 4];
}

static void usbb_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct stub *st = ctx;
    uint32_t off = addr - USBB_BASE;
    /* xxxCLR / xxxSET aliases */
    if (off == 0x808) { st->regs[0x804 / 4] &= ~val; return; }
    if (off == 0x80c) { st->regs[0x804 / 4] |= val; return; }
    if (off == 0x408) { st->regs[0x404 / 4] &= ~val; return; }
    if (off == 0x40c) { st->regs[0x404 / 4] |= val; return; }
    if (off == 0x414) { st->regs[0x410 / 4] &= ~val; return; }
    if (off == 0x418) { st->regs[0x410 / 4] |= val; return; }
    st->regs[(off & 0xfff) / 4] = val;
}

/* ---- emulator test port (not real hardware) ------------------------------- */

#define TESTPORT_BASE 0xFFFF5000u

static uint32_t testport_read(void *ctx, uint32_t addr, int size)
{
    struct soc *s = ctx;
    if (addr - TESTPORT_BASE == 8) return (uint32_t)s->cpu->cycles;
    return 0;
}

static void testport_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct soc *s = ctx;
    switch (addr - TESTPORT_BASE) {
    case 0: fputc((int)val, stdout); fflush(stdout); break;
    case 4:
        s->cpu->exit_code = (int)val;
        s->cpu->stop = STOP_HOST;
        snprintf(s->cpu->stop_msg, sizeof s->cpu->stop_msg, "test exited with code %d", (int)val);
        break;
    }
}

static const struct mmio_ops testport_ops = { testport_read, testport_write };

/* ---- logging wrapper ------------------------------------------------------- */

struct logged {
    struct soc *s;
    const char *name;
    const struct mmio_ops *ops;
    void *ctx;
};

static uint32_t logged_read(void *ctx, uint32_t addr, int size)
{
    struct logged *l = ctx;
    uint32_t v = l->ops->read(l->ctx, addr, size);
    plog(l->s, "%s rd%d %08x -> %08x", l->name, size * 8, addr, v);
    return v;
}

static void logged_write(void *ctx, uint32_t addr, uint32_t val, int size)
{
    struct logged *l = ctx;
    plog(l->s, "%s wr%d %08x <- %08x", l->name, size * 8, addr, val);
    l->ops->write(l->ctx, addr, val, size);
}

static const struct mmio_ops logged_ops = { logged_read, logged_write };

static void map(struct soc *s, const char *name, uint32_t base, uint32_t size, const struct mmio_ops *ops, void *ctx)
{
    struct logged *l = calloc(1, sizeof *l);
    *l = (struct logged){ s, name, ops, ctx };
    bus_map(s->bus, base, size, &logged_ops, l, name);
}

static struct soc *the_soc;
static void flash_write_hook(struct bus *b, uint32_t addr, uint32_t val, int size);

static const struct mmio_ops intc_ops = { intc_read, intc_write };
static const struct mmio_ops pm_ops = { pm_read, pm_write };
static const struct mmio_ops flashc_ops = { flashc_read, flashc_write };
static const struct mmio_ops gpio_ops = { gpio_read, gpio_write };
static const struct mmio_ops tc_ops = { tc_read, tc_write };
static const struct mmio_ops spi_ops = { spi_read, spi_write };
static const struct mmio_ops usart_ops = { usart_read, usart_write };
static const struct mmio_ops twi_ops = { twi_read, twi_write };
static const struct mmio_ops adc_ops = { adc_read, adc_write };
static const struct mmio_ops stub_ops = { stub_read, stub_write };
static const struct mmio_ops usbb_ops = { usbb_read, usbb_write };

static void init_stub(struct soc *s, struct stub *st, const char *name, uint32_t base, uint32_t size, const struct mmio_ops *ops)
{
    st->name = name;
    st->base = base;
    map(s, name, base, size, ops, st);
}

struct soc *soc_new(void)
{
    struct soc *s = calloc(1, sizeof *s);
    the_soc = s;
    s->bus = bus_new();
    s->bus->flash_write_hook = flash_write_hook;
    s->cpu = cpu_new(s->bus);
    s->cpu->irq = (struct irq_source){ intc_pending, s, &s->intc.pending };
    s->cpu_hz = s->pba_hz = 115000;   /* slow clock until the PM is programmed */
    s->spi.cur_cs = -1;
    /* unconnected inputs idle high (pull-ups); boards drive the ones they use */
    s->gpio[0].input = s->gpio[1].input = 0xffffffffu;
    s->gpio[0].last_pvr = s->gpio[1].last_pvr = 0xffffffffu;
    s->twi.txrdy = s->twi.txcomp = true;
    s->next_event = UINT64_MAX;
    memset(s->flashc.pagebuf, 0xff, sizeof s->flashc.pagebuf);

    map(s, "intc", INTC_BASE, 0x400, &intc_ops, s);
    map(s, "pm", PM_BASE, 0x240, &pm_ops, s);
    map(s, "flashc", FLASHC_BASE, 0x400, &flashc_ops, s);
    map(s, "gpio", GPIO_BASE, 0x200, &gpio_ops, s);
    map(s, "tc", TC_BASE, 0x100, &tc_ops, s);
    map(s, "spi", SPI_BASE, 0x100, &spi_ops, s);
    map(s, "usart", USART0_BASE, 0xc00, &usart_ops, s);
    map(s, "twi", TWI_BASE, 0x100, &twi_ops, s);
    map(s, "adc", ADC_BASE, 0x100, &adc_ops, s);
    init_stub(s, &s->usbb, "usbb", USBB_BASE, 0x1000, &usbb_ops);
    init_stub(s, &s->hmatrix, "hmatrix", HMATRIX_BASE, 0x400, &stub_ops);
    init_stub(s, &s->pdca, "pdca", PDCA_BASE, 0x800, &stub_ops);
    init_stub(s, &s->eic, "eic", EIC_BASE, 0x80, &stub_ops);
    init_stub(s, &s->wdt, "wdt", WDT_BASE, 0x10, &stub_ops);
    init_stub(s, &s->rtc, "rtc", RTC_BASE, 0x30, &stub_ops);
    init_stub(s, &s->pwm, "pwm", PWM_BASE, 0x400, &stub_ops);
    init_stub(s, &s->ssc, "ssc", SSC_BASE, 0x400, &stub_ops);
    bus_map(s->bus, TESTPORT_BASE, 0x100, &testport_ops, s, "testport");
    return s;
}

static void flash_write_hook(struct bus *b, uint32_t addr, uint32_t val, int size)
{
    flashc_pagebuf_write(the_soc, addr, val, size);
}

void soc_run(struct soc *s, uint64_t cycles)
{
    uint64_t end = s->cpu->cycles + cycles;
    while (s->cpu->cycles < end && !s->cpu->stop) {
        if (s->cpu->cycles >= s->next_event) {
            s->next_event = UINT64_MAX;
            tc_tick(s);
        }
        cpu_step(s->cpu);
    }
}

void soc_report(struct soc *s)
{
    fprintf(stderr, "clocks: cpu %u Hz, pba %u Hz; elapsed %.3f ms\n", s->cpu_hz, s->pba_hz,
            s->cpu_hz ? 1000.0 * (double)s->cpu->cycles / s->cpu_hz : 0.0);
}
