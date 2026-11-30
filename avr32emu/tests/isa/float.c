/* Soft-float through libgcc: exercises mulu.d, acr, bld/bst, clz, sat and the
 * flag chains in __avr32_f64_* and __avr32_f32_*. Expected values are computed
 * by the host compiler at build time from literal constants. */
#include <stdint.h>
#include "testport.h"

#define F32(x) (*(const uint32_t *)&(x))
#define F64(x) (*(const uint64_t *)&(x))

static volatile float fa[] = { 1.5f, -2.25f, 3.0e10f, 1.0e-10f, 0.1f, 123456.789f, -3.5f, 7.0f, 1e38f, 2.5f };
static volatile float fb[] = { 2.0f, 4.0f, -1.5e-3f, 3.0f, 0.2f, 0.001f, 5.0f, -7.0f, 10.0f, 0.5f };
static volatile double da[] = { 1.5, -2.25, 3.0e100, 1.0e-100, 0.1, 123456.789, -3.5, 7.0, 1e308, 2.5 };
static volatile double db[] = { 2.0, 4.0, -1.5e-3, 3.0, 0.2, 0.001, 5.0, -7.0, 10.0, 0.5 };

#define CHECK32(idx, expr, lit) do { float r_ = (expr); float e_ = (lit); \
    if (F32(r_) != F32(e_)) tp_fail(#expr, idx, F32(r_), F32(e_)); } while (0)
#define CHECK64(idx, expr, lit) do { double r_ = (expr); double e_ = (lit); \
    if (F64(r_) != F64(e_)) { tp_fail(#expr ".hi", idx, (uint32_t)(F64(r_) >> 32), (uint32_t)(F64(e_) >> 32)); \
    tp_fail(#expr ".lo", idx, (uint32_t)F64(r_), (uint32_t)F64(e_)); } } while (0)
#define CHECKI(idx, expr, lit) do { uint32_t r_ = (uint32_t)(expr), e_ = (uint32_t)(lit); \
    if (r_ != e_) tp_fail(#expr, idx, r_, e_); } while (0)

#define CASE32(i, A, B) \
    CHECK32(i, fa[i] + fb[i], A + B); CHECK32(i, fa[i] - fb[i], A - B); \
    CHECK32(i, fa[i] * fb[i], A * B); CHECK32(i, fa[i] / fb[i], A / B); \
    CHECKI(i, fa[i] < fb[i], A < B); CHECKI(i, fa[i] >= fb[i], A >= B); CHECKI(i, fa[i] == fb[i], A == B); \
    CHECKI(i, (int32_t)(fa[i] * 1e-30f), (int32_t)(A * 1e-30f)); CHECKI(i, (uint32_t)fb[i], (uint32_t)B); \
    CHECK64(i, (double)fa[i], (double)A); CHECK32(i, (float)(int32_t)(fb[i] * 3), (float)(int32_t)(B * 3))

#define CASE64(i, A, B) \
    CHECK64(i, da[i] + db[i], A + B); CHECK64(i, da[i] - db[i], A - B); \
    CHECK64(i, da[i] * db[i], A * B); CHECK64(i, da[i] / db[i], A / B); \
    CHECKI(i, da[i] < db[i], A < B); CHECKI(i, da[i] >= db[i], A >= B); CHECKI(i, da[i] == db[i], A == B); \
    CHECKI(i, (int32_t)(da[i] * 1e-300), (int32_t)(A * 1e-300)); CHECK32(i, (float)db[i], (float)B); \
    CHECK64(i, (double)(int32_t)(db[i] * 7), (double)(int32_t)(B * 7))

int main(void)
{
    CASE32(0, 1.5f, 2.0f); CASE32(1, -2.25f, 4.0f); CASE32(2, 3.0e10f, -1.5e-3f); CASE32(3, 1.0e-10f, 3.0f);
    CASE32(4, 0.1f, 0.2f); CASE32(5, 123456.789f, 0.001f); CASE32(6, -3.5f, 5.0f); CASE32(7, 7.0f, -7.0f);
    CASE32(8, 1e38f, 10.0f); CASE32(9, 2.5f, 0.5f);
    CASE64(0, 1.5, 2.0); CASE64(1, -2.25, 4.0); CASE64(2, 3.0e100, -1.5e-3); CASE64(3, 1.0e-100, 3.0);
    CASE64(4, 0.1, 0.2); CASE64(5, 123456.789, 0.001); CASE64(6, -3.5, 5.0); CASE64(7, 7.0, -7.0);
    CASE64(8, 1e308, 10.0); CASE64(9, 2.5, 0.5);

    /* integer to float conversions over a range */
    static volatile int32_t ints[] = { 0, 1, -1, 12345, -98765, 0x7fffffff, (int32_t)0x80000000, 1000000 };
    static const float fexp[] = { 0.0f, 1.0f, -1.0f, 12345.0f, -98765.0f, 2147483648.0f, -2147483648.0f, 1000000.0f };
    static const double dexp[] = { 0.0, 1.0, -1.0, 12345.0, -98765.0, 2147483647.0, -2147483648.0, 1000000.0 };
    for (int i = 0; i < 8; i++) {
        CHECK32((uint32_t)i, (float)ints[i], fexp[i]);
        CHECK64((uint32_t)i, (double)ints[i], dexp[i]);
    }
    tp_puts(tp_failures ? "float: FAILED\n" : "float: ok\n");
    return tp_failures ? 1 : 0;
}
