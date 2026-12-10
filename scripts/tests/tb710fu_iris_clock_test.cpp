// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuIrisClock.h"

#include <array>
#include <cassert>
#include <cstdio>

using Bank = IrisClockBank;
using Stage = IrisClockStage;
constexpr uint32_t kOff = 1u << 31;
constexpr uint32_t kDown = 1u << 15, kUp = 1u << 16;

enum class Fault { None, Interface, Pll, RootFirst, RootAll, CodecStart, CodecStop };

struct VideoClockModel {
    std::array<uint32_t, 0x33000/4> gcc{};
    std::array<uint32_t, 0x10000/4> cc{};
    Fault fault = Fault::None;
    unsigned delay = 0, rootUpdates = 0, resetPulses = 0;
    bool sawCodecClock = false;

    VideoClockModel()
    {
        // The XO was already enabled for an unrelated consumer.
        gcc[0x32030/4] = 1u | 0x100u;
        gcc[0x32004/4] = kOff | 0x80u;
        gcc[0x32018/4] = kOff;
        cc[0x804c/4] = cc[0x80a4/4] = 1;
        cc[0x8050/4] = cc[0x80a8/4] = kDown;
        cc[0x8064/4] = cc[0x80b8/4] = kOff;
        cc[0x8070/4] = cc[0x80c4/4] = 2;
        cc[0x8000/4] = kOff;
        cc[0x8004/4] = 1;
        cc[0x10/4] = 0x123;
        cc[0x14/4] = 0x456;
    }

    void store(Bank bank, uint32_t offset, uint32_t value)
    {
        if (bank == Bank::Gcc) {
            assert(offset == 0x32004 || offset == 0x32018 || offset == 0x32030);
            if (offset == 0x32018 && (value & 4u)) ++resetPulses;
            if (offset == 0x32004)
                value = (value & 1) && fault != Fault::Interface ? value & ~kOff : value | kOff;
            gcc.at(offset/4) = value;
            return;
        }

        assert(gcc[0x32004/4] & 1);
        uint32_t &reg = cc.at(offset/4);
        const uint32_t previous = reg;
        reg = value;
        if (offset == 0x04) {
            cc[0] &= ~kOff;
            if (value && fault != Fault::Pll) cc[0] |= kOff;
        } else if (offset == 0x8000) {
            reg = value & ~kOff;
            if (!(value & 2)) reg |= kOff;
            if (value & 1) {
                ++rootUpdates;
                if (fault != Fault::RootAll && !(fault == Fault::RootFirst && rootUpdates == 1))
                    reg &= ~1u;
            }
        } else if (offset == 0x804c || offset == 0x80a4) {
            if (!((previous ^ value) & 1)) return;
            if (offset == 0x80a4 && (value & 1) == 0) {
                assert(cc[0x8050/4] == kUp && (cc[0x8064/4] & 1));
                if (fault == Fault::CodecStart) return;
            }
            if (offset == 0x80a4 && (value & 1) && fault == Fault::CodecStop) return;
            if (offset == 0x804c && (value & 1) && resetPulses)
                assert(gcc[0x32018/4] & 1u);
            cc[(offset+4)/4] = (value & 1) ? kDown : kUp;
        } else if (offset == 0x8064 || offset == 0x80b8) {
            reg = (value & 1) ? value & ~kOff : value | kOff;
            if (offset == 0x80b8 && (value & 1)) {
                assert(cc[0x80a8/4] == kUp && cc[0x8050/4] == kUp);
                assert(cc[0x8004/4] == 0x101 && (cc[0] & 1));
                assert(cc[0x10/4] == 0x4444001e && cc[0x14/4] == 0xa000);
                sawCodecClock = true;
            }
        }
    }
};

static uint32_t model_read(void *p, Bank bank, uint32_t offset)
{
    const auto &m = *static_cast<VideoClockModel *>(p);
    if (bank == Bank::Gcc) return m.gcc.at(offset/4);
    assert((m.gcc[0x32004/4] & (kOff | 1u)) == 1u);
    return m.cc.at(offset/4);
}

static void model_write(void *p, Bank bank, uint32_t offset, uint32_t value)
{
    static_cast<VideoClockModel *>(p)->store(bank, offset, value);
}

static void model_delay(void *p, unsigned microseconds)
{
    static_cast<VideoClockModel *>(p)->delay += microseconds;
}

static bool exercise(VideoClockModel &m, IrisClockReport &report)
{
    const IrisClockIo io{&m, model_read, model_write, model_delay};
    return tb710fu_iris_clock_cycle(io, report);
}

static void assert_restored(const VideoClockModel &m, const VideoClockModel &original)
{
    assert(m.gcc == original.gcc && m.cc == original.cc);
}

int main()
{
    const VideoClockModel stock;
    IrisClockReport report{};

    auto m = stock;
    assert(exercise(m, report) && report.stage == Stage::Ready);
    assert(m.sawCodecClock && m.resetPulses == 1 && m.rootUpdates == 2);
    assert(report.controller_hz == 196000000 && report.codec_hz == 196000000);
    assert_restored(m, stock);
    assert(exercise(m, report));
    assert_restored(m, stock);

    m = stock;
    m.fault = Fault::Interface;
    assert(!exercise(m, report) && report.stage == Stage::InterfaceClock && m.delay == 200);
    assert_restored(m, stock);

    m = stock;
    m.cc[0x8070/4] = 1;
    const auto controller = m;
    assert(exercise(m, report) && report.controller_hz == 294000000 && report.codec_hz == 196000000);
    assert_restored(m, controller);

    m = stock;
    m.cc[0x80c4/4] = 1;
    const auto higher = m;
    assert(!exercise(m, report) && report.stage == Stage::Divider && report.codec_hz == 294000000);
    assert_restored(m, higher);

    m = stock;
    m.cc[0x8050/4] = kUp;
    const auto busy = m;
    assert(!exercise(m, report) && report.stage == Stage::Ownership);
    assert_restored(m, busy);

    for (const auto fault : {Fault::Pll, Fault::RootFirst, Fault::CodecStart}) {
        m = stock;
        m.fault = fault;
        assert(!exercise(m, report) && report.restore_failed == Stage::None);
        assert(!m.sawCodecClock && m.delay <= 4100);
        assert(report.stage == (fault == Fault::Pll ? Stage::PllLock :
                               fault == Fault::RootFirst ? Stage::RootClock : Stage::CodecDomain));
        assert_restored(m, stock);
    }

    m = stock;
    m.fault = Fault::RootAll;
    assert(!exercise(m, report) && report.restore_failed == Stage::RootClock);
    assert((m.cc[0] & 1) && (m.gcc[0x32004/4] & 1));

    m = stock;
    m.fault = Fault::CodecStop;
    assert(!exercise(m, report) && report.stage == Stage::Ready);
    assert(report.restore_failed == Stage::CodecDomain && m.cc[0x80a8/4] == kUp);
    assert((m.cc[0x8064/4] & 1) && (m.cc[0] & 1));

    std::puts("PASS Iris VideoCC: transition order, resume, owner and divider gates, timeouts, restoration");
}
