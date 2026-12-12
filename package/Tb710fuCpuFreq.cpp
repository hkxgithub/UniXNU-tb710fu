// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU / SM8650Q-AB 4-domain CPU EPSS + L3 DVFS driver.
//
// Origin-Commit: breezeczz/UniXNU-caihong@5052611 (package/PadCpuFreq.cpp)
// Hardware addresses verified against TB710FU sm8650.dtsi (qcom,sm8650-cpufreq-epss /
// qcom,sm8650-epss-l3):
//   domain 0 (0x17d91000): hw slots=2 (TB710FU logical cpu0: A520 E-core, MPIDR 0x000)
//   domain 1 (0x17d92000): hw slots=2 (TB710FU logical cpu3,4: A720-low, MPIDR 0x500,0x600)
//   domain 2 (0x17d93000): hw slots=1 (TB710FU logical cpu5: Cortex-X4, MPIDR 0x700)
//   domain 3 (0x17d94000): hw slots=3 (TB710FU logical cpu1,2: A720-high, MPIDR 0x300,0x400)
//   L3 EPSS  (0x17d90000): shared-offset vote 0x90, LUT 0x100
//
// Boot arg `tb710fu-cpufreq=<mode>` (default 4):
//   0  disabled
//   1  read-only: map windows, parse LUTs, log live state
//   3  static max non-turbo level on all 4 domains + L3
//   4  16 ms dynamic governor with GPU frame floor + L3 scaling
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "Tb710fuA750/QcomRpmh.h"

extern "C" {
extern uint64_t tb710fu_cpu_idle_mach(int cpu);
extern bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
extern uint64_t tb710fu_touch_last_mach(void);
extern bool tb710fu_backlight_is_off(void);
extern int tb710fu_a750_temp_deci_c(void);
}

extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void);
extern "C" uint32_t tb710fu_rpmh_irq_update(uintptr_t, uint32_t, uint32_t);

namespace {
constexpr unsigned kDomains = 4;
constexpr unsigned kCpus = 6;
constexpr uint64_t kDomainBase[kDomains] = {0x17d91000, 0x17d92000, 0x17d93000, 0x17d94000};
constexpr unsigned kDomainHwSlots[kDomains] = {2, 2, 1, 3};
constexpr unsigned kCpuDomain[kCpus] = {0, 3, 3, 1, 1, 2};
constexpr uint64_t kL3Base = 0x17d90000;
constexpr uint64_t kWindowSize = 0x1000;
constexpr uint32_t kRegEnable = 0x0;
constexpr uint32_t kRegDomainState = 0x20;
constexpr uint32_t kRegL3Vote = 0x90;
constexpr uint32_t kRegDcvsCtrl = 0xb0;
constexpr uint32_t kRegFreqLut = 0x100;
// Qualcomm EPSS VOLT_LUT, low 12 bits in mV (Linux v6.13 qcom-cpufreq-hw.c).
constexpr uint32_t kRegVoltLut = 0x200;
constexpr uint32_t kRegPerfState = 0x320;
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
constexpr uint32_t kGpllHalfKHz = 300000;

// SM8650 RPMh BCM voting for CPU-side LLCC (SH0) + LPDDR5X (MC0) + ACV perfmode.
// Provenance: breezeczz/UniXNU-caihong package/PadCpuFreq.cpp.
constexpr uint64_t kRscBase = 0x17a20000ULL;
constexpr uint64_t kRscSize = 0x10000ULL;
constexpr uint32_t kRscTcs = 0xd00u;
constexpr unsigned kOwnedTcs = 2u;
constexpr uint64_t kCmdDbBase = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize = 0x20000u;
constexpr unsigned kDdrLevels = 10u;
constexpr uint32_t kCpuDdrKbps[kDdrLevels] = {
    0u, 2136718u, 3000000u, 6074218u, 6671875u,
    8171875u, 10687500u, 12449218u, 14398437u, 16500000u
};

// ---------------------------------------------------------------------------
// Static-desktop power tuning (rationale + rollback: scratch/reports/cpufreq-governor.md).
//
// Measured on a static desktop: an instantaneous sample reads d3 = 2956 MHz/100 %
// while the 10 s mean is d0 708/15 %, d1 2281/67 %, d2 724/4 %, d3 1109/19 %.
// The background load migrates between cores, so a one-window spike keeps
// maxPBusy pinned at 1000 and holds L3 at 2035 MHz plus DDR at level 9/9.
// The constants below separate "a single core was momentarily busy" from
// "the machine is really loaded"; framing (GPU submission in flight) is exempt
// and keeps the original instantaneous escalation, because under-provisioned
// DDR bandwidth during a frame is what historically produced severe stutter.
// ---------------------------------------------------------------------------
// Aggregate utilisation at or above which the window counts as "really loaded"
// without waiting for the sustain counter. This is the mean of the 4 per-domain
// peak busy rates (‰), so the sum must reach 2000: one core pinned at 100 %
// yields only 250 and a single hot domain plus a moderately busy one still stays
// under, while two domains saturating do trip it. The measured static desktop
// averages roughly 260 ‰ by this metric.
constexpr uint32_t kSustainedAvgPm = 500u;
// A single performance domain must stay this hot for kHotSustainTicks windows
// before a one-thread workload is treated as sustained (~6 windows × 8–16 ms
// ≈ 50–100 ms). A migrating background thread never reaches this.
constexpr uint32_t kHotBusyPm = 800u;
constexpr unsigned kHotSustainTicks = 6u;
// Ceiling for DDR when the window is not "really loaded": one background core
// cannot consume the full LPDDR5X tier, and level 5 (8.2 GB/s) keeps ACV
// perfmode off (< 10.69 GB/s) on an idle desktop. Framing bypasses this cap.
constexpr unsigned kTopCeilDdr = kDdrLevels - 5u;
// Deep-idle polling: below this rate for kDeepIdleTicks windows the governor
// may sleep kDeepIdleSleepMs instead of 16 ms. Kept at 24 ms so a touch-induced
// load spike is still seen within roughly one frame.
constexpr uint32_t kDeepIdleBusyPm = 120u;
constexpr unsigned kDeepIdleTicks = 8u;
constexpr unsigned kDeepIdleSleepMs = 24u;

struct BcmInfo {
    uint32_t addr;
    uint32_t unit;
    uint16_t width;
    uint8_t vcd;
    bool valid;
};

struct CpuDdrVoter {
    IOMemoryMap *rscMap;
    uintptr_t rscVa;
    BcmInfo sh0;
    BcmInfo mc0;
    BcmInfo acv;
    uint32_t addrs[3];
    uint32_t words[kDdrLevels][3];
    unsigned count;
    bool ready;
    unsigned curLevel;
    uint32_t votesOk;
    uint32_t votesFail;
};

CpuDdrVoter gDdr = {};
unsigned gDdrEnable = 1;

struct Window {
    IOMemoryMap *map;
    uintptr_t va;
    int voted;
    uint32_t votedKHz;
    uint32_t preKHz;
    uint32_t minKHz;
    uint32_t maxKHz;
    unsigned rawRows;
    unsigned usableRows;
    uint32_t dcvsCtrl;
};

struct Levels {
    unsigned count;
    uint8_t index[kLutEntries];
    uint32_t khz[kLutEntries];
};

Window gDomain[kDomains], gL3;
Levels gLevels[kDomains], gL3Levels;
unsigned gMode = 4;
uint32_t gCapKHz = 0;
uint32_t gFloorKHz = 0;
unsigned gFrameMs = 250;
unsigned gFramePct = 42;
IOLock *gLock = nullptr;
unsigned gStarted = 0;
volatile uint32_t gStage = 0;
uint64_t gGovWindowNs;
uint32_t gGovChanges[kDomains];
uint32_t gGovMeanMHz[kDomains];
uint32_t gGovMeanBusy[kDomains];
volatile uint32_t gFrameWindows = 0;
volatile uint32_t gCurBusyPm[kDomains];

inline uint32_t rd32(uintptr_t base, uint32_t reg) {
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

inline void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint32_t lutKHz(uint32_t row) {
    const uint32_t src = row >> 30;
    const uint32_t lval = row & 0xff;
    return src ? kXoKHz * lval : kGpllHalfKHz;
}

inline uint16_t le16p(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t le32p(const uint8_t *p) {
    return static_cast<uint32_t>(le16p(p)) | (static_cast<uint32_t>(le16p(p + 2)) << 16);
}

bool parseCmdDbBcm(const uint8_t *db, size_t bytes, const char *name, bool needUnitWidth, BcmInfo &out) {
    out = {};
    if (!db || bytes < 144u || le32p(db + 4) != QCOM_CMD_DB_MAGIC) return false;
    uint8_t id[8] = {};
    for (unsigned i = 0; i < 8u && name[i]; ++i) id[i] = static_cast<uint8_t>(name[i]);
    for (unsigned s = 0; s < 8u; ++s) {
        const uint8_t *slv = db + 8u + 16u * s;
        const uint16_t slvId = le16p(slv);
        if (!slvId) break;
        if (slvId != 5u) continue;
        const size_t heads = 144u + le16p(slv + 2);
        const size_t data = 144u + le16p(slv + 4);
        const size_t cnt = le16p(slv + 6);
        if (heads > bytes || cnt * 24u > bytes - heads) return false;
        for (size_t e = 0; e < cnt; ++e) {
            const uint8_t *ent = db + heads + 24u * e;
            bool match = true;
            for (unsigned i = 0; i < 8u; ++i) {
                if (ent[i] != id[i]) { match = false; break; }
            }
            if (!match) continue;
            const uint32_t addr = le32p(ent + 16);
            const size_t auxLen = le16p(ent + 20);
            const size_t auxOff = data + le16p(ent + 22);
            if (!addr || (addr & 3u) || auxLen != 8u || auxOff > bytes || auxLen > bytes - auxOff) return false;
            const uint8_t *aux = db + auxOff;
            const uint32_t unit = le32p(aux);
            const uint16_t width = le16p(aux + 4);
            const uint8_t vcd = aux[6];
            if (needUnitWidth && (!unit || !width)) return false;
            out.addr = addr;
            out.unit = unit;
            out.width = width;
            out.vcd = vcd;
            out.valid = true;
            return true;
        }
    }
    return false;
}

bool initCpuDdrVoter() {
    if (gDdr.ready) return true;
    IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbBase, kCmdDbSize);
    IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (dbMem) dbMem->release();
    uint8_t *copy = dbMap ? static_cast<uint8_t *>(IOMallocData(kCmdDbSize)) : nullptr;
    bool ok = false;
    if (dbMap && copy) {
        const uintptr_t dbVa = static_cast<uintptr_t>(dbMap->getVirtualAddress());
        for (uint32_t off = 0; off < kCmdDbSize; off += 4u) {
            const uint32_t w = rd32(dbVa, off);
            memcpy(copy + off, &w, 4u);
        }
        const bool haveSh0 = parseCmdDbBcm(copy, kCmdDbSize, "SH0", true, gDdr.sh0);
        const bool haveMc0 = parseCmdDbBcm(copy, kCmdDbSize, "MC0", true, gDdr.mc0);
        const bool haveAcv = parseCmdDbBcm(copy, kCmdDbSize, "ACV", false, gDdr.acv);
        if (haveSh0 && haveMc0) {
            BcmInfo list[3] = {gDdr.sh0, gDdr.mc0, gDdr.acv};
            const unsigned busw[3] = {16u, 4u, 0u};
            const bool fixed[3] = {false, false, true};
            gDdr.count = haveAcv ? 3u : 2u;
            for (unsigned j = 0; j < gDdr.count; ++j) {
                gDdr.addrs[j] = list[j].addr;
                const bool commit = (j + 1u == gDdr.count) || (list[j].vcd != list[j + 1u].vcd);
                for (unsigned i = 0; i < kDdrLevels; ++i) {
                    uint32_t data = commit ? 0x40000000u : 0u;
                    const uint32_t kbps = kCpuDdrKbps[i];
                    if (kbps) {
                        data |= 0x20000000u;
                        if (fixed[j]) {
                            if (kbps >= 10687500u) data |= 4u;
                        } else {
                            uint64_t peak = (static_cast<uint64_t>(kbps) * list[j].width) / busw[j];
                            peak = (peak * 1000ULL) / list[j].unit;
                            const uint32_t vote = peak > 0x3fffULL ? 0x3fffu : (peak ? static_cast<uint32_t>(peak) : 1u);
                            data |= (vote << 14) | vote;
                        }
                    }
                    gDdr.words[i][j] = data;
                }
            }
            ok = true;
        }
    }
    if (copy) IOFreeData(copy, kCmdDbSize);
    if (dbMap) dbMap->release();
    if (!ok) return false;

    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscBase, kRscSize);
    gDdr.rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (rscMem) rscMem->release();
    gDdr.rscVa = gDdr.rscMap ? static_cast<uintptr_t>(gDdr.rscMap->getVirtualAddress()) : 0;
    gDdr.ready = (gDdr.rscVa != 0);
    gDdr.curLevel = 0;
    if (gDdr.ready) {
        printf("TB710FU cpufreq: DDR BCM voter ready (SH0=%#x MC0=%#x ACV=%#x cnt=%u)\n",
               gDdr.sh0.addr, gDdr.mc0.addr, gDdr.acv.addr, gDdr.count);
    }
    return gDdr.ready;
}

bool sendCpuDdrVote(unsigned level) {
    if (!gDdr.ready || !gDdr.rscVa || !gDdr.count || level >= kDdrLevels) return false;
    IOLock *lock = tb710fu_rpmh_tcs2_lock();
    if (!lock) { ++gDdr.votesFail; return false; }
    IOLockLock(lock);

    const QcomRscLayout layout = qcom_rsc_layout(rd32(gDdr.rscVa, 0u));
    const uint32_t bit = 1u << kOwnedTcs;
    const uint32_t own = kRscTcs + kOwnedTcs * layout.tcs_stride;
    QcomRpmhWrite ops[32];
    unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, gDdr.addrs, gDdr.words[level], gDdr.count, ops, 32u);
    const uint32_t waitMask = rd32(gDdr.rscVa, own + layout.wait_for_cmpl);
    if (!n || waitMask == UINT32_MAX || (rd32(gDdr.rscVa, kRscTcs + layout.irq_status) & bit) ||
        rd32(gDdr.rscVa, own + layout.status) != 1u) {
        ++gDdr.votesFail;
        IOLockUnlock(lock);
        return false;
    }

    const uintptr_t irqReg = gDdr.rscVa + kRscTcs;
    const uint32_t irqEn = tb710fu_rpmh_irq_update(irqReg, bit, bit);
    if (irqEn == UINT32_MAX) {
        ++gDdr.votesFail;
        IOLockUnlock(lock);
        return false;
    }
    for (unsigned i = 0; i < n; ++i) wr32(gDdr.rscVa, kRscTcs + ops[i].offset, ops[i].value);
    bool done = false;
    for (unsigned i = 0; i < 3000u; ++i) {
        if ((rd32(gDdr.rscVa, kRscTcs + layout.irq_status) & bit) &&
            rd32(gDdr.rscVa, own + layout.status) == 1u) {
            done = true;
            break;
        }
        IODelay(10);
    }
    wr32(gDdr.rscVa, own + layout.control, 1u << 16);
    n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 32u);
    for (unsigned i = 0; i < n; ++i) wr32(gDdr.rscVa, kRscTcs + ops[i].offset, ops[i].value);
    wr32(gDdr.rscVa, own + layout.wait_for_cmpl, 0u);
    // Always clear our TCS IRQ enable bit after polling finishes so we never
    // leave TCS 2 armed on the shared APPS RSC GIC SPI 5 line.
    (void)tb710fu_rpmh_irq_update(irqReg, bit, 0u);
    IOLockUnlock(lock);

    if (done) {
        gDdr.curLevel = level;
        ++gDdr.votesOk;
    } else {
        ++gDdr.votesFail;
    }
    return done;
}

bool mapWindow(Window &w, uint64_t base) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, kWindowSize);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    w.voted = -1;
    return w.va != 0;
}

void buildLevels(Window &w, Levels &l, bool filterTurbo) {
    l.count = 0;
    w.rawRows = 0;
    uint32_t prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        const uint32_t row = rd32(w.va, kRegFreqLut + i * 4);
        const uint32_t khz = lutKHz(row);
        if (!khz || (i > 0 && khz == prev)) break;
        w.rawRows = i + 1;
        prev = khz;
        if (filterTurbo && ((row >> 16) & 7) == 1) continue;
        if (gCapKHz && khz > gCapKHz) continue;
        unsigned at = l.count;
        while (at > 0 && l.khz[at - 1] > khz) {
            l.khz[at] = l.khz[at - 1];
            l.index[at] = l.index[at - 1];
            --at;
        }
        l.khz[at] = khz;
        l.index[at] = static_cast<uint8_t>(i);
        ++l.count;
    }
    if (!l.count && filterTurbo) {
        buildLevels(w, l, false);
        return;
    }
    if (gFloorKHz && l.count > 1) {
        unsigned first = 0;
        while (first + 1 < l.count && l.khz[first] < gFloorKHz) ++first;
        for (unsigned i = first; i < l.count; ++i) {
            l.khz[i - first] = l.khz[i];
            l.index[i - first] = l.index[i];
        }
        l.count -= first;
    }
    w.usableRows = l.count;
    w.minKHz = l.count ? l.khz[0] : 0;
    w.maxKHz = l.count ? l.khz[l.count - 1] : 0;
}

void setDomainLevel(unsigned d, unsigned at) {
    Window &w = gDomain[d];
    const uint32_t level = gLevels[d].index[at];
    wr32(w.va, kRegPerfState, level);
    const uint32_t dcvs = rd32(w.va, kRegDcvsCtrl);
    w.dcvsCtrl = dcvs;
    if (dcvs & 1) {
        for (unsigned c = 1; c < kDomainHwSlots[d]; ++c) {
            wr32(w.va, kRegPerfState + c * 4, level);
        }
    }
    w.voted = static_cast<int>(level);
    w.votedKHz = gLevels[d].khz[at];
}

void setL3Level(unsigned at) {
    if (!gL3.va || at >= gL3Levels.count) return;
    const uint32_t level = gL3Levels.index[at];
    if (gL3.voted == static_cast<int>(level)) return;
    wr32(gL3.va, kRegL3Vote, level);
    gL3.voted = static_cast<int>(level);
    gL3.votedKHz = gL3Levels.khz[at];
}

void initEnabledWindows(bool applyStaticVote) {
    for (unsigned d = 0; d < kDomains; ++d) {
        Window &w = gDomain[d];
        if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
        if (!w.usableRows) {
            w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
            w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
            buildLevels(w, gLevels[d], kDomainHwSlots[d] > 1);
        }
        if (applyStaticVote && w.voted < 0 && gLevels[d].count) {
            setDomainLevel(d, gLevels[d].count - 1);
        }
    }
    if (gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
        if (!gL3.usableRows) {
            buildLevels(gL3, gL3Levels, false);
        }
        if (applyStaticVote && gL3.voted < 0 && gL3Levels.count) {
            setL3Level(gL3Levels.count - 1);
        }
    }
}

void governorThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb710fu-cpufreq");
    uint64_t lastIdle[kCpus] = {};
    uint64_t lastT = mach_absolute_time();
    for (unsigned c = 0; c < kCpus; ++c) {
        lastIdle[c] = tb710fu_cpu_idle_mach(static_cast<int>(c));
    }
    unsigned cur[kDomains] = {};
    unsigned down[kDomains] = {};
    unsigned quiet[kDomains] = {};
    bool ready[kDomains] = {};
    bool l3Ready = false;
    unsigned curL3 = 0;
    unsigned downL3 = 0;

    uint64_t frameAbs = 0, frameEnd = 0, touchBoostAbs = 0, highFpsHoldAbs = 0, highFpsEnd = 0;
    uint64_t subWinNs = 0;
    uint32_t subWinCount = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(gFrameMs) * 1000000ull, &frameAbs);
    nanoseconds_to_absolutetime(400000000ull, &touchBoostAbs);
    nanoseconds_to_absolutetime(400000000ull, &highFpsHoldAbs);
    uint32_t submits = 0, retired = 0;
    native_adreno_fences(&submits, &retired);

    uint64_t winNs = 0;
    uint64_t mhzNs[kDomains] = {};
    uint64_t busyNs[kDomains] = {};
    uint32_t changes[kDomains] = {};
    bool fastPoll = false;
    bool ddrInitTried = false;
    unsigned ddrDelayTicks = 0;
    unsigned downDdr = 0;
    // Hysteresis state for the static-desktop policy (see kHotSustainTicks).
    unsigned hotTicks = 0;      // consecutive windows with one domain really hot
    unsigned deepIdleTicks = 0; // consecutive windows below kDeepIdleBusyPm
    bool deepIdle = false;
    bool sustained = false;

    for (;;) {
        // Deep idle may poll slower; framing and any load keep the 16 ms cadence.
        const bool quietPanel = deepIdle && !fastPoll && tb710fu_backlight_is_off();
        IOSleep(quietPanel ? 64u : (fastPoll ? 8 : (deepIdle ? kDeepIdleSleepMs : 16u)));
        const bool screenOff = tb710fu_backlight_is_off();
        const uint64_t t = mach_absolute_time();
        const uint64_t dt = t - lastT;
        lastT = t;
        if (!dt) continue;

        uint64_t ns = 0;
        absolutetime_to_nanoseconds(dt, &ns);
        winNs += ns;

        // Background GPU jobs still count toward load. They should not
        // request a display FPS floor while the physical LEDs are off.
        if (screenOff) {
            highFpsEnd = frameEnd = subWinNs = 0;
            subWinCount = 0;
        }
        if (frameAbs) {
            uint32_t now = 0, retNow = 0;
            if (native_adreno_fences(&now, &retNow)) {
                const uint32_t delta = now - submits;
                if (!screenOff && delta != 0u) {
                    frameEnd = t + frameAbs;
                    subWinCount += delta;
                }
                submits = now;
            }
            subWinNs += ns;
            if (subWinCount >= 4u) {
                // >= 4 GPU fence submissions within <= 250 ms (>= 16 FPS continuous UI drag,
                // mouse/trackpad movement, scrolling, video, or 3D): hold SM8650 low-voltage
                // efficiency-knee CPU + L3 + DDR floors so WindowServer never stalls at ~600 MHz.
                highFpsEnd = t + highFpsHoldAbs;
                subWinNs = 0;
                subWinCount = 0;
            } else if (subWinNs >= 250000000ull) {
                subWinNs = 0;
                subWinCount = 0;
            }
        }
        const uint64_t lastTouch = tb710fu_touch_last_mach();
        const bool touchBoost = !screenOff && (lastTouch != 0 && t >= lastTouch && (t - lastTouch) < touchBoostAbs);
        const bool highFps = (t < highFpsEnd) || touchBoost;
        const bool framing = (t < frameEnd) || highFps;
        if (framing) __atomic_fetch_add(&gFrameWindows, 1u, __ATOMIC_RELAXED);

        uint64_t busy[kDomains] = {};
        for (unsigned c = 0; c < kCpus; ++c) {
            const uint64_t idle = tb710fu_cpu_idle_mach(static_cast<int>(c));
            const uint64_t di = idle - lastIdle[c];
            lastIdle[c] = idle;
            const uint64_t b = di >= dt ? 0 : (dt - di) * 1000 / dt;
            const unsigned d = kCpuDomain[c];
            if (b > busy[d]) busy[d] = b;
        }

        uint64_t maxPBusy = 0;
        const int gpuTemp = tb710fu_a750_temp_deci_c();
        // High-performance SM8650 thermal envelope: keep full 3.30 GHz X4 + 2.96 GHz A720
        // uncapped below 88C so 120+ Hz gaming never gets single-thread throttled (previous
        // 72/78C Android-60Hz caps cut X4 to 2.17 GHz & A720-hi to 1.92 GHz at 79C, pushing
        // MC frame interval from ~7ms to 10+ms). Protect silicon smoothly at 88C / 92C.
        static constexpr uint32_t kWarmCapKHz[kDomains] = {
            1900800u, 2649600u, 2956800u, 2649600u
        };
        static constexpr uint32_t kHotCapKHz[kDomains] = {
            1689600u, 2323200u, 2553600u, 2323200u
        };
        const uint32_t *thermalCapKHz = (gpuTemp >= 920) ? kHotCapKHz
                                                         : ((gpuTemp >= 880) ? kWarmCapKHz : nullptr);
        const unsigned downHold = (!framing && !fastPoll) ? 3u : (highFps ? 5u : (fastPoll ? 5u : 4u));
        IOLockLock(gLock);
        for (unsigned d = 0; d < kDomains; ++d) {
            gCurBusyPm[d] = static_cast<uint32_t>(busy[d]);
            Window &w = gDomain[d];
            if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
            Levels &l = gLevels[d];
            if (!ready[d]) {
                if (!w.usableRows) {
                    w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
                    w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
                    buildLevels(w, l, kDomainHwSlots[d] > 1);
                }
                if (!l.count) continue;
                cur[d] = l.count - 1;
                setDomainLevel(d, cur[d]);
                ready[d] = true;
            }
            if (d > 0 && busy[d] > maxPBusy) maxPBusy = busy[d];

            // Attribute the elapsed interval to the vote in effect before this update.
            mhzNs[d] += static_cast<uint64_t>(l.khz[cur[d]] / 1000u) * ns;
            busyNs[d] += busy[d] * ns;
            unsigned want = l.count - 1;
            const uint64_t topBusy = highFps ? 650u : 720u;
            if (busy[d] < topBusy) {
                const uint64_t utilMul = highFps ? 145u : 135u;
                const uint64_t need = static_cast<uint64_t>(l.khz[cur[d]]) * busy[d] * utilMul / 100000;
                want = 0;
                while (want + 1 < l.count && l.khz[want] < need) ++want;
            }
            if (highFps) {
                // High-FPS floor: hold SM8650 active gaming knee across all 4 clusters
                // (d0=1459, d1=1920, d2=2170, d3=1920 MHz) so active 120+ Hz frames never
                // dip into low-clock ramp latency between vsyncs or during UI interactions.
                static constexpr uint32_t kInteractiveFloorKHz[kDomains] = {
                    1459200u, 1920000u, 2169600u, 1920000u
                };
                while (want + 1 < l.count && l.khz[want] < kInteractiveFloorKHz[d]) {
                    ++want;
                }
            } else if (framing && busy[d] >= 40) {
                const unsigned floorPct = (d > 0 && busy[d] >= 160)
                                              ? (gFramePct > 55u ? gFramePct : 55u)
                                              : gFramePct;
                while (want + 1 < l.count &&
                       static_cast<uint64_t>(l.khz[want]) * 100 < static_cast<uint64_t>(l.khz[l.count - 1]) * floorPct) {
                    ++want;
                }
            }
            if (d > 0) {
                quiet[d] = busy[d] < 250 ? quiet[d] + 1 : 0;
                if (quiet[d] < (fastPoll ? 12u : 6u)) {
                    while (want + 1 < l.count && l.khz[want] * 3 < l.khz[l.count - 1]) ++want;
                }
            }
            if (thermalCapKHz) {
                while (want > 0 && l.khz[want] > thermalCapKHz[d]) --want;
            }
            if (want > cur[d]) {
                cur[d] = want;
                down[d] = 0;
                setDomainLevel(d, want);
                ++changes[d];
            } else if (want < cur[d]) {
                const bool overThermal = (thermalCapKHz && l.khz[cur[d]] > thermalCapKHz[d]);
                if (overThermal || ++down[d] >= downHold) {
                    // During active framing, step down gradually to avoid sawtooth frame jitter.
                    const unsigned next = (framing && cur[d] > want + 2u) ? (cur[d] - 2u) : want;
                    cur[d] = next;
                    down[d] = 0;
                    setDomainLevel(d, next);
                    ++changes[d];
                }
            } else {
                down[d] = 0;
            }
        }
        // Sustained-load classification, evaluated once per window for L3 + DDR.
        // `sustained` means "the window is genuinely loaded". A single core
        // briefly spiking to 100 % is NOT enough: either the aggregate of the
        // per-domain peaks says the machine is busy, or one domain must stay hot
        // for kHotSustainTicks windows. Background threads that migrate between
        // cores fail both tests, which is exactly the measured case.
        // `framing` bypasses this entirely — see the call sites below.
        uint64_t sumBusy = 0;
        for (unsigned d = 0; d < kDomains; ++d) sumBusy += busy[d];
        const uint32_t avgBusy = static_cast<uint32_t>(sumBusy / kDomains);
        if ((framing || touchBoost) && maxPBusy >= kHotBusyPm) {
            if (hotTicks < kHotSustainTicks) ++hotTicks;
        } else {
            hotTicks = 0;
        }
        sustained = (avgBusy >= kSustainedAvgPm) || (hotTicks >= kHotSustainTicks);

        // maxPBusy deliberately excludes d0 (it only aggregates the performance
        // domains, see the `d > 0` guard on its update), so a quiet big cluster
        // with a busy little cluster - exactly what a touch or a UI thread looks
        // like - must not count as deep idle. Slowing the governor to 24 ms while
        // d0 is loaded would delay the boost that a drag needs by up to three
        // 120 Hz frames, so d0 gates this tier too.
        const bool allDomainsQuiet = !highFps && !framing && maxPBusy < kDeepIdleBusyPm && busy[0] < kDeepIdleBusyPm;
        if (allDomainsQuiet) {
            if (deepIdleTicks < kDeepIdleTicks) ++deepIdleTicks;
        } else {
            deepIdleTicks = 0;
        }
        deepIdle = deepIdleTicks >= kDeepIdleTicks;

        fastPoll = highFps || framing || maxPBusy >= 350;

        if (gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
            if (!l3Ready) {
                if (!gL3.usableRows) buildLevels(gL3, gL3Levels, false);
                if (gL3Levels.count) {
                    curL3 = gL3Levels.count - 1;
                    setL3Level(curL3);
                    l3Ready = true;
                }
            }
            if (l3Ready && gL3Levels.count) {
                unsigned wantL3 = gL3Levels.count - 1;
                // Static-desktop fix: a lone core spiking to 100 % used to jump
                // straight to the top L3 slot (2035 MHz measured on an idle
                // desktop) because the `>= 650` branch below unconditionally
                // selected the highest level. Outside framing, the top slot now
                // requires a genuinely sustained load; a single-core burst tops
                // out at 60 % of the ladder until kHotSustainTicks confirms it.
                const unsigned ceilL3 = (gL3Levels.count - 1) * 60u / 100u;
                if (maxPBusy < 650) {
                    wantL3 = static_cast<unsigned>(maxPBusy * (gL3Levels.count - 1) / 650);
                    if (highFps) {
                        while (wantL3 + 1 < gL3Levels.count && gL3Levels.khz[wantL3] < 1344000u) {
                            ++wantL3;
                        }
                    } else if (framing) {
                        const unsigned floorL3 = (gL3Levels.count - 1) * 35u / 100u;
                        if (wantL3 < floorL3) wantL3 = floorL3;
                    }
                    if (!framing && !sustained && wantL3 > ceilL3) wantL3 = ceilL3;
                } else if (!framing && !sustained) {
                    wantL3 = ceilL3;
                }
                if (gpuTemp >= 900) {
                    const unsigned thermL3 = (gL3Levels.count - 1) * 90u / 100u;
                    if (wantL3 > thermL3) wantL3 = thermL3;
                }
                if (wantL3 > curL3) {
                    curL3 = wantL3;
                    downL3 = 0;
                    setL3Level(curL3);
                } else if (wantL3 < curL3) {
                    // Static-desktop fix: 8 windows (~64–128 ms) of hold before dropping
                    // L3. Dropping to 3 windows in the quiet, non-framing case removes
                    // needless latency; framing keeps the original 8 for stability.
                    const unsigned holdL3 = (!framing && !fastPoll) ? 3u : 8u;
                    if (++downL3 >= holdL3) {
                        curL3 = wantL3;
                        downL3 = 0;
                        setL3Level(curL3);
                    }
                } else {
                    downL3 = 0;
                }
            }
        }
        if (winNs >= 10000000000ull) {
            gGovWindowNs = winNs;
            for (unsigned d = 0; d < kDomains; ++d) {
                gGovChanges[d] = changes[d];
                gGovMeanMHz[d] = static_cast<uint32_t>(mhzNs[d] / winNs);
                gGovMeanBusy[d] = static_cast<uint32_t>(busyNs[d] / winNs / 10u);
                changes[d] = 0;
                mhzNs[d] = 0;
                busyNs[d] = 0;
            }
            winNs = 0;
        }
        IOLockUnlock(gLock);

        // CPU-side LLCC (SH0) + LPDDR5X (MC0) + ACV RPMh BCM dynamic voting (after WCN rails settle).
        if (gDdrEnable) {
            if (!ddrInitTried) {
                if (++ddrDelayTicks >= 900u) { /* ~15s after governor start */
                    ddrInitTried = true;
                    initCpuDdrVoter();
                }
            }
            if (gDdr.ready) {
                unsigned wantDdr = 0u;
                if (maxPBusy >= 700u || sustained) {
                    wantDdr = (framing || sustained) ? (kDdrLevels - 1u) : kTopCeilDdr;
                } else if (maxPBusy >= 500u) {
                    wantDdr = framing ? 6u : kTopCeilDdr;
                } else if (framing && maxPBusy >= 150u) {
                    wantDdr = kTopCeilDdr; /* level 5 (8.17 GB/s), keeps ACV perfmode off */
                } else if (maxPBusy >= 200u) {
                    wantDdr = 3u + static_cast<unsigned>((maxPBusy - 200u) * (kDdrLevels - 4u) / 300u);
                    if (wantDdr >= kDdrLevels) wantDdr = kDdrLevels - 1u;
                    // Same ceiling outside framing: a single hot core tops out at
                    // kTopCeilDdr instead of the full 16.5 GB/s tier.
                    if (!framing && !sustained && wantDdr > kTopCeilDdr) wantDdr = kTopCeilDdr;
                } else if (framing || maxPBusy >= 80u || busy[0] >= 500u) {
                    wantDdr = 2u;
                }
                if (highFps) {
                    const unsigned floorDdr = (maxPBusy >= 120u) ? kTopCeilDdr : 4u;
                    if (wantDdr < floorDdr) wantDdr = floorDdr;
                }
                if (gpuTemp >= 910 && wantDdr > 8u) {
                    wantDdr = 8u;
                }
                // Never leave a framing window on a reduced tier: if the previous
                // static window had already dropped the vote, framing must be able
                // to climb back immediately (upgrade path is unconditional below).
                if (wantDdr > gDdr.curLevel) {
                    downDdr = 0u;
                    sendCpuDdrVote(wantDdr);
                } else if (wantDdr < gDdr.curLevel) {
                    // Static-desktop fix: 12/24 windows (~190–380 ms) held DDR high
                    // long after a transient. 4 windows (~32–64 ms) in the quiet
                    // non-framing case; framing keeps the original 24 for stability.
                    const unsigned holdDdr = (!framing && !fastPoll) ? 4u : (fastPoll ? 24u : 12u);
                    if (++downDdr >= holdDdr) {
                        downDdr = 0u;
                        sendCpuDdrVote(wantDdr);
                    }
                } else {
                    downDdr = 0u;
                }
            }
        }
    }
}
}  // namespace

extern "C" void tb710fu_cpufreq_start(void) {
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    unsigned mode = 4, capMHz = 0, minMHz = 0, frameMs = 250, framePct = 42;
    PE_parse_boot_argn("tb710fu-cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("tb710fu-cpufreq-cap", &capMHz, sizeof(capMHz));
    PE_parse_boot_argn("tb710fu-cpufreq-min", &minMHz, sizeof(minMHz));
    PE_parse_boot_argn("tb710fu-cpufreq-frame-ms", &frameMs, sizeof(frameMs));
    PE_parse_boot_argn("tb710fu-cpufreq-frame-pct", &framePct, sizeof(framePct));

    gMode = mode;
    gCapKHz = capMHz * 1000u;
    gFloorKHz = minMHz * 1000u;
    gFrameMs = frameMs;
    gFramePct = framePct > 100 ? 100 : framePct;
    if (!gMode) return;

    gLock = IOLockAlloc();
    if (!gLock) return;
    gStage = 1;
    for (unsigned d = 0; d < kDomains; ++d) mapWindow(gDomain[d], kDomainBase[d]);
    mapWindow(gL3, kL3Base);

    IOLockLock(gLock);
    /* Boost all domains out of any 499 MHz boot floor immediately during boot. */
    initEnabledWindows(gMode >= 3);
    gStage = 2;
    IOLog("TB710FU cpufreq: mode=%u d0=%u->%u d1=%u->%u d2=%u->%u d3=%u->%u L3=%u MHz\n",
          gMode,
          gDomain[0].preKHz / 1000, gDomain[0].votedKHz / 1000,
          gDomain[1].preKHz / 1000, gDomain[1].votedKHz / 1000,
          gDomain[2].preKHz / 1000, gDomain[2].votedKHz / 1000,
          gDomain[3].preKHz / 1000, gDomain[3].votedKHz / 1000,
          gL3.votedKHz / 1000);
    IOLockUnlock(gLock);

    if (gMode >= 4) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(governorThread, nullptr, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            gStage = 3;
        }
    }
}

extern "C" void tb710fu_cpufreq_report(void) {
    const int gpuTemp = tb710fu_a750_temp_deci_c();
    const unsigned tcap = (gpuTemp >= 920) ? 2u : ((gpuTemp >= 880) ? 1u : 0u);
    printf("TB710FU cpufreq: mode=%u stage=%u frame=%ums/%u%% tcap=%u d0=%uMHz(%u%%) d1=%uMHz(%u%%) d2=%uMHz(%u%%) d3=%uMHz(%u%%) L3=%uMHz ddr=%u(lvl=%u ok=%u fail=%u)\n",
           gMode, gStage, gFrameMs, gFramePct, tcap,
           gDomain[0].votedKHz / 1000u, gCurBusyPm[0] / 10u,
           gDomain[1].votedKHz / 1000u, gCurBusyPm[1] / 10u,
           gDomain[2].votedKHz / 1000u, gCurBusyPm[2] / 10u,
           gDomain[3].votedKHz / 1000u, gCurBusyPm[3] / 10u,
           gL3.votedKHz / 1000u,
           gDdr.ready ? 1u : 0u, gDdr.curLevel, gDdr.votesOk, gDdr.votesFail);
    unsigned targetMv[kDomains] = {};
    uint64_t windowNs = 0;
    uint32_t meanMHz[kDomains] = {}, meanBusy[kDomains] = {}, changes[kDomains] = {};
    if (gLock && IOLockTryLock(gLock)) {
        windowNs = gGovWindowNs;
        for (unsigned d = 0; d < kDomains; ++d) {
            meanMHz[d] = gGovMeanMHz[d];
            meanBusy[d] = gGovMeanBusy[d];
            changes[d] = gGovChanges[d];
            const Window &w = gDomain[d];
            if (w.va && w.votedKHz && w.voted >= 0 && static_cast<unsigned>(w.voted) < w.rawRows &&
                (rd32(w.va, kRegEnable) & 1u)) {
                targetMv[d] = rd32(w.va, kRegVoltLut + 4u * static_cast<unsigned>(w.voted)) & 0xfffu;
            }
        }
        IOLockUnlock(gLock);
    }
    printf("TB710FU cpufreq: opp_target_mv d0=%u d1=%u d2=%u d3=%u (0=unavailable)\n",
           targetMv[0], targetMv[1], targetMv[2], targetMv[3]);
    if (windowNs) {
        printf("TB710FU cpufreq: window_ms=%llu mean_vote_mhz=%u/%u/%u/%u "
               "mean_peak_core_busy_pct=%u/%u/%u/%u vote_changes=%u/%u/%u/%u\n",
               static_cast<unsigned long long>(windowNs / 1000000u),
               meanMHz[0], meanMHz[1], meanMHz[2], meanMHz[3],
               meanBusy[0], meanBusy[1], meanBusy[2], meanBusy[3],
               changes[0], changes[1], changes[2], changes[3]);
    }
}
