// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuIrisClock.h"

namespace {
using Bank = IrisClockBank;
using Stage = IrisClockStage;

struct Register {
    Bank bank;
    uint32_t offset;
};

// SM8650 VideoCC register facts from Linux videocc-sm8550.c at 361efac9,
// clk-alpha-pll and the same-SoC Caihong VPU 3.3 port at 53670d2.
constexpr Register kGccAhb{Bank::Gcc, 0x32004}, kGccXo{Bank::Gcc, 0x32030};
constexpr Register kAxi{Bank::Gcc, 0x32018};
constexpr Register kAhb{Bank::VideoCc, 0x80f4}, kXo{Bank::VideoCc, 0x8124}, kSleep{Bank::VideoCc, 0x8150};
constexpr Register kControllerGdsc{Bank::VideoCc, 0x804c}, kCodecGdsc{Bank::VideoCc, 0x80a4};
constexpr Register kControllerBranch{Bank::VideoCc, 0x8064}, kCodecBranch{Bank::VideoCc, 0x80b8};
constexpr Register kControllerDiv{Bank::VideoCc, 0x8070}, kCodecDiv{Bank::VideoCc, 0x80c4};
constexpr Register kPllMode{Bank::VideoCc, 0x00}, kPllOpmode{Bank::VideoCc, 0x04};
constexpr Register kPllUser{Bank::VideoCc, 0x18};
constexpr Register kRootCmd{Bank::VideoCc, 0x8000}, kRootCfg{Bank::VideoCc, 0x8004};
constexpr uint32_t kEnable = 1u, kAres = 1u << 2, kClockOff = 1u << 31;
constexpr uint32_t kCollapse = 1u, kGdscHw = 1u << 1, kGdscOverride = 1u << 2;
constexpr uint32_t kGdscDown = 1u << 15, kGdscUp = 1u << 16, kRetainFf = 1u << 11;
constexpr uint32_t kGdscWaitMask = 0x00fff000u, kGdscWait = 0x00226000u;
constexpr uint32_t kPllOutput = 1u, kPllResetN = 1u << 2, kPllLocked = 1u << 31;
constexpr uint32_t kPllFsm = 1u << 25, kPllUserOutputs = 7u;
constexpr uint32_t kRootUpdate = 1u, kRootForceEnable = 1u << 1, kRootOff = 1u << 31;
constexpr uint32_t kRootMask = 0x1fu | (7u << 8) | (3u << 12) | (1u << 20);
constexpr uint32_t kRootPll0Div1 = (1u << 8) | 1u;
constexpr uint32_t kPllHz = 588000000u, kBootOppHz = 196000000u;
constexpr unsigned kGdscTimeoutUs = 2000, kRootTimeoutUs = 500;

uint32_t read(const IrisClockIo &io, Register reg)
{
    return io.read(io.context, reg.bank, reg.offset);
}

bool writeField(const IrisClockIo &io, Register reg, uint32_t mask, uint32_t value)
{
    const uint32_t current = read(io, reg);
    if (current == UINT32_MAX) return false;
    io.write(io.context, reg.bank, reg.offset, (current & ~mask) | (value & mask));
    return true;
}

bool wait(const IrisClockIo &io, Register reg, uint32_t mask, uint32_t want, unsigned timeout)
{
    for (unsigned elapsed = 0; elapsed <= timeout; ++elapsed) {
        const uint32_t current = read(io, reg);
        if (current == UINT32_MAX) return false;
        if ((current & mask) == want) return true;
        if (elapsed < timeout) io.delay_us(io.context, 1);
    }
    return false;
}

bool setRoot(const IrisClockIo &io, uint32_t cfg)
{
    if (!writeField(io, kRootCmd, kRootForceEnable, kRootForceEnable)) return false;
    const bool set = wait(io, kRootCmd, kRootOff, 0, kRootTimeoutUs) &&
                     writeField(io, kRootCfg, kRootMask, cfg) &&
                     writeField(io, kRootCmd, kRootUpdate, kRootUpdate) &&
                     wait(io, kRootCmd, kRootUpdate, 0, kRootTimeoutUs);
    const bool unforced = writeField(io, kRootCmd, kRootForceEnable, 0);
    const uint32_t latched = read(io, kRootCfg);
    return set && unforced && latched != UINT32_MAX && (latched & kRootMask) == (cfg & kRootMask);
}

enum class Restore { Field, Root, Domain, Halt, PllOutput };
struct Entry {
    Register reg;
    uint32_t mask, before;
    Stage stage;
    Restore restore;
};

struct ClockCycle {
    const IrisClockIo &io;
    IrisClockReport &report;
    Entry changes[32];
    unsigned count;

    bool remember(Register reg, uint32_t mask)
    {
        const uint32_t current = read(io, reg);
        if (current == UINT32_MAX || count == sizeof(changes) / sizeof(changes[0])) return false;
        changes[count++] = {reg, mask, current, report.stage, Restore::Field};
        return true;
    }

    bool set(Register reg, uint32_t mask, uint32_t value, Restore kind = Restore::Field)
    {
        const uint32_t current = read(io, reg);
        if (current == UINT32_MAX) return false;
        if (kind != Restore::Root && (current & mask) == (value & mask)) return true;
        if (count == sizeof(changes) / sizeof(changes[0])) return false;
        changes[count++] = {reg, mask, current, report.stage, kind};
        if (kind == Restore::Root) return setRoot(io, value);
        if (!writeField(io, reg, mask, value)) return false;
        const uint32_t written = read(io, reg);
        return written != UINT32_MAX && (written & mask) == (value & mask);
    }

    // A domain/clock that fails to stop keeps its parent clocks powered.
    bool restore()
    {
        while (count) {
            const Entry &entry = changes[--count];
            if (!restore(entry)) {
                report.restore_failed = entry.stage;
                return false;
            }
        }
        return true;
    }

    bool restore(const Entry &e)
    {
        if (e.restore == Restore::Root) return setRoot(io, e.before);
        if (!writeField(io, e.reg, e.mask, e.before)) return false;
        const uint32_t written = read(io, e.reg);
        if (written == UINT32_MAX || (written & e.mask) != (e.before & e.mask)) return false;
        if (e.restore == Restore::Domain) {
            const Register status{e.reg.bank, e.reg.offset + 4u};
            return wait(io, status, kGdscDown, kGdscDown, kGdscTimeoutUs) &&
                   writeField(io, e.reg, kRetainFf, e.before);
        }
        if (e.restore == Restore::Halt) return wait(io, e.reg, kClockOff, kClockOff, 200);
        if (e.restore == Restore::PllOutput) io.delay_us(io.context, 1);
        return true;
    }

    bool available() const
    {
        constexpr Register domains[] = {kControllerGdsc, kCodecGdsc};
        for (Register gdsc : domains) {
            const uint32_t ctl = read(io, gdsc);
            const uint32_t status = read(io, {gdsc.bank, gdsc.offset + 4u});
            if (ctl == UINT32_MAX || status == UINT32_MAX ||
                (ctl & (kCollapse | kGdscHw | kGdscOverride)) != kCollapse ||
                (status & kGdscUp)) return false;
        }
        return !(read(io, kAxi) & (kEnable | kAres)) &&
               !(read(io, kControllerBranch) & (kEnable | kAres)) &&
               !(read(io, kCodecBranch) & (kEnable | kAres)) &&
               !(read(io, kPllMode) & kPllOutput) && read(io, kPllOpmode) == 0 &&
               !(read(io, kPllUser) & kPllFsm) &&
               !(read(io, kRootCmd) & (kRootUpdate | kRootForceEnable));
    }

    bool domainOn(Register domain)
    {
        const Register status{domain.bank, domain.offset + 4u};
        if (!set(domain, kGdscWaitMask, kGdscWait) ||
            !set(domain, kCollapse, 0, Restore::Domain) ||
            !wait(io, status, kGdscUp, kGdscUp, kGdscTimeoutUs)) return false;
        io.delay_us(io.context, 1);
        return writeField(io, domain, kRetainFf, kRetainFf);
    }

    bool pllOn()
    {
        // 588 MHz with the 19.2 MHz XO, using the SM8650 Lucid OLE
        // recommended configuration and the CAL_L/RINGOSC_CAL_L seed.
        constexpr struct { uint32_t offset, value; } config[] = {
            {0x10, 0x4444001e}, {0x14, 0xa000}, {0x1c, 5}, {0x20, 0x20485699},
            {0x24, 0x00182261}, {0x28, 0x82aa299c}, {0x30, 3}, {0x34, 0x9000}, {0x38, 0x34},
        };
        for (const auto &reg : config) {
            if (!set({Bank::VideoCc, reg.offset}, UINT32_MAX, reg.value)) return false;
        }
        return set(kPllMode, kPllResetN, kPllResetN) &&
               set(kPllOpmode, UINT32_MAX, 1) &&
               wait(io, kPllMode, kPllLocked, kPllLocked, 1500) &&
               set(kPllUser, kPllUserOutputs, kPllUserOutputs) &&
               set(kPllMode, kPllOutput, kPllOutput, Restore::PllOutput);
    }

    bool start()
    {
        report.stage = Stage::InterfaceClock;
        if (!set(kGccAhb, kEnable, kEnable) || !set(kGccXo, kEnable, kEnable) ||
            !wait(io, kGccAhb, kClockOff, 0, 200)) return false;
        report.stage = Stage::Ownership;
        if (!available()) return false;

        report.stage = Stage::Divider;
        const uint32_t controller = read(io, kControllerDiv);
        const uint32_t codec = read(io, kCodecDiv);
        if (controller == UINT32_MAX || codec == UINT32_MAX) return false;
        report.controller_hz = kPllHz / ((controller & 15u) + 1u);
        report.codec_hz = kPllHz / ((codec & 15u) + 1u);
        // Linux sets the Iris OPP on vcodec0_core. The controller has its
        // own read-only divider on the same parent.
        if (report.codec_hz != kBootOppHz) return false;

        report.stage = Stage::VideoCcClocks;
        if (!set(kAhb, kEnable, kEnable) || !set(kXo, kEnable, kEnable) ||
            !set(kSleep, kEnable, kEnable)) return false;
        report.stage = Stage::ControllerDomain;
        // Keep AXI enabled until the controller has collapsed on shutdown.
        if (!remember(kAxi, kEnable) || !domainOn(kControllerGdsc)) return false;
        report.stage = Stage::BusReset;
        if (!set(kAxi, kAres, kAres) || !set(kControllerBranch, kAres, kAres)) return false;
        io.delay_us(io.context, 1000);
        if (!writeField(io, kAxi, kAres, 0) || !writeField(io, kControllerBranch, kAres, 0) ||
            !wait(io, kAxi, kAres, 0, 0) || !wait(io, kControllerBranch, kAres, 0, 0)) return false;
        io.delay_us(io.context, 1000);
        if (!writeField(io, kAxi, kEnable, kEnable) ||
            !wait(io, kAxi, kEnable, kEnable, 0)) return false;

        report.stage = Stage::PllLock;
        if (!pllOn()) return false;
        report.stage = Stage::RootClock;
        if (!set(kRootCfg, kRootMask, kRootPll0Div1, Restore::Root)) return false;
        report.stage = Stage::ControllerClock;
        if (!set(kControllerBranch, kEnable, kEnable, Restore::Halt) ||
            !wait(io, kControllerBranch, kClockOff, 0, 200)) return false;

        report.stage = Stage::CodecDomain;
        if (!domainOn(kCodecGdsc)) return false;
        report.stage = Stage::CodecClock;
        if (!set(kCodecBranch, kEnable, kEnable)) return false;
        report.stage = Stage::Ready;
        return true;
    }
};
} // namespace

bool tb710fu_iris_clock_cycle(const IrisClockIo &io, IrisClockReport &report)
{
    report = {};
    if (!io.read || !io.write || !io.delay_us) return false;
    ClockCycle cycle{io, report, {}, 0};
    const bool ready = cycle.start();
    const bool restored = cycle.restore();
    return ready && restored;
}
