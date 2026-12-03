#include <stdlib.h>
#include <string.h>
#include "decode.h"

/* Candidate opcodes per leading halfword, in table order (first match wins,
 * as in binutils). */
static uint32_t cand_start[65537];
static uint16_t *cand;

void decode_init(void)
{
    if (cand)
        return;
    size_t n = 0, cap = 1 << 18;
    cand = malloc(cap * sizeof *cand);
    for (uint32_t hw = 0; hw < 65536; hw++) {
        cand_start[hw] = (uint32_t)n;
        for (int i = 0; i < OPC__COUNT; i++) {
            const struct avr32_opc_desc *d = &avr32_opcodes[i];
            if (((hw << 16) & d->mask & 0xffff0000u) == (d->value & 0xffff0000u)) {
                if (n == cap) {
                    cap *= 2;
                    cand = realloc(cand, cap * sizeof *cand);
                }
                cand[n++] = (uint16_t)i;
            }
        }
    }
    cand_start[65536] = (uint32_t)n;
}

static uint32_t extract(const struct avr32_ifield_desc *fd, uint32_t w)
{
    switch (fd->extract) {
    case EX_SIMPLE: return (w & fd->mask) >> fd->shift;
    case EX_BIT5C:  return ((w >> 20) & 1) | ((w >> 24) & 0x1e);
    case EX_K10:    return ((w >> 8) & 0x300) | ((w >> 20) & 0xff);
    case EX_K21:    return (w & 0xffff) | ((w >> 4) & 0x10000) | ((w >> 8) & 0x1e0000);
    case EX_CPOP:   return ((w >> 12) & 1) | ((w >> 15) & 0x1e) | ((w >> 20) & 0x60);
    case EX_K12CP:  return ((w >> 4) & 0xf00) | (w & 0xff);
    }
    return 0;
}

int decode(uint32_t word, struct insn *out)
{
    uint32_t hw = word >> 16;
    for (uint32_t c = cand_start[hw]; c < cand_start[hw + 1]; c++) {
        const struct avr32_opc_desc *d = &avr32_opcodes[cand[c]];
        if ((word & d->mask) != d->value)
            continue;
        out->opc = cand[c];
        out->size = d->size;
        out->word = word;
        for (int i = 0; i < d->nfields; i++) {
            const struct avr32_ifield_desc *fd = &avr32_ifields[d->fields[i]];
            uint32_t v = extract(fd, word);
            out->f[i] = v;
            if (v & (1u << (fd->bits - 1)))
                v |= ~0u << fd->bits;
            out->sf[i] = (int32_t)v;
        }
        return 0;
    }
    out->opc = OPC__COUNT;
    out->size = 2;
    out->word = word;
    return -1;
}

int32_t insn_sfield(const struct insn *in, int i)
{
    return in->sf[i];
}
