#!/usr/bin/env python3
"""Generate arith_gen.c: integer operations over pseudo-random operands with
expected results computed here (C semantics, 32- and 64-bit wrapping)."""
import random
from pathlib import Path

random.seed(32)
M32 = 0xFFFFFFFF
M64 = 0xFFFFFFFFFFFFFFFF


def s32(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v


def s64(v):
    v &= M64
    return v - (1 << 64) if v & (1 << 63) else v


def cdiv(a, b):  # C truncating division
    q = abs(a) // abs(b)
    return -q if (a < 0) != (b < 0) else q


def cmod(a, b):
    return a - cdiv(a, b) * b


def interesting32():
    pool = [0, 1, 2, 3, 7, 8, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x10000, 0x7fffffff,
            0x80000000, 0xffffffff, 0xfffffffe, 0x80000001, 0x12345678, 0xdeadbeef, 0x55555555, 0xaaaaaaaa]
    r = random.random()
    if r < 0.4:
        return random.choice(pool)
    if r < 0.6:
        return random.getrandbits(8)
    if r < 0.7:
        return (-random.getrandbits(8)) & M32
    return random.getrandbits(32)


def interesting64():
    r = random.random()
    if r < 0.3:
        return interesting32()
    if r < 0.5:
        return (interesting32() << 32) | interesting32()
    if r < 0.6:
        return (-random.getrandbits(12)) & M64
    return random.getrandbits(64)


N = 96
A = [interesting32() for _ in range(N)]
B = [interesting32() for _ in range(N)]
B_nz = [b if b else 1 for b in B]
SH = [random.randrange(0, 32) for _ in range(N)]
A64 = [interesting64() for _ in range(N)]
B64 = [interesting64() for _ in range(N)]
B64_nz = [b if b else 1 for b in B64]
SH64 = [random.randrange(0, 64) for _ in range(N)]

# (name, C expression using a, b, sh (uint32), sa, sb (int32), expected list)
ops32 = [
    ("add", "a + b", [(a + b) & M32 for a, b in zip(A, B)]),
    ("sub", "a - b", [(a - b) & M32 for a, b in zip(A, B)]),
    ("rsub", "b - a", [(b - a) & M32 for a, b in zip(A, B)]),
    ("mul", "a * b", [(a * b) & M32 for a, b in zip(A, B)]),
    ("and", "a & b", [a & b for a, b in zip(A, B)]),
    ("or", "a | b", [a | b for a, b in zip(A, B)]),
    ("xor", "a ^ b", [a ^ b for a, b in zip(A, B)]),
    ("andn", "a & ~b", [a & ~b & M32 for a, b in zip(A, B)]),
    ("not", "~a", [~a & M32 for a in A]),
    ("neg", "(uint32_t)-sa", [(-a) & M32 for a in A]),
    ("shl", "a << sh", [(a << sh) & M32 for a, sh in zip(A, SH)]),
    ("shr", "a >> sh", [a >> sh for a, sh in zip(A, SH)]),
    ("sar", "(uint32_t)(sa >> sh)", [(s32(a) >> sh) & M32 for a, sh in zip(A, SH)]),
    ("rotl", "(a << sh) | (a >> ((32 - sh) & 31))", [((a << sh) | (a >> ((32 - sh) & 31))) & M32 for a, sh in zip(A, SH)]),
    ("divu", "a / bnz", [a // b for a, b in zip(A, B_nz)]),
    ("modu", "a % bnz", [a % b for a, b in zip(A, B_nz)]),
    ("divs", "(uint32_t)(sa / sbnz)", [cdiv(s32(a), s32(b)) & M32 for a, b in zip(A, B_nz)]),
    ("mods", "(uint32_t)(sa % sbnz)", [cmod(s32(a), s32(b)) & M32 for a, b in zip(A, B_nz)]),
    ("eq", "a == b", [int(a == b) for a, b in zip(A, B)]),
    ("ne", "a != b", [int(a != b) for a, b in zip(A, B)]),
    ("ltu", "a < b", [int(a < b) for a, b in zip(A, B)]),
    ("leu", "a <= b", [int(a <= b) for a, b in zip(A, B)]),
    ("gtu", "a > b", [int(a > b) for a, b in zip(A, B)]),
    ("geu", "a >= b", [int(a >= b) for a, b in zip(A, B)]),
    ("lts", "sa < sb", [int(s32(a) < s32(b)) for a, b in zip(A, B)]),
    ("les", "sa <= sb", [int(s32(a) <= s32(b)) for a, b in zip(A, B)]),
    ("gts", "sa > sb", [int(s32(a) > s32(b)) for a, b in zip(A, B)]),
    ("ges", "sa >= sb", [int(s32(a) >= s32(b)) for a, b in zip(A, B)]),
    ("lts0", "sa < 0", [int(s32(a) < 0) for a in A]),
    ("ges0", "sa >= 0", [int(s32(a) >= 0) for a in A]),
    ("eq0", "a == 0", [int(a == 0) for a in A]),
    ("min", "sa < sb ? a : b", [a if s32(a) < s32(b) else b for a, b in zip(A, B)]),
    ("max", "sa > sb ? a : b", [a if s32(a) > s32(b) else b for a, b in zip(A, B)]),
    ("abs", "(uint32_t)(sa < 0 ? -sa : sa)", [abs(s32(a)) & M32 for a in A]),
    ("sext8", "(uint32_t)(int32_t)(int8_t)a", [s32((a & 0xff) - (0x100 if a & 0x80 else 0)) & M32 for a in A]),
    ("sext16", "(uint32_t)(int32_t)(int16_t)a", [((a & 0xffff) - (0x10000 if a & 0x8000 else 0)) & M32 for a in A]),
    ("zext8", "(uint32_t)(uint8_t)a", [a & 0xff for a in A]),
    ("zext16", "(uint32_t)(uint16_t)a", [a & 0xffff for a in A]),
    ("cmp8s", "(int8_t)a < (int8_t)b", [int(s32((a & 0xff) - (0x100 if a & 0x80 else 0)) < s32((b & 0xff) - (0x100 if b & 0x80 else 0))) for a, b in zip(A, B)]),
    ("cmp8u", "(uint8_t)a < (uint8_t)b", [int((a & 0xff) < (b & 0xff)) for a, b in zip(A, B)]),
    ("cmp16s", "(int16_t)a < (int16_t)b", [int(s32((a & 0xffff) - (0x10000 if a & 0x8000 else 0)) < s32((b & 0xffff) - (0x10000 if b & 0x8000 else 0))) for a, b in zip(A, B)]),
    ("cmp16u", "(uint16_t)a <= (uint16_t)b", [int((a & 0xffff) <= (b & 0xffff)) for a, b in zip(A, B)]),
    ("bfext", "(a >> (sh & 15)) & 0xff", [(a >> (sh & 15)) & 0xff for a, sh in zip(A, SH)]),
    ("bfexts", "(uint32_t)(((int32_t)(a << 20)) >> 24)", [((s32(a << 20)) >> 24) & M32 for a in A]),
    ("bfins", "(a & ~0xff00u) | ((b & 0xff) << 8)", [(a & ~0xff00 & M32) | ((b & 0xff) << 8) for a, b in zip(A, B)]),
    ("bit", "(a >> (sh & 31)) & 1", [(a >> (sh & 31)) & 1 for a, sh in zip(A, SH)]),
    ("setbit", "a | (1u << (sh & 31))", [a | (1 << (sh & 31)) for a, sh in zip(A, SH)]),
    ("clrbit", "a & ~(1u << (sh & 31))", [a & ~(1 << (sh & 31)) & M32 for a, sh in zip(A, SH)]),
    ("clz", "a ? (uint32_t)__builtin_clz(a) : 32u", [32 - a.bit_length() for a in A]),
    ("bswap", "__builtin_bswap32(a)", [int.from_bytes(a.to_bytes(4, 'little'), 'big') for a in A]),
    ("mulhs", "(uint32_t)(((int64_t)sa * sb) >> 32)", [((s32(a) * s32(b)) >> 32) & M32 for a, b in zip(A, B)]),
    ("mulhu", "(uint32_t)(((uint64_t)a * b) >> 32)", [(a * b) >> 32 for a, b in zip(A, B)]),
    ("mac", "a * b + sh", [(a * b + sh) & M32 for a, b, sh in zip(A, B, SH)]),
    ("adc_chain", "(uint32_t)(((uint64_t)a + b) >> 32)", [(a + b) >> 32 for a, b in zip(A, B)]),
    ("sbc_chain", "(uint32_t)(((uint64_t)a - b) >> 32)", [((a - b) >> 32) & M32 for a, b in zip(A, B)]),
    ("sel", "a < b ? a + 1 : b - 1", [(a + 1) & M32 if a < b else (b - 1) & M32 for a, b in zip(A, B)]),
    ("sels", "sa < sb ? a ^ b : a + b", [a ^ b if s32(a) < s32(b) else (a + b) & M32 for a, b in zip(A, B)]),
]

ops64 = [
    ("add64", "x + y", [(x + y) & M64 for x, y in zip(A64, B64)]),
    ("sub64", "x - y", [(x - y) & M64 for x, y in zip(A64, B64)]),
    ("mul64", "x * y", [(x * y) & M64 for x, y in zip(A64, B64)]),
    ("shl64", "x << sh64", [(x << sh) & M64 for x, sh in zip(A64, SH64)]),
    ("shr64", "x >> sh64", [x >> sh for x, sh in zip(A64, SH64)]),
    ("sar64", "(uint64_t)(sx >> sh64)", [(s64(x) >> sh) & M64 for x, sh in zip(A64, SH64)]),
    ("divu64", "x / ynz", [x // y for x, y in zip(A64, B64_nz)]),
    ("modu64", "x % ynz", [x % y for x, y in zip(A64, B64_nz)]),
    ("divs64", "(uint64_t)(sx / synz)", [cdiv(s64(x), s64(y)) & M64 for x, y in zip(A64, B64_nz)]),
    ("mods64", "(uint64_t)(sx % synz)", [cmod(s64(x), s64(y)) & M64 for x, y in zip(A64, B64_nz)]),
    ("ltu64", "x < y", [int(x < y) for x, y in zip(A64, B64)]),
    ("lts64", "sx < sy", [int(s64(x) < s64(y)) for x, y in zip(A64, B64)]),
    ("leu64", "x <= y", [int(x <= y) for x, y in zip(A64, B64)]),
    ("ges64", "sx >= sy", [int(s64(x) >= s64(y)) for x, y in zip(A64, B64)]),
    ("eq64", "x == y", [int(x == y) for x, y in zip(A64, B64)]),
    ("neg64", "(uint64_t)-sx", [(-x) & M64 for x in A64]),
    ("mulsu64", "(uint64_t)((int64_t)(int32_t)a * (int32_t)b)", [(s32(a) * s32(b)) & M64 for a, b in zip(A, B)]),
    ("muluu64", "(uint64_t)a * b", [a * b for a, b in zip(A, B)]),
]

out = []
w = out.append
w("/* Generated by gen_arith.py. Do not edit. */")
w("#include <stdint.h>")
w('#include "testport.h"')
w("#define N %d" % N)


def arr32(name, vals):
    w("static const uint32_t %s[N] = { %s };" % (name, ", ".join("0x%08xu" % (v & M32) for v in vals)))


def arr64(name, vals):
    w("static const uint64_t %s[N] = { %s };" % (name, ", ".join("0x%016xull" % (v & M64) for v in vals)))


arr32("A_", A)
arr32("B_", B)
arr32("BNZ_", B_nz)
arr32("SH_", SH)
arr64("X_", A64)
arr64("Y_", B64)
arr64("YNZ_", B64_nz)
arr32("SH64_", SH64)
for name, _, exp in ops32:
    arr32("E_" + name, exp)
for name, _, exp in ops64:
    arr64("E_" + name, exp)

w("volatile uint32_t vA[N], vB[N], vBNZ[N], vSH[N], vSH64[N];")
w("volatile uint64_t vX[N], vY[N], vYNZ[N];")
w("")
w("int main(void)")
w("{")
w("    for (int i = 0; i < N; i++) {")
w("        vA[i] = A_[i]; vB[i] = B_[i]; vBNZ[i] = BNZ_[i]; vSH[i] = SH_[i]; vSH64[i] = SH64_[i];")
w("        vX[i] = X_[i]; vY[i] = Y_[i]; vYNZ[i] = YNZ_[i];")
w("    }")
w("    for (int i = 0; i < N; i++) {")
w("        uint32_t a = vA[i], b = vB[i], bnz = vBNZ[i], sh = vSH[i], sh64 = vSH64[i];")
w("        int32_t sa = (int32_t)a, sb = (int32_t)b, sbnz = (int32_t)bnz;")
w("        uint64_t x = vX[i], y = vY[i], ynz = vYNZ[i];")
w("        int64_t sx = (int64_t)x, sy = (int64_t)y, synz = (int64_t)ynz;")
w("        (void)sb; (void)sy; (void)sh64; (void)sbnz; (void)synz;")
w("        uint32_t r; uint64_t r64;")
for name, expr, _ in ops32:
    w("        r = (uint32_t)(%s); if (r != E_%s[i]) tp_fail(\"%s\", (uint32_t)i, r, E_%s[i]);" % (expr, name, name, name))
for name, expr, _ in ops64:
    w("        r64 = (uint64_t)(%s); if (r64 != E_%s[i]) { tp_fail(\"%s.hi\", (uint32_t)i, (uint32_t)(r64 >> 32), (uint32_t)(E_%s[i] >> 32)); tp_fail(\"%s.lo\", (uint32_t)i, (uint32_t)r64, (uint32_t)E_%s[i]); }"
      % (expr, name, name, name, name, name))
w("    }")
w('    tp_puts(tp_failures ? "arith: FAILED\\n" : "arith: ok\\n");')
w("    return tp_failures ? 1 : 0;")
w("}")

Path(__file__).with_name("arith_gen.c").write_text("\n".join(out) + "\n")
print("wrote arith_gen.c: %d ops32, %d ops64, %d cases each" % (len(ops32), len(ops64), N))
