// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

enum class IrisClockBank { Gcc, VideoCc };

struct IrisClockIo {
    void *context;
    uint32_t (*read)(void *, IrisClockBank, uint32_t);
    void (*write)(void *, IrisClockBank, uint32_t, uint32_t);
    void (*delay_us)(void *, unsigned);
};

enum class IrisClockStage : unsigned {
    None, InterfaceClock, Ownership, Divider, VideoCcClocks, ControllerDomain,
    BusReset, PllLock, RootClock, ControllerClock, CodecDomain, CodecClock, Ready
};

struct IrisClockReport {
    IrisClockStage stage;
    IrisClockStage restore_failed;
    uint32_t controller_hz;
    uint32_t codec_hz;
};

// Exercises the lowest SM8650 Iris operating point with its rails already
// acknowledged. The caller owns VideoCC for the entire cycle.
bool tb710fu_iris_clock_cycle(const IrisClockIo &io, IrisClockReport &report);
