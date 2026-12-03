#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "bus.h"
#include "cpu.h"
#include "elf.h"

/* AT32UC3B0512 peripheral base addresses */
#define USBB_BASE     0xFFFE0000u
#define HMATRIX_BASE  0xFFFE1000u
#define FLASHC_BASE   0xFFFE1400u
#define PDCA_BASE     0xFFFF0000u
#define INTC_BASE     0xFFFF0800u
#define PM_BASE       0xFFFF0C00u
#define RTC_BASE      0xFFFF0D00u
#define WDT_BASE      0xFFFF0D30u
#define EIC_BASE      0xFFFF0D80u
#define GPIO_BASE     0xFFFF1000u
#define USART0_BASE   0xFFFF1400u
#define USART1_BASE   0xFFFF1800u
#define USART2_BASE   0xFFFF1C00u
#define SPI_BASE      0xFFFF2400u
#define TWI_BASE      0xFFFF2C00u
#define PWM_BASE      0xFFFF3000u
#define SSC_BASE      0xFFFF3400u
#define TC_BASE       0xFFFF3800u
#define ADC_BASE      0xFFFF3C00u
#define USBB_SLAVE_BASE 0xD0000000u
#define GPIO_LOCAL_BASE 0x40000000u

/* IRQ numbers (group * 32 + line) */
#define IRQ_COMPARE   0
#define IRQ_EIC(n)    (32 + (n))
#define IRQ_PM        41
#define IRQ_GPIO(n)   (64 + (n))
#define IRQ_PDCA(n)   (96 + (n))
#define IRQ_FLASHC    128
#define IRQ_USART0    160
#define IRQ_USART1    192
#define IRQ_USART2    224
#define IRQ_SPI       288
#define IRQ_TWI       352
#define IRQ_TC(n)     (448 + (n))
#define IRQ_ADC       480
#define IRQ_USBB      544

#define INTC_GROUPS 64

struct soc;

/* A board attaches devices to the SoC through these hooks. */
struct board_ops {
    /* SPI byte transfer to the chip selected by `cs`; returns the MISO data */
    uint32_t (*spi_xfer)(struct soc *s, int cs, uint32_t mosi, int bits);
    void (*spi_cs_change)(struct soc *s, int cs, bool selected);
    /* a GPIO output pin changed */
    void (*gpio_out)(struct soc *s, int pin, bool level);
    /* ADC conversion requested on a channel; returns the 10-bit sample */
    uint32_t (*adc_sample)(struct soc *s, int channel);
    /* a byte left the USART */
    void (*usart_tx)(struct soc *s, int usart, uint8_t byte);
};

struct intc {
    uint32_t ipr[INTC_GROUPS];
    uint32_t irr[INTC_GROUPS];   /* current request lines */
    uint32_t icr[4];
    uint64_t pending;            /* bit g set when irr[g] != 0 */
};

struct gpio_port {
    uint32_t gper, pmr0, pmr1, oder, ovr, puer, odmer, ier, imr0, imr1, gfer, ifr;
    uint32_t input;   /* external pin levels for pins driven from outside */
    uint32_t last_pvr;
};

struct tc_channel {
    uint32_t cmr, ra, rb, rc, sr, imr;
    uint32_t cv;
    bool clken;
    uint64_t next_tick;     /* cpu cycle of the next counter increment */
};

struct spi {
    uint32_t mr, csr[4], imr;
    uint32_t rdr;
    bool enabled, rdrf;
    int cur_cs;             /* -1 when none selected */
};

struct usart {
    uint32_t mr, brgr, imr, cr;
    bool rxrdy;
    uint8_t rhr;
    int idx;
};

/* TWI as the ASF driver uses it: interrupt driven on both sides. Leader
 * transactions are completed against `i2c` (the emulator's device table and
 * rack); follower transactions are injected with soc_twi_slave_*(). */
struct twi {
    uint32_t mmr, smr, iadr, cwgr, imr;
    bool msen, sven;
    /* status bits */
    bool txcomp, rxrdy, txrdy, svread, svacc, nack, eosacc;
    bool eosacc_next;   /* the STOP after a NACKed byte: EOSACC shows on the next status read */
    /* leader write in progress: bytes written to THR */
    uint8_t tx[64];
    int txlen;
    bool tx_active;
    /* leader read: bytes to hand out through RHR */
    uint8_t rx[64];
    int rxlen, rxpos;
    bool rx_active;
    /* follower transaction injected from outside */
    uint8_t sbuf[64];
    int slen, spos, swant;
    bool slave_rx, slave_tx, slave_done;
};

struct i2c_ops {
    /* a leader write/read by this module; return 0 when a device answered */
    int (*write)(void *ctx, uint8_t addr, const uint8_t *data, int len);
    int (*read)(void *ctx, uint8_t addr, uint8_t *buf, int maxlen);
    void *ctx;
};

struct adc {
    uint32_t mr, cher, imr, sr;
    uint32_t cdr[8];
};

struct flashc {
    uint32_t fcr;
    uint8_t pagebuf[512];
    uint32_t pagebuf_page;   /* page the buffer was last written for */
    bool pagebuf_user;       /* ... and whether that was the user page */
};

struct stub {
    const char *name;
    uint32_t base;
    uint32_t regs[1024];
};

struct soc {
    struct bus *bus;
    struct cpu *cpu;
    struct elf_info *elf;
    const struct board_ops *board;
    void *board_ctx;
    bool log_periph;

    uint32_t cpu_hz, pba_hz;
    struct intc intc;
    uint32_t pm_regs[0x90];
    struct flashc flashc;
    struct gpio_port gpio[2];
    struct tc_channel tc[3];
    struct spi spi;
    struct usart usart[3];
    struct twi twi;
    struct i2c_ops i2c;
    struct adc adc;
    struct stub usbb, hmatrix, pdca, eic, wdt, rtc, pwm, ssc;
    uint64_t next_event;    /* earliest cycle a timer wants attention */
};

struct soc *soc_new(void);
void soc_run(struct soc *s, uint64_t cycles);
void soc_report(struct soc *s);

/* raise/lower an interrupt request line */
void soc_irq(struct soc *s, int irq, bool level);
/* drive an input pin from the board (pin = port * 32 + bit) */
void soc_gpio_set_input(struct soc *s, int pin, bool level);
bool soc_gpio_get_output(struct soc *s, int pin);
/* feed a received byte to a USART */
void soc_usart_rx(struct soc *s, int usart, uint8_t byte);

const char *soc_symbol(struct soc *s, uint32_t addr, char *buf, size_t len);

/* follower side: start an external leader's write to / read from this module.
 * Returns false if the follower isn't enabled at `addr`. The transaction then
 * proceeds through the firmware's TWI interrupt handler as the CPU runs; it is
 * finished when soc_twi_slave_done(). */
bool soc_twi_slave_write(struct soc *s, uint8_t addr, const uint8_t *data, int len);
bool soc_twi_slave_read(struct soc *s, uint8_t addr, int len);
bool soc_twi_slave_done(struct soc *s);
/* bytes the follower returned to the last soc_twi_slave_read */
int soc_twi_slave_data(struct soc *s, uint8_t *out, int max);
/* follower address, or -1 when the follower side is off */
int soc_twi_slave_addr(struct soc *s);
