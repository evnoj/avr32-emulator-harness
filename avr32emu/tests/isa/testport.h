#pragma once
#include <stdint.h>

/* Emulator test port: unmapped on real hardware. */
#define TESTPORT ((volatile uint32_t *)0xFFFF5000u)

static inline void tp_putc(char c) { TESTPORT[0] = (uint32_t)c; }
static inline void tp_exit(int code) { TESTPORT[1] = (uint32_t)code; for (;;) {} }

static void tp_puts(const char *s)
{
    while (*s)
        tp_putc(*s++);
}

static void tp_hex(uint32_t v)
{
    static const char d[] = "0123456789abcdef";
    for (int i = 28; i >= 0; i -= 4)
        tp_putc(d[(v >> i) & 15]);
}

static void tp_dec(uint32_t v)
{
    char buf[12];
    int n = 0;
    do {
        buf[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        tp_putc(buf[--n]);
}

static int tp_failures;

static void tp_fail(const char *what, uint32_t idx, uint32_t got, uint32_t want)
{
    tp_failures++;
    tp_puts("FAIL ");
    tp_puts(what);
    tp_puts(" #");
    tp_dec(idx);
    tp_puts(": got ");
    tp_hex(got);
    tp_puts(" want ");
    tp_hex(want);
    tp_putc('\n');
}
