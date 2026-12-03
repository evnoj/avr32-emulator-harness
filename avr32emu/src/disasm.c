/* objdump-compatible disassembly, following binutils' avr32-dis.c operand
 * printers so output can be diffed against the firmware .lss listings. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "decode.h"

static const char *const regname[16] = {
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
    "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc",
};
static const char bparts[4] = { 'b', 'l', 'u', 't' };

struct out {
    char *p;
    size_t left;
    int n;
};

static void emit(struct out *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(o->p, o->left, fmt, ap);
    va_end(ap);
    if (k < 0)
        return;
    if ((size_t)k >= o->left)
        k = (int)o->left - 1;
    o->p += k;
    o->left -= k;
    o->n += k;
}

/* per operand type: signed, pc-relative, alignment shift (avr32-dis.c OP table) */
struct opnd_desc { uint8_t sgn, pcrel, align; };
static const struct opnd_desc opnd_desc[OPND__COUNT] = {
    [OPND_INTREG] = {0, 0, 0}, [OPND_INTREG_PREDEC] = {0, 0, 0}, [OPND_INTREG_POSTINC] = {0, 0, 0},
    [OPND_INTREG_LSL] = {0, 0, 0}, [OPND_INTREG_LSR] = {0, 0, 0}, [OPND_INTREG_BSEL] = {0, 0, 0},
    [OPND_INTREG_HSEL] = {0, 0, 1}, [OPND_INTREG_SDISP] = {1, 0, 0}, [OPND_INTREG_SDISP_H] = {1, 0, 1},
    [OPND_INTREG_SDISP_W] = {1, 0, 2}, [OPND_INTREG_UDISP] = {0, 0, 0}, [OPND_INTREG_UDISP_H] = {0, 0, 1},
    [OPND_INTREG_UDISP_W] = {0, 0, 2}, [OPND_INTREG_INDEX] = {0, 0, 0}, [OPND_INTREG_XINDEX] = {0, 0, 0},
    [OPND_DWREG] = {0, 0, 1}, [OPND_PC_UDISP_W] = {0, 1, 2}, [OPND_SP] = {0, 0, 0},
    [OPND_SP_UDISP_W] = {0, 0, 2}, [OPND_CPNO] = {0, 0, 0}, [OPND_CPREG] = {0, 0, 0},
    [OPND_CPREG_D] = {0, 0, 1}, [OPND_UNSIGNED_CONST] = {0, 0, 0}, [OPND_UNSIGNED_CONST_W] = {0, 0, 2},
    [OPND_SIGNED_CONST] = {1, 0, 0}, [OPND_SIGNED_CONST_W] = {1, 0, 2}, [OPND_JMPLABEL] = {1, 1, 1},
    [OPND_UNSIGNED_NUMBER] = {0, 0, 0}, [OPND_UNSIGNED_NUMBER_W] = {0, 0, 2}, [OPND_REGLIST8] = {0, 0, 0},
    [OPND_REGLIST9] = {0, 0, 0}, [OPND_REGLIST16] = {0, 0, 0}, [OPND_REGLIST_LDM] = {0, 0, 0},
    [OPND_REGLIST_CP8] = {0, 0, 0}, [OPND_REGLIST_CPD8] = {0, 0, 0}, [OPND_RETVAL] = {0, 0, 0},
    [OPND_MCALL] = {1, 0, 2}, [OPND_JOSPINC] = {0, 0, 0}, [OPND_COH] = {0, 0, 0},
};

static void range(struct out *o, int first, int last, int comma, const char *pfx)
{
    if (comma)
        emit(o, ",");
    if (pfx) {
        if (first == last)
            emit(o, "%s%d", pfx, first);
        else
            emit(o, "%s%d-%s%d", pfx, first, pfx, last);
    } else if (first == last) {
        emit(o, "%s", regname[first]);
    } else {
        emit(o, "%s-%s", regname[first], regname[last]);
    }
}

static int reglist8_head(struct out *o, uint32_t mask, int *comma)
{
    int first = -1, i = 0, need = 0;
    while (i < 12) {
        if (first == -1 && (mask & 1)) {
            first = i;
        } else if (first != -1 && !(mask & 1)) {
            range(o, first, i - 1, need, NULL);
            need = 1;
            first = -1;
        }
        if (i < 8) i += 4;
        else if (i < 10) i += 2;
        else i++;
        mask >>= 1;
    }
    *comma = need;
    return first;
}

static void reglist8_tail(struct out *o, uint32_t mask, int first, int comma)
{
    int last = 11;
    if (mask & 0x20) {
        if (first == -1) first = 12;
        last = 12;
    }
    if (first != -1) {
        range(o, first, last, comma, NULL);
        comma = 1;
        first = -1;
    }
    if (mask & 0x40) {
        if (first == -1) first = 14;
        last = 14;
    }
    if (mask & 0x80) {
        if (first == -1) first = 15;
        last = 15;
    }
    if (first != -1)
        range(o, first, last, comma, NULL);
}

static void reglist16(struct out *o, uint32_t mask, int comma)
{
    int i = 0;
    while (i < 16) {
        if (mask & 1) {
            int first = i;
            while (i < 16) {
                i++;
                mask >>= 1;
                if (!(mask & 1))
                    break;
            }
            range(o, first, i - 1, comma, NULL);
            comma = 1;
        } else {
            i++;
            mask >>= 1;
        }
    }
}

static int32_t sval(const struct insn *in, int fi, int align)
{
    return insn_sfield(in, fi) * (1 << align);
}

/* Prints operand `type` using fields starting at `fi`; returns fields consumed. */
static int print_operand(struct out *o, const struct insn *in, uint32_t pc, int type, int fi)
{
    const struct opnd_desc *od = &opnd_desc[type];
    const uint32_t *f = &in->f[fi];
    switch (type) {
    case OPND_INTREG:
    case OPND_DWREG:
        emit(o, "%s", regname[(f[0] << od->align) & 15]);
        return 1;
    case OPND_INTREG_PREDEC: emit(o, "--%s", regname[f[0]]); return 1;
    case OPND_INTREG_POSTINC: emit(o, "%s++", regname[f[0]]); return 1;
    case OPND_INTREG_LSL:
        if (f[1]) emit(o, "%s<<0x%x", regname[f[0]], f[1]);
        else emit(o, "%s", regname[f[0]]);
        return 2;
    case OPND_INTREG_LSR:
        if (f[1]) emit(o, "%s>>0x%x", regname[f[0]], f[1]);
        else emit(o, "%s", regname[f[0]]);
        return 2;
    case OPND_INTREG_BSEL: emit(o, "%s:%c", regname[f[0]], bparts[f[1] & 3]); return 2;
    case OPND_INTREG_HSEL: emit(o, "%s:%c", regname[f[0]], f[1] ? 't' : 'b'); return 2;
    case OPND_INTREG_SDISP:
    case OPND_INTREG_SDISP_H:
    case OPND_INTREG_SDISP_W:
        emit(o, "%s[%d]", regname[f[0]], sval(in, fi + 1, od->align));
        return 2;
    case OPND_INTREG_UDISP:
    case OPND_INTREG_UDISP_H:
    case OPND_INTREG_UDISP_W:
        emit(o, "%s[0x%x]", regname[f[0]], f[1] << od->align);
        return 2;
    case OPND_INTREG_INDEX:
        if (f[2]) emit(o, "%s[%s<<0x%x]", regname[f[0]], regname[f[1]], f[2]);
        else emit(o, "%s[%s]", regname[f[0]], regname[f[1]]);
        return 3;
    case OPND_INTREG_XINDEX:
        emit(o, "%s[%s:%c<<2]", regname[f[0]], regname[f[1]], bparts[f[2] & 3]);
        return 3;
    case OPND_JMPLABEL: {
        uint32_t addr = (pc & (~0u << od->align)) + (uint32_t)sval(in, fi, od->align);
        emit(o, "%x", addr);
        return 1;
    }
    case OPND_PC_UDISP_W: {
        uint32_t addr = (pc & (~0u << od->align)) + (f[0] << od->align);
        emit(o, "%x", addr);
        return 1;
    }
    case OPND_SP: emit(o, "sp"); return 1;
    case OPND_SP_UDISP_W: emit(o, "sp[0x%x]", f[0] << od->align); return 1;
    case OPND_CPNO: emit(o, "cp%u", f[0]); return 1;
    case OPND_CPREG:
    case OPND_CPREG_D: emit(o, "cr%u", f[0] << od->align); return 1;
    case OPND_UNSIGNED_CONST:
    case OPND_UNSIGNED_CONST_W:
    case OPND_UNSIGNED_NUMBER:
    case OPND_UNSIGNED_NUMBER_W:
        emit(o, "0x%x", f[0] << od->align);
        return 1;
    case OPND_SIGNED_CONST:
    case OPND_SIGNED_CONST_W:
        emit(o, "%d", sval(in, fi, od->align));
        return 1;
    case OPND_REGLIST8: {
        int comma, first = reglist8_head(o, f[0], &comma);
        reglist8_tail(o, f[0], first, comma);
        return 1;
    }
    case OPND_REGLIST9: {
        uint32_t mask = f[0] >> 1;
        int comma, first = reglist8_head(o, mask, &comma);
        if ((f[0] & 0x101) == 0x101) {
            if (first != -1) {
                range(o, first, 11, comma, NULL);
                comma = 1;
            }
            range(o, 15, 15, comma, NULL);
            mask >>= 5;
            emit(o, (mask & 3) == 0 ? ",r12=0" : (mask & 3) == 1 ? ",r12=1" : ",r12=-1");
        } else {
            reglist8_tail(o, mask, first, comma);
        }
        return 1;
    }
    case OPND_REGLIST16: reglist16(o, f[0], 0); return 1;
    case OPND_REGLIST_LDM: {
        uint32_t rp = f[0], w = f[1], mask = f[2];
        if ((mask & (1 << 15)) && rp == 15) {
            emit(o, w ? "sp++" : "sp");
            for (int i = 0; i < 12;) {
                if (mask & (1u << i)) {
                    int first = i;
                    while (i < 12) {
                        i++;
                        if (!(mask & (1u << i)))
                            break;
                    }
                    range(o, first, i - 1, 1, NULL);
                } else {
                    i++;
                }
            }
            emit(o, ",pc");
            if (mask & (1 << 14)) emit(o, ",r12=-1");
            else if (mask & (1 << 12)) emit(o, ",r12=1");
            else emit(o, ",r12=0");
        } else {
            emit(o, w ? "%s++," : "%s,", regname[rp]);
            reglist16(o, mask, 0);
        }
        return 3;
    }
    case OPND_REGLIST_CP8: {
        uint32_t mask = f[0];
        int i = 0, comma = 0, off = f[1] ? 8 : 0;
        while (i < 8) {
            if (mask & 1) {
                int first = i;
                while (i < 8) {
                    i++;
                    mask >>= 1;
                    if (!(mask & 1))
                        break;
                }
                range(o, off + first, off + i - 1, comma, "cr");
                comma = 1;
            } else {
                i++;
                mask >>= 1;
            }
        }
        return 2;
    }
    case OPND_REGLIST_CPD8: {
        uint32_t mask = f[0];
        int i = 0, comma = 0;
        while (i < 8) {
            if (mask & 1) {
                int first = 2 * i;
                while (i < 8) {
                    i++;
                    mask >>= 1;
                    if (!(mask & 1))
                        break;
                }
                range(o, first, 2 * (i - 1) + 1, comma, "cr");
                comma = 1;
            } else {
                i++;
                mask >>= 1;
            }
        }
        return 1;
    }
    case OPND_RETVAL:
        if (f[0] < 13) emit(o, "%s", regname[f[0]]);
        else if (f[0] == 13) emit(o, "0");
        else if (f[0] == 14) emit(o, "-1");
        else emit(o, "1");
        return 1;
    case OPND_MCALL:
        if (f[0] == 15) {
            uint32_t addr = (pc & (~0u << 2)) + (uint32_t)sval(in, fi + 1, 2);
            emit(o, "%x", addr);
        } else {
            emit(o, "%s[%d]", regname[f[0]], sval(in, fi + 1, 2));
        }
        return 2;
    case OPND_JOSPINC: {
        int32_t v = (int32_t)f[0];
        v = v >= 4 ? v - 8 : v + 1;
        emit(o, "%d", v);
        return 1;
    }
    case OPND_COH: emit(o, "COH"); return 0;
    default: emit(o, "?"); return 1;
    }
}

int disasm(const struct insn *in, uint32_t pc, char *buf, size_t len)
{
    struct out o = { buf, len, 0 };
    if (in->opc >= OPC__COUNT) {
        emit(&o, "*unknown*");
        return o.n;
    }
    const struct avr32_opc_desc *d = &avr32_opcodes[in->opc];
    emit(&o, "%s", d->mnemonic);
    int fi = 0;
    for (int i = 0; i < d->nops; i++) {
        emit(&o, i ? "," : "\t");
        fi += print_operand(&o, in, pc, d->ops[i], fi);
    }
    return o.n;
}
