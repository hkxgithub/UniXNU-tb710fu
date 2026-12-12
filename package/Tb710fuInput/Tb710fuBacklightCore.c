// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tb710fuBacklightCore.c - brightness arithmetic, no I/O, no Apple headers.
#include "Tb710fuBacklightCore.h"

#include <stddef.h>

unsigned tb710fu_backlight_clamp(unsigned level)
{
    return level > TB710FU_SY7758_MAX_LEVEL ? TB710FU_SY7758_MAX_LEVEL
                                            : level;
}

unsigned tb710fu_backlight_level_for_nits(int32_t fixed_16_16, unsigned max_nits)
{
    if (fixed_16_16 <= 0 || max_nits == 0u) {
        return 0u;
    }
    /* Proportional: the LED current, and so roughly the luminance, follows the
     * level. Rounded half up in 64 bits; the 16.16 scale is max_nits << 16. */
    const uint64_t scale = (uint64_t)max_nits << 16;
    const uint64_t scaled =
        ((uint64_t)fixed_16_16 * TB710FU_SY7758_MAX_LEVEL + scale / 2u) / scale;
    if (scaled < 1u) {
        return 1u; /* a positive request never means "off" */
    }
    return tb710fu_backlight_clamp((unsigned)scaled);
}

unsigned tb710fu_backlight_milli_nits_for_level(unsigned level, unsigned max_nits)
{
    const unsigned clamped = tb710fu_backlight_clamp(level);

    /* 64-bit product: 4080 * 500000 overflows 32 bits. */
    return (unsigned)(((uint64_t)clamped * (uint64_t)max_nits * 1000u) /
                      TB710FU_SY7758_MAX_LEVEL);
}

void tb710fu_backlight_split12(unsigned level, uint8_t *low, uint8_t *high)
{
    const unsigned clamped = tb710fu_backlight_clamp(level);

    if (low != NULL) {
        *low = (uint8_t)(clamped & 0xffu);
    }
    if (high != NULL) {
        *high = (uint8_t)((clamped >> 8) & 0x0fu);
    }
}

unsigned tb710fu_backlight_join12(uint8_t low, uint8_t high)
{
    return (unsigned)(((unsigned)(high & 0x0fu) << 8) | (unsigned)low);
}

int tb710fu_backlight_mode_12bit(uint8_t dev_ctl)
{
    return (dev_ctl & TB710FU_SY7758_BRT_MODE_MASK) ==
        TB710FU_SY7758_BRT_MODE_12BIT;
}

unsigned tb710fu_backlight_fade_level(unsigned from, unsigned to,
                                      uint64_t elapsed_ns, uint64_t period_ns)
{
    /* A fade longer than about 2.4 hours is not a fade. The bound also keeps
     * (end - start) * elapsed inside 63 bits, which is why the product below
     * needs no 128-bit arithmetic. */
    if (period_ns == 0u || elapsed_ns >= period_ns || period_ns > (1ull << 43)) {
        return tb710fu_backlight_clamp(to);
    }
    const int64_t start = (int64_t)(int32_t)tb710fu_backlight_clamp(from);
    const int64_t end = (int64_t)(int32_t)tb710fu_backlight_clamp(to);
    const int64_t step =
        (end - start) * (int64_t)elapsed_ns / (int64_t)period_ns;
    int64_t next = start + step;

    /* The integer division truncates towards zero, so a step that is not the
     * whole distance lands short of `to` - never past it. Clamp anyway: the
     * caller may hand in an elapsed time that has already run backwards. */
    if (start <= end) {
        if (next > end) {
            next = end;
        }
    } else {
        if (next < end) {
            next = end;
        }
    }
    if (next < 0) {
        next = 0;
    }
    if (next > (int64_t)TB710FU_SY7758_MAX_LEVEL) {
        next = (int64_t)TB710FU_SY7758_MAX_LEVEL;
    }
    return (unsigned)next;
}

unsigned tb710fu_backlight_level_for_swap_nits(uint64_t bits)
{
    const unsigned exponent = (unsigned)((bits >> 52) & 0x7ffu);
    if ((bits >> 63) || bits == 0u || exponent == 0x7ffu) return 0u;
    if (exponent < 1007u) return 1u;
    if (exponent >= 1032u) return TB710FU_SY7758_MAX_LEVEL;
    const uint64_t significand = ((UINT64_C(1) << 52) - 1u) & bits;
    const unsigned shift = 1059u - exponent;
    const int32_t fixed = (int32_t)((significand | (UINT64_C(1) << 52)) >> shift);
    return tb710fu_backlight_level_for_nits(fixed, TB710FU_BACKLIGHT_MAX_NITS);
}

unsigned tb710fu_backlight_level_for_percent(unsigned percent)
{
    if (percent < 1u) percent = 1u;
    if (percent > 100u) percent = 100u;
    return (percent * TB710FU_SY7758_MAX_LEVEL + 50u) / 100u;
}

unsigned tb710fu_backlight_percent_for_level(unsigned level)
{
    const unsigned percent = (tb710fu_backlight_clamp(level) * 100u +
                              TB710FU_SY7758_MAX_LEVEL / 2u) / TB710FU_SY7758_MAX_LEVEL;
    return percent > 0u ? percent : 1u;
}

unsigned tb710fu_backlight_level_for_mlux(uint32_t milli_lux)
{
    /* Integer log2 Q8 approximation of milli-lux (50 mLux .. 40,000,000 mLux)
     * interpolated over TB710FU's verified logarithmic curve (5%..100% of 4080). */
    static const struct {
        uint16_t x_q8;   /* floor(log2(mLux) * 256) */
        uint16_t level;  /* SY7758 12-bit target (1..4080) */
    } curve[] = {
        { 1445u,  204u }, /*     0.05 lux ->   5% */
        { 2551u,  286u }, /*     1.0  lux ->   7% */
        { 2977u,  408u }, /*     3.16 lux ->  10% */
        { 3402u,  612u }, /*    10.0  lux ->  15% */
        { 3827u,  898u }, /*    31.6  lux ->  22% */
        { 4252u, 1346u }, /*   100.0  lux ->  33% */
        { 4677u, 1918u }, /*   316.2  lux ->  47% */
        { 5103u, 2652u }, /*  1000.0  lux ->  65% */
        { 5528u, 3264u }, /*  3162.3  lux ->  80% */
        { 5953u, 3794u }, /* 10000.0  lux ->  93% */
        { 6464u, 4080u }, /* 40000.0  lux -> 100% */
    };
    const unsigned count = (unsigned)(sizeof(curve) / sizeof(curve[0]));
    if (milli_lux <= 50u) return curve[0].level;
    if (milli_lux >= 40000000u) return curve[count - 1u].level;

    unsigned msb = 31u - (unsigned)__builtin_clz(milli_lux);
    unsigned frac = (msb >= 8u) ? ((milli_lux >> (msb - 8u)) & 0xffu)
                                : ((milli_lux << (8u - msb)) & 0xffu);
    const unsigned x = (msb << 8) | frac;
    if (x <= curve[0].x_q8) return curve[0].level;
    for (unsigned i = 1u; i < count; ++i) {
        if (x <= curve[i].x_q8) {
            const unsigned x0 = curve[i - 1u].x_q8, x1 = curve[i].x_q8;
            const unsigned y0 = curve[i - 1u].level, y1 = curve[i].level;
            return y0 + ((y1 - y0) * (x - x0) + (x1 - x0) / 2u) / (x1 - x0);
        }
    }
    return curve[count - 1u].level;
}

enum tb710fu_backlight_pair_result tb710fu_backlight_apply_pair(
    const struct tb710fu_backlight_pair_io *io, unsigned level)
{
    unsigned before[2];
    for (unsigned i = 0; i < 2u; ++i) {
        if (!io->read(io->context, i, &before[i]) || before[i] > TB710FU_SY7758_MAX_LEVEL)
            return TB710FU_BACKLIGHT_FAILED;
    }

    for (unsigned i = 0; i < 2u; ++i) {
        unsigned actual;
        if (io->write(io->context, i, level) &&
            io->read(io->context, i, &actual) && actual == level)
            continue;

        bool restored = true;
        for (unsigned j = i + 1u; j > 0u; --j) {
            const unsigned endpoint = j - 1u;
            (void)io->write(io->context, endpoint, before[endpoint]);
            if (!io->read(io->context, endpoint, &actual) || actual != before[endpoint])
                restored = false;
        }
        return restored ? TB710FU_BACKLIGHT_FAILED : TB710FU_BACKLIGHT_ROLLBACK_FAILED;
    }
    return TB710FU_BACKLIGHT_APPLIED;
}
