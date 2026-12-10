/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "GopDisplayLayout.h"
#include "GopDisplayTiming.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void check_vsync(void)
{
    const uint64_t p = 160000, margin = p / 32;
    uint64_t deadline = p;
    /* Startup without IRQ, then acquire the hardware phase. */
    assert(tb710fu_vsync_tick(p + 17, 0, p, 0, &deadline) == p + 17);
    assert(deadline == 2 * p);
    assert(tb710fu_vsync_tick(2 * p, 2 * p - 100, p, p + 17, &deadline) == 2 * p - 100);
    assert(deadline == 3 * p - 100 + margin);
    /* The timer raced the IRQ. Do not send the preceding edge twice. */
    const uint64_t last = 2 * p - 100;
    assert(!tb710fu_vsync_tick(last + p, last, p, last, &deadline));
    assert(deadline == last + p + margin);
    assert(tb710fu_vsync_tick(deadline, last, p, last, &deadline) == last + p + margin);
    /* A delayed IRQ from the software fallback frame is already covered. */
    assert(!tb710fu_vsync_tick(last + 2 * p, last + p + margin + 50, p,
                               last + p + margin, &deadline));
    assert(deadline == last + 2 * p + 2 * margin + 50);
    /* Recovery after a long pause must not replay missed callbacks. */
    assert(tb710fu_vsync_tick(20 * p, last, p, last, &deadline) == 20 * p);
    assert(deadline == 21 * p);
    uint64_t prev = 20 * p;
    for (unsigned i = 21; i < 1221; ++i) {
        const uint64_t edge = i * p - 500 + (i % 7) * 40;
        const uint64_t now = deadline + (i % 5) * 100;
        const uint64_t stamp = tb710fu_vsync_tick(now, edge, p, prev, &deadline);
        assert(stamp == edge && stamp > prev && stamp <= now);
        assert(deadline == edge + p + margin && deadline > now);
        prev = stamp;
    }
    puts("PASS vblank startup, IRQ race, fallback, pause and 1200 jittered edges");
}

static void check_timing_and_lag(void)
{
    const uint64_t p = 160000;
    Tb710fuPeriodEstimator est;
    tb710fu_period_reset(&est);
    uint64_t prev = 1000000;
    bool calibrated = false;
    for (unsigned i = 1; i <= 65; ++i) {
        const uint64_t now = prev + p + ((i & 1u) ? 40 : -40);
        if (tb710fu_period_observe(&est, now, prev, p))
            calibrated = true;
        prev = now;
    }
    assert(calibrated && est.measured >= p - 2 && est.measured <= p + 2);

    assert(tb710fu_continuous_time(500, 1000, 1250) == 750);
    assert(tb710fu_lag_bin(0, 1000, p) == 7u);
    assert(tb710fu_lag_bin(1000, 1000, p) == 2u);
    assert(tb710fu_lag_bin(1000, 1000 + p, p) == 3u);
    assert(tb710fu_lag_bin(1000 + p, 1000, p) == 1u);
    assert(tb710fu_lag_bin(1000, 1000 + 8 * p, p) == 6u);
    assert(tb710fu_lag_bin(1000 + 8 * p, 1000, p) == 0u);

    /* Explicit future target (> 1.5*P past next_frame_end) stays deferred. */
    const uint64_t anchor = 1000000;
    const uint64_t now_abs = anchor + p / 4;
    const uint64_t now_cont = now_abs + 50000;
    const uint64_t next_end = anchor + p;
    assert(!tb710fu_timed_present_due(next_end + p + p / 4 + 50000, now_abs, now_cont,
                                      anchor, p, 100 * p, now_abs, true));
    /* Darwin 26/27 2-frame latch-up (next_frame_end + 0.875*P) escapes immediately. */
    assert(tb710fu_timed_present_due(next_end + (p * 7u) / 8u + 50000, now_abs, now_cont,
                                     anchor, p, 100 * p, now_abs, true));
    puts("PASS period estimator, lag bins and 2-frame latch-up escape");
}

int main(void)
{
    check_vsync();
    check_timing_and_lag();
    uint64_t offset = UINT64_MAX;
    uint64_t remaining = 0;
    uint32_t iova = 0;

    assert(tb710fu_gop_plane_span(0, 12800, 2000, 25600000, &offset, &remaining));
    assert(offset == 0 && remaining == 25600000);
    assert(tb710fu_gop_plane_span(4096, 12800, 2000, 25604096, &offset, &remaining));
    assert(offset == 4096 && remaining == 25600000);
    assert(!tb710fu_gop_plane_span(4097, 12800, 2000, 25604096, &offset, &remaining));
    assert(!tb710fu_gop_plane_span(0, UINT64_MAX, 2, UINT64_MAX, &offset, &remaining));
    assert(!tb710fu_gop_plane_span(UINT64_MAX - 7, 8, 1, UINT64_MAX, &offset, &remaining));
    assert(!tb710fu_gop_plane_span(0, 12800, 0, 25600000, &offset, &remaining));

    assert(tb710fu_gop_plane_iova(0x80000000u, 4096, 8192, &iova));
    assert(iova == 0x80001000u);
    assert(!tb710fu_gop_plane_iova(0, 0, 8192, &iova));
    assert(!tb710fu_gop_plane_iova(0xFFFFFFF0u, 32, 8192, &iova));
    assert(!tb710fu_gop_plane_iova(0x80000000u, 8192, 8192, &iova));
    assert(!tb710fu_gop_plane_iova(0x100000000u, 0, 8192, &iova));

    puts("PASS plane bounds and IOVA cases=11");
    assert(tb710fu_gop_direct_layout(12800, 25600000));
    assert(tb710fu_gop_direct_layout(UINT16_MAX, 8192ull * 4096u));
    assert(!tb710fu_gop_direct_layout(0, 25600000));
    assert(!tb710fu_gop_direct_layout(65536, 25600000));
    assert(!tb710fu_gop_direct_layout(12800, 0));
    assert(!tb710fu_gop_direct_layout(12800, 8192ull * 4096u + 1u));
    puts("PASS direct scanout bounds cases=6");
    return 0;
}
