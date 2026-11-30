#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "elf.h"

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static int sym_cmp(const void *a, const void *b)
{
    const struct elf_symbol *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

int elf_load(const char *path, struct bus *bus, struct elf_info *info)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)len);
    if (fread(d, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(d);
        return -1;
    }
    fclose(f);

    if (len < 52 || memcmp(d, "\177ELF", 4) || d[4] != 1 || d[5] != 2 || be16(d + 18) != 0xb9 /* EM_AVR32 */) {
        fprintf(stderr, "%s: not a big-endian ELF32 AVR32 file\n", path);
        free(d);
        return -1;
    }
    memset(info, 0, sizeof *info);
    info->entry = be32(d + 24);
    uint32_t phoff = be32(d + 28), shoff = be32(d + 32);
    uint16_t phentsize = be16(d + 42), phnum = be16(d + 44), shentsize = be16(d + 46), shnum = be16(d + 48);

    for (int i = 0; i < phnum; i++) {
        const uint8_t *ph = d + phoff + (uint32_t)i * phentsize;
        uint32_t type = be32(ph), offset = be32(ph + 4), paddr = be32(ph + 12), filesz = be32(ph + 16), memsz = be32(ph + 20);
        if (type != 1 /* PT_LOAD */ || memsz == 0)
            continue;
        if (info->nsegs < 16)
            info->segs[info->nsegs++] = (struct elf_segment){ be32(ph + 8), paddr, filesz, memsz };
        uint8_t *dst = bus_ptr(bus, paddr, filesz);
        if (!dst) {
            fprintf(stderr, "%s: segment at %08x (%u bytes) does not fit the memory map\n", path, paddr, filesz);
            free(d);
            return -1;
        }
        memcpy(dst, d + offset, filesz);
    }

    /* section names, for the DWARF sections */
    const uint8_t *shstr = d + shoff + (uint32_t)be16(d + 50) * shentsize;
    const char *shstrtab = (const char *)d + be32(shstr + 16);
    for (int i = 0; i < shnum; i++) {
        const uint8_t *sh = d + shoff + (uint32_t)i * shentsize;
        const char *name = shstrtab + be32(sh);
        struct elf_section sec = { d + be32(sh + 16), be32(sh + 20) };
        if (!strcmp(name, ".debug_info")) info->debug_info = sec;
        else if (!strcmp(name, ".debug_abbrev")) info->debug_abbrev = sec;
        else if (!strcmp(name, ".debug_str")) info->debug_str = sec;
    }

    /* symbols */
    for (int i = 0; i < shnum; i++) {
        const uint8_t *sh = d + shoff + (uint32_t)i * shentsize;
        if (be32(sh + 4) != 2 /* SHT_SYMTAB */)
            continue;
        uint32_t off = be32(sh + 16), size = be32(sh + 20), link = be32(sh + 24), entsize = be32(sh + 36);
        const uint8_t *strsh = d + shoff + link * shentsize;
        const char *strtab = (const char *)d + be32(strsh + 16);
        uint32_t n = size / entsize;
        info->syms = calloc(n, sizeof *info->syms);
        const char *file = NULL;
        for (uint32_t j = 0; j < n; j++) {
            const uint8_t *s = d + off + j * entsize;
            uint32_t name = be32(s), value = be32(s + 4), sz = be32(s + 8);
            int type = s[12] & 0xf, bind = s[12] >> 4;
            if (type == 4 /* FILE */) {
                const char *base = strrchr(strtab + name, '/');
                file = strdup(base ? base + 1 : strtab + name);
                continue;
            }
            if (type != 2 /* FUNC */ && type != 1 /* OBJECT */ &&
                !(type == 0 && (!strcmp(strtab + name, "_stack") || !strcmp(strtab + name, "_estack"))))
                continue;
            info->syms[info->nsyms++] = (struct elf_symbol){ strdup(strtab + name), bind == 0 ? file : NULL, value, sz };
        }
        qsort(info->syms, (size_t)info->nsyms, sizeof *info->syms, sym_cmp);
        break;
    }
    /* `d` is kept: the debug sections point into it */
    return 0;
}

const char *elf_symbolize(const struct elf_info *info, uint32_t addr, uint32_t *off)
{
    int lo = 0, hi = info->nsyms - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (info->syms[mid].addr <= addr) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (best < 0)
        return NULL;
    if (off)
        *off = addr - info->syms[best].addr;
    return info->syms[best].name;
}

uint32_t elf_lookup_in(const struct elf_info *info, const char *file, const char *name)
{
    for (int i = 0; i < info->nsyms; i++)
        if (info->syms[i].file && !strcmp(info->syms[i].file, file) && !strcmp(info->syms[i].name, name))
            return info->syms[i].addr;
    return 0;
}

uint32_t elf_lookup(const struct elf_info *info, const char *name)
{
    /* prefer a global symbol; file-local ones of the same name come second */
    uint32_t local = 0;
    for (int i = 0; i < info->nsyms; i++) {
        if (strcmp(info->syms[i].name, name))
            continue;
        if (!info->syms[i].file)
            return info->syms[i].addr;
        if (!local)
            local = info->syms[i].addr;
    }
    return local;
}
