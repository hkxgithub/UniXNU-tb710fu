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

int main(void)
{
    check_vsync();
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
    return 0;
}
