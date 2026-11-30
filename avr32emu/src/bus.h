#pragma once
#include <stdbool.h>
#include <stdint.h>

/* AT32UC3B0512 memory map */
#define FLASH_BASE     0x80000000u
#define FLASH_SIZE     0x00080000u
#define USERPAGE_BASE  0x80800000u
#define USERPAGE_SIZE  0x00000200u
#define SRAM_BASE      0x00000000u
#define SRAM_SIZE      0x00018000u
/* emulator-only RAM for host-side helpers; unmapped on the real chip */
#define SCRATCH_BASE   0x00018000u
#define SCRATCH_SIZE   0x00008000u

struct bus;

struct mmio_ops {
    uint32_t (*read)(void *ctx, uint32_t addr, int size);
    void (*write)(void *ctx, uint32_t addr, uint32_t val, int size);
};

struct mmio_region {
    uint32_t base, size;
    const struct mmio_ops *ops;
    void *ctx;
    const char *name;
};

#define MAX_MMIO 32

struct bus {
    uint8_t *flash;
    uint8_t *userpage;
    uint8_t *sram;
    struct mmio_region mmio[MAX_MMIO];
    int nmmio;
    /* set by a failed access; the CPU turns it into a bus error */
    bool fault;
    uint32_t fault_addr;
    /* diagnostics */
    uint64_t unmapped_reads, unmapped_writes;
    bool log_unmapped;
    /* bumped on every flash write so decode caches can drop stale entries */
    uint32_t flash_gen;
    /* when set, writes into the flash array go here (the FLASHC page buffer) */
    void (*flash_write_hook)(struct bus *b, uint32_t addr, uint32_t val, int size);
};

struct bus *bus_new(void);
void bus_map(struct bus *b, uint32_t base, uint32_t size, const struct mmio_ops *ops, void *ctx, const char *name);

/* size is 1, 2 or 4; addresses must already be aligned */
uint32_t bus_read(struct bus *b, uint32_t addr, int size);
void bus_write(struct bus *b, uint32_t addr, uint32_t val, int size);

/* Direct access for loaders and debuggers; no side effects, no faults. */
uint8_t *bus_ptr(struct bus *b, uint32_t addr, uint32_t len);
