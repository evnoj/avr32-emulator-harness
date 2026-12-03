#pragma once
#include <stdint.h>
#include "bus.h"

struct elf_symbol {
    char *name;
    const char *file;   /* source file of a local symbol, else NULL */
    uint32_t addr, size;
};

struct elf_section { const uint8_t *data; size_t len; };
struct elf_segment { uint32_t vaddr, paddr, filesz, memsz; };

struct elf_info {
    uint32_t entry;
    struct elf_symbol *syms;
    int nsyms;
    /* the file stays mapped so these point into it */
    struct elf_section debug_info, debug_abbrev, debug_str;
    struct elf_segment segs[16];
    int nsegs;
};

/* Loads PT_LOAD segments at their physical addresses. Returns 0 on success. */
int elf_load(const char *path, struct bus *bus, struct elf_info *info);
/* Nearest preceding function symbol, or NULL. `off` receives the offset. */
const char *elf_symbolize(const struct elf_info *info, uint32_t addr, uint32_t *off);
uint32_t elf_lookup(const struct elf_info *info, const char *name);
/* a local symbol of one source file (basename match), e.g. ftdi.c's rxBuf */
uint32_t elf_lookup_in(const struct elf_info *info, const char *file, const char *name);
