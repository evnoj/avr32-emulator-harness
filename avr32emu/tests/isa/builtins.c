/* AVR32-specific builtins and inline asm: saturation, DSP multiplies, system
 * registers, interrupt masks. Expected values follow the architecture manual. */
#include <stdint.h>
#include "testport.h"

#define CHECK(idx, expr, want) do { uint32_t r_ = (uint32_t)(expr), e_ = (uint32_t)(want); \
    if (r_ != e_) tp_fail(#expr, idx, r_, e_); } while (0)

static volatile int32_t v[] = { 0, 1, -1, 0x7fff, 0x8000, -0x8000, 0x12345678, (int32_t)0x87654321, 0x7fffffff, (int32_t)0x80000000, 1000, -1000 };

static uint32_t asm_satu(int32_t x, int sa, int bp);

int main(void)
{
    /* sats/satu via inline asm: sats Rd >> sa, bp */
    static const int32_t sats_in[] = { 0x12345678, -0x12345678, 0x7fff, -0x8000, 0x8000, -0x8001, 100, -100 };
    static const uint32_t sats_8_16[] = { 0x7fff, 0xffff8000, 0x7f, 0xffffff80, 0x80, 0xffffff7f, 0, 0xffffffff };
    for (int i = 0; i < 8; i++) {
        int32_t x = sats_in[i];
        uint32_t r;
        __asm__("sats %0 >> 8, 16" : "=r"(r) : "0"(x));
        CHECK((uint32_t)i, r, sats_8_16[i]);
    }
    /* satu Rd >> 0, 8: clamp to [0, 255] */
    static const uint32_t satu_exp[] = { 0, 1, 0, 255, 255, 0, 255, 0, 255, 0, 255, 0 };
    for (int i = 0; i < 12; i++) {
        uint32_t r;
        int32_t x = v[i];
        __asm__("satu %0 >> 0, 8" : "=r"(r) : "0"(x));
        CHECK((uint32_t)i, r, satu_exp[i]);
    }
    /* satrnds Rd >> 4, 8: round then clamp to signed 8-bit */
    static const int32_t srnd_in[] = { 0x7f0, 0x7f8, 0x800, -0x800, -0x808, 0x10, 0x18, -0x18, 0x7fffffff, (int32_t)0x80000000 };
    static const uint32_t srnd_exp[] = { 0x7f, 0x7f, 0x7f, 0xffffff80, 0xffffff80, 1, 2, 0xffffffff, 0x7f, 0xffffff80 };
    for (int i = 0; i < 10; i++) {
        uint32_t r;
        int32_t x = srnd_in[i];
        __asm__("satrnds %0 >> 4, 8" : "=r"(r) : "0"(x));
        CHECK((uint32_t)i, r, srnd_exp[i]);
    }
    /* mulhh.w: signed 16x16 halves */
    {
        uint32_t r;
        int32_t a = (int32_t)0x80017fff, b = (int32_t)0xfffe0003;
        __asm__("mulhh.w %0, %1:b, %2:b" : "=r"(r) : "r"(a), "r"(b));   /* 0x7fff * 3 */
        CHECK(0, r, 0x7fff * 3);
        __asm__("mulhh.w %0, %1:t, %2:t" : "=r"(r) : "r"(a), "r"(b));   /* -32767 * -2 */
        CHECK(1, r, 65534);
        __asm__("mulhh.w %0, %1:t, %2:b" : "=r"(r) : "r"(a), "r"(b));   /* -32767 * 3 */
        CHECK(2, r, (uint32_t)(-32767 * 3));
    }
    /* mulu.d / muls.d / macu.d */
    {
        uint32_t lo, hi;
        __asm__("mulu.d r8, %2, %3\n\tmov %0, r8\n\tmov %1, r9" : "=r"(lo), "=r"(hi) : "r"(0xdeadbeefu), "r"(0x12345678u) : "r8", "r9");
        CHECK(0, lo, (uint32_t)(0xdeadbeefull * 0x12345678ull));
        CHECK(1, hi, (uint32_t)((0xdeadbeefull * 0x12345678ull) >> 32));
        __asm__("muls.d r8, %2, %3\n\tmov %0, r8\n\tmov %1, r9" : "=r"(lo), "=r"(hi) : "r"(-7), "r"(0x12345678) : "r8", "r9");
        CHECK(2, lo, (uint32_t)((int64_t)-7 * 0x12345678));
        CHECK(3, hi, (uint32_t)(((int64_t)-7 * 0x12345678) >> 32));
        __asm__("mov r8, 5\n\tmov r9, 1\n\tmacu.d r8, %2, %3\n\tmov %0, r8\n\tmov %1, r9" : "=r"(lo), "=r"(hi) : "r"(0xffffffffu), "r"(2u) : "r8", "r9");
        CHECK(4, lo, (uint32_t)((1ull << 32 | 5) + 0xffffffffull * 2));
        CHECK(5, hi, (uint32_t)(((1ull << 32 | 5) + 0xffffffffull * 2) >> 32));
    }
    /* divs/divu with remainder in Rd+1 */
    {
        uint32_t q, r;
        __asm__("divs r8, %2, %3\n\tmov %0, r8\n\tmov %1, r9" : "=r"(q), "=r"(r) : "r"(-17), "r"(5) : "r8", "r9");
        CHECK(0, q, (uint32_t)-3);
        CHECK(1, r, (uint32_t)-2);
        __asm__("divu r8, %2, %3\n\tmov %0, r8\n\tmov %1, r9" : "=r"(q), "=r"(r) : "r"(0xffffffffu), "r"(16u) : "r8", "r9");
        CHECK(2, q, 0x0fffffffu);
        CHECK(3, r, 15);
    }
    /* flag behaviour: cp.b / cp.h / cp.w and sr{cond} */
    {
        uint32_t r;
        __asm__("cp.b %1, %2\n\tsrlt %0" : "=r"(r) : "r"(0x1ff80), "r"(0x00001)); CHECK(0, r, 1);   /* -128 < 1 */
        __asm__("cp.b %1, %2\n\tsrlo %0" : "=r"(r) : "r"(0x1ff80), "r"(0x00001)); CHECK(1, r, 0);   /* 0x80 >= 1 unsigned */
        __asm__("cp.h %1, %2\n\tsrgt %0" : "=r"(r) : "r"(0x17fff), "r"(0x28000)); CHECK(2, r, 1);   /* 32767 > -32768 */
        __asm__("cp.h %1, %2\n\tsrhi %0" : "=r"(r) : "r"(0x17fff), "r"(0x28000)); CHECK(3, r, 0);   /* unsigned 0x7fff < 0x8000 */
        __asm__("cp.w %1, %2\n\tsreq %0" : "=r"(r) : "r"(5), "r"(5)); CHECK(4, r, 1);
        __asm__("cp.w %1, %2\n\tsrvs %0" : "=r"(r) : "r"(0x80000000), "r"(1)); CHECK(5, r, 1);       /* INT_MIN - 1 overflows */
        __asm__("cp.w %1, %2\n\tsrcs %0" : "=r"(r) : "r"(0), "r"(1)); CHECK(6, r, 1);                /* borrow */
        __asm__("cp.w %1, %2\n\tsrcc %0" : "=r"(r) : "r"(1), "r"(1)); CHECK(7, r, 1);
        __asm__("cp.w %1, %2\n\tsrmi %0" : "=r"(r) : "r"(0), "r"(1)); CHECK(8, r, 1);
        __asm__("cp.w %1, %2\n\tsrls %0" : "=r"(r) : "r"(3), "r"(3)); CHECK(9, r, 1);
        __asm__("cp.w %1, %2\n\tsrle %0" : "=r"(r) : "r"(-3), "r"(3)); CHECK(10, r, 1);
        __asm__("cp.w %1, %2\n\tsrge %0" : "=r"(r) : "r"(-3), "r"(3)); CHECK(11, r, 0);
    }
    /* shifts: carry out through lsl/lsr then srcs */
    {
        uint32_t r;
        __asm__("lsl %1, %1, 1\n\tsrcs %0" : "=r"(r), "+r"(*(uint32_t[]){ 0x80000000u })); CHECK(0, r, 1);
        __asm__("lsl %1, %1, 1\n\tsrcs %0" : "=r"(r), "+r"(*(uint32_t[]){ 0x40000000u })); CHECK(1, r, 0);
        __asm__("lsr %1, %1, 3\n\tsrcs %0" : "=r"(r), "+r"(*(uint32_t[]){ 0x4u })); CHECK(2, r, 1);
        __asm__("asr %1, %1, 1\n\tsrcs %0" : "=r"(r), "+r"(*(uint32_t[]){ 0x3u })); CHECK(3, r, 1);
        uint32_t x = 0x80000000u;
        __asm__("asr %0, %0, 4" : "+r"(x)); CHECK(4, x, 0xf8000000u);
        x = 0x12345678u;
        __asm__("rol %0" : "+r"(x)); /* C undefined here; test only the data bits below */
        CHECK(5, x & ~1u, 0x2468acf0u & ~1u);
    }
    /* manual-confirmed details: shift by 0 clears C; ret sets flags as cp r12,0;
     * pushm puts R0 at the highest address; sub sp,imm updates flags */
    {
        uint32_t r, s0, s1, s2, s3;
        __asm__("ssrf 0\n\tlsl %1, %1, 0\n\tsrcs %0" : "=r"(r), "+r"(*(uint32_t[]){ 1u })); CHECK(0, r, 0);
        __asm__("ssrf 0\n\tmov r9, 0\n\tlsr %1, %1, r9\n\tsrcs %0" : "=r"(r), "+r"(*(uint32_t[]){ 1u }) : : "r9"); CHECK(1, r, 0);
        __asm__("mov r0, 10\n\tmov r1, 11\n\tmov r2, 12\n\tmov r3, 13\n\tpushm r0-r3\n\tlddsp %0, sp[0]\n\tlddsp %1, sp[4]\n\tlddsp %2, sp[8]\n\tlddsp %3, sp[12]\n\tpopm r0-r3"
                 : "=r"(s0), "=r"(s1), "=r"(s2), "=r"(s3) : : "r0", "r1", "r2", "r3");
        CHECK(2, s0, 13); CHECK(3, s1, 12); CHECK(4, s2, 11); CHECK(5, s3, 10);
        __asm__("ssrf 0\n\tssrf 3\n\tsub sp, 4\n\tsrcs %0\n\tsub sp, -4" : "=r"(r)); CHECK(6, r, 0);   /* no borrow: C cleared */
        __asm__("ssrf 0\n\tssrf 3\n\trcall 1f\n\trjmp 2f\n\t1: retal 0\n\t2: srcs %0" : "=r"(r) : : "r12", "lr"); CHECK(7, r, 0);
        __asm__("csrf 1\n\trcall 1f\n\trjmp 2f\n\t1: retal 0\n\t2: sreq %0" : "=r"(r) : : "r12", "lr"); CHECK(8, r, 1);
        __asm__("mov %0, -1\n\tcom %0\n\tsreq %0" : "=&r"(r)); CHECK(9, r, 1);
        __asm__("bfextu %0, %1, 0, 32\n\tsrcs %0" : "=&r"(r) : "r"(0x80000000u)); CHECK(10, r, 1);   /* C = RES[31] */
        __asm__("mov %0, %1\n\tcasts.b %0\n\tsrcs %0" : "=&r"(r) : "r"(0x80u)); CHECK(11, r, 1);
    }
    /* bld / bst / sbr / cbr / brev / swap.b / swap.bh / swap.h / clz / tnbz */
    {
        uint32_t r, x;
        __asm__("bld %1, 5\n\tsreq %0" : "=r"(r) : "r"(0x20u)); CHECK(0, r, 1);       /* Z = bit */
        __asm__("bld %1, 5\n\tsreq %0" : "=r"(r) : "r"(0x10u)); CHECK(1, r, 0);
        x = 0; __asm__("ssrf 0\n\tbst %0, 7" : "+r"(x)); CHECK(2, x, 0x80);
        x = 0xff; __asm__("csrf 0\n\tbst %0, 7" : "+r"(x)); CHECK(3, x, 0x7f);
        x = 1; __asm__("sbr %0, 31" : "+r"(x)); CHECK(4, x, 0x80000001u);
        x = 0x80000001u; __asm__("cbr %0, 0" : "+r"(x)); CHECK(5, x, 0x80000000u);
        x = 0x80000001u; __asm__("brev %0" : "+r"(x)); CHECK(6, x, 0x80000001u);
        x = 0x00000006u; __asm__("brev %0" : "+r"(x)); CHECK(7, x, 0x60000000u);
        x = 0x11223344u; __asm__("swap.b %0" : "+r"(x)); CHECK(8, x, 0x44332211u);
        x = 0x11223344u; __asm__("swap.bh %0" : "+r"(x)); CHECK(9, x, 0x22114433u);
        x = 0x11223344u; __asm__("swap.h %0" : "+r"(x)); CHECK(10, x, 0x33441122u);
        __asm__("clz %0, %1" : "=r"(r) : "r"(0x00010000u)); CHECK(11, r, 15);
        __asm__("clz %0, %1" : "=r"(r) : "r"(0u)); CHECK(12, r, 32);
        __asm__("tnbz %1\n\tsreq %0" : "=r"(r) : "r"(0x11223344u)); CHECK(13, r, 0);
        __asm__("tnbz %1\n\tsreq %0" : "=r"(r) : "r"(0x11003344u)); CHECK(14, r, 1);
        __asm__("mov %0, %1\n\tcasts.b %0" : "=&r"(r) : "r"(0x1234ff80u)); CHECK(15, r, 0xffffff80u);
        __asm__("mov %0, %1\n\tcastu.h %0" : "=&r"(r) : "r"(0x1234ff80u)); CHECK(16, r, 0xff80u);
        __asm__("bfextu %0, %1, 4, 8" : "=r"(r) : "r"(0x12345678u)); CHECK(17, r, 0x67);
        __asm__("bfexts %0, %1, 4, 8" : "=r"(r) : "r"(0x12345a78u)); CHECK(18, r, 0xffffffa7u);
        x = 0x12345678u; __asm__("bfins %0, %1, 8, 8" : "+r"(x) : "r"(0xabcdu)); CHECK(19, x, 0x1234cd78u);
        x = 0x12345678u; __asm__("bfextu %0, %0, 0, 32" : "+r"(x)); CHECK(20, x, 0x12345678u);
    }
    /* satsub.w / satadd (through builtins where available) */
    {
        uint32_t r;
        __asm__("satsub.w %0, %1, %2" : "=r"(r) : "r"(0x80000000), "r"(1)); CHECK(0, r, 0x80000000u);
        __asm__("satsub.w %0, %1, %2" : "=r"(r) : "r"(0x7fffffff), "r"(-1)); CHECK(1, r, 0x7fffffffu);
        __asm__("satsub.w %0, %1, %2" : "=r"(r) : "r"(10), "r"(3)); CHECK(2, r, 7);
        __asm__("satadd.w %0, %1, %2" : "=r"(r) : "r"(0x7fffffff), "r"(1)); CHECK(3, r, 0x7fffffffu);
        __asm__("satadd.w %0, %1, %2" : "=r"(r) : "r"(0x80000000), "r"(-1)); CHECK(4, r, 0x80000000u);
        /* Q flag set by saturation and readable via mfsr */
        uint32_t sr;
        __asm__("csrf 4\n\tsatadd.w %0, %1, %2\n\tmfsr %0, 0" : "=&r"(sr) : "r"(0x7fffffff), "r"(1));
        CHECK(5, sr & 0x10, 0x10);
        __asm__("csrf 4\n\tsatadd.w %0, %1, %2\n\tmfsr %0, 0" : "=&r"(sr) : "r"(1), "r"(1));
        CHECK(6, sr & 0x10, 0);
    }
    /* conditional ALU forms don't touch flags; subf does */
    {
        uint32_t r, x = 5;
        __asm__("cp.w %1, %1\n\tsubeq %1, 1\n\tsreq %0" : "=r"(r), "+r"(x)); CHECK(0, r, 1); CHECK(1, x, 4);
        x = 5;
        __asm__("cp.w %1, %1\n\tsubfeq %1, 1\n\tsreq %0" : "=r"(r), "+r"(x)); CHECK(2, r, 0); CHECK(3, x, 4);
        x = 5;
        __asm__("cp.w %1, %1\n\tsubne %1, 1\n\tsreq %0" : "=r"(r), "+r"(x)); CHECK(4, r, 1); CHECK(5, x, 5);
        x = 5;
        __asm__("cp.w %1, %1\n\tmovne %1, 9\n\tmoveq %1, 7" : "=r"(r), "+r"(x)); CHECK(6, x, 7);
        x = 5;
        __asm__("cp.w %1, %1\n\taddeq %1, %1, %1\n\tsreq %0" : "=r"(r), "+r"(x)); CHECK(7, r, 1); CHECK(8, x, 10);
    }
    /* multi-precision: adc/sbc/acr/scr chains */
    {
        uint32_t lo, hi;
        __asm__("add %0, %2, %3\n\tacr %1" : "=&r"(lo), "+r"(*(uint32_t[]){ 0x10 }) : "r"(0xffffffffu), "r"(1u));
        CHECK(0, lo, 0);
        uint32_t h = 0x10;
        __asm__("add %0, %2, %3\n\tacr %1" : "=&r"(lo), "+r"(h) : "r"(0xffffffffu), "r"(1u)); CHECK(1, h, 0x11);
        h = 0x10;
        __asm__("sub %0, %2, %3\n\tscr %1" : "=&r"(lo), "+r"(h) : "r"(0u), "r"(1u)); CHECK(2, lo, 0xffffffffu); CHECK(3, h, 0xf);
        h = 0x10;
        __asm__("add %0, %2, %3\n\tadc %1, %1, %4" : "=&r"(lo), "+r"(h) : "r"(0x80000000u), "r"(0x80000000u), "r"(5u)); CHECK(4, h, 0x16);
        h = 0x10;
        __asm__("sub %0, %2, %3\n\tsbc %1, %1, %4" : "=&r"(lo), "+r"(h) : "r"(1u), "r"(2u), "r"(5u)); CHECK(5, h, 0xa);
        (void)hi;
    }
    /* mfsr/mtsr round trip on a scratch sysreg (COMPARE), and COUNT advancing */
    {
        uint32_t r, c1, c2;
        __asm__ volatile("mtsr 0x10c, %1\n\tmfsr %0, 0x10c" : "=r"(r) : "r"(0x1234u)); CHECK(0, r, 0x1234u);
        __asm__ volatile("mtsr 0x10c, %0" : : "r"(0u));
        __asm__ volatile("mfsr %0, 0x108\n\tnop\n\tnop\n\tnop\n\tmfsr %1, 0x108" : "=r"(c1), "=r"(c2));
        CHECK(1, c2 > c1, 1);
    }
    tp_puts(tp_failures ? "builtins: FAILED\n" : "builtins: ok\n");
    return tp_failures ? 1 : 0;
}
