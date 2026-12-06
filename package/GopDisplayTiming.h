/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TB710FU_GOP_DISPLAY_TIMING_H
#define TB710FU_GOP_DISPLAY_TIMING_H

#include <stdint.h>

/* All times are mach absolute ticks. The timer runs just behind the expected
 * IRQ (260 us at 120 Hz). Never advertise this scheduling margin as part of
 * the panel period. A zero stamp asks the caller to rearm without sending. */
static inline uint64_t tb710fu_vsync_tick(uint64_t now, uint64_t edge, uint64_t period,
                                         uint64_t last, uint64_t *deadline)
{
    const uint64_t margin = period / 32;
    if (edge && edge <= now && now - edge < period + margin) {
        *deadline = edge + period + margin;
        if (now - edge >= period || (last && (edge <= last || edge - last <= period / 2)))
            return 0;
        return edge;
    }

    /* No recent interrupt. Preserve the software timer's cadence, skipping
     * missed deadlines instead of dispatching a burst after a long stall. */
    *deadline += period;
    if (*deadline <= now) *deadline = now + period;
    return now;
}

#endif
