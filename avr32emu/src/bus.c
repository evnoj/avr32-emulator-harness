#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bus.h"

struct bus *bus_new(void)
{
    struct bus *b = calloc(1, sizeof *b);
    b->flash = malloc(FLASH_SIZE);
    b->userpage = malloc(USERPAGE_SIZE);
    b->sram = malloc(SRAM_SIZE + SCRATCH_SIZE);
    /* erased flash reads as ones; RAM contents are undefined on real hardware */
    memset(b->flash, 0xff, FLASH_SIZE);
    memset(b->userpage, 0xff, USERPAGE_SIZE);
    memset(b->sram, 0, SRAM_SIZE + SCRATCH_SIZE);
    return b;
}

void bus_map(struct bus *b, uint32_t base, uint32_t size, const struct mmio_ops *ops, void *ctx, const char *name)
{
    if (b->nmmio == MAX_MMIO) {
        fprintf(stderr, "bus: too many mmio regions\n");
        exit(1);
    }
    b->mmio[b->nmmio++] = (struct mmio_region){ base, size, ops, ctx, name };
}

static inline uint32_t get_be(const uint8_t *p, int size)
{
    switch (size) {
    case 1: return p[0];
    case 2: return (uint32_t)p[0] << 8 | p[1];
    default: return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
}

static inline void put_be(uint8_t *p, uint32_t v, int size)
{
    switch (size) {
    case 1: p[0] = (uint8_t)v; break;
    case 2: p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; break;
    default: p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    }
}

uint8_t *bus_ptr(struct bus *b, uint32_t addr, uint32_t len)
{
    if (addr >= FLASH_BASE && addr + len <= FLASH_BASE + FLASH_SIZE)
        return b->flash + (addr - FLASH_BASE);
    if (addr >= USERPAGE_BASE && addr + len <= USERPAGE_BASE + USERPAGE_SIZE)
        return b->userpage + (addr - USERPAGE_BASE);
    if (addr + len <= SRAM_BASE + SRAM_SIZE + SCRATCH_SIZE)
        return b->sram + (addr - SRAM_BASE);
    return NULL;
}

static struct mmio_region *find_mmio(struct bus *b, uint32_t addr)
{
    for (int i = 0; i < b->nmmio; i++) {
        struct mmio_region *r = &b->mmio[i];
        if (addr - r->base < r->size)
            return r;
    }
    return NULL;
}

uint32_t bus_read(struct bus *b, uint32_t addr, int size)
{
    uint8_t *p = bus_ptr(b, addr, (uint32_t)size);
    if (p)
        return get_be(p, size);
    struct mmio_region *r = find_mmio(b, addr);
    if (r)
        return r->ops->read(r->ctx, addr, size);
    b->unmapped_reads++;
    if (b->log_unmapped)
        fprintf(stderr, "bus: unmapped read%d @ %08x\n", size * 8, addr);
    b->fault = true;
    b->fault_addr = addr;
    return 0;
}

void bus_write(struct bus *b, uint32_t addr, uint32_t val, int size)
{
    if (addr + (uint32_t)size <= SRAM_BASE + SRAM_SIZE + SCRATCH_SIZE) {
        put_be(b->sram + (addr - SRAM_BASE), val, size);
        return;
    }
    if (addr >= FLASH_BASE && addr + (uint32_t)size <= FLASH_BASE + FLASH_SIZE) {
        /* Flash is written through the FLASHC page buffer */
        if (b->flash_write_hook) {
            b->flash_write_hook(b, addr, val, size);
            return;
        }
        put_be(b->flash + (addr - FLASH_BASE), val, size);
        b->flash_gen++;
        return;
    }
    if (addr >= USERPAGE_BASE && addr + (uint32_t)size <= USERPAGE_BASE + USERPAGE_SIZE) {
        if (b->flash_write_hook) {
            b->flash_write_hook(b, addr, val, size);
            return;
        }
        put_be(b->userpage + (addr - USERPAGE_BASE), val, size);
        return;
    }
    struct mmio_region *r = find_mmio(b, addr);
    if (r) {
        r->ops->write(r->ctx, addr, val, size);
        return;
    }
    b->unmapped_writes++;
    if (b->log_unmapped)
        fprintf(stderr, "bus: unmapped write%d @ %08x = %08x\n", size * 8, addr, val);
    b->fault = true;
    b->fault_addr = addr;
}
