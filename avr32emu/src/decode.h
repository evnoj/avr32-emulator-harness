#pragma once
#include <stdint.h>
#include <stddef.h>
#include "opc_table.h"

/* A decoded instruction. `f` holds the raw field values in the order the
 * opcode's field list gives them; the semantics code and the disassembler
 * both index it that way. */
struct insn {
    uint16_t opc;
    uint8_t size;      /* 2 or 4 bytes */
    uint32_t word;     /* big-endian fetched word; a 16-bit insn sits in the top half */
    uint32_t f[7];
    int32_t sf[7];     /* the same fields sign-extended by their declared width */
};

void decode_init(void);
/* Returns 0 on success, -1 if no opcode matches (`out->size` is 2 then). */
int decode(uint32_t word, struct insn *out);
/* Sign-extend field `i` of `in` according to its declared width. */
int32_t insn_sfield(const struct insn *in, int i);

/* objdump-compatible text: "mnemonic\toperands". Branch targets print as
 * bare hex addresses. Returns the number of chars written. */
int disasm(const struct insn *in, uint32_t pc, char *buf, size_t len);
