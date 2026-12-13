// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB710FU (SM8650Q-AB) USB OTG / Host driver using native AppleUSBXHCI on DWC3 (0x0a600000).
// Hardware addresses & wiring from TB710FU Ubuntu boot_a.img DTB (usb@a600000, phy@88e3000,
// pm8550b-eusb2-repeater @ SPMI 0x7fd, GIC SPI 133 -> INTID 165, SMMU SID 0x40).
// Runtime AppleUSBXHCI subclassing uses PAC-verified 427-slot vtable cloning (0/427 mismatches
// against macOS 27.3 26C5035r) with only slots 7 (getMetaClass), 292 (defaultPowerState=3),
// 419 (regRead64), 420 (regWrite32), and 421 (regWrite64 hi-lo quirk) overridden.
#include "Tb710fuOtgAbi.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOInterruptController.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/kernel_mach_header.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern "C" {
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                      uint32_t *out_flags, uint64_t *out_token) __attribute__((weak_import));
int armcpu_spi_mask(uint32_t intid, bool mask) __attribute__((weak_import));
int tb710fu_cdc_yield_to_host(void) __attribute__((weak_import));
void tb710fu_cdc_reclaim_from_host(void) __attribute__((weak_import));
int tb710fu_cdc_hw_ready(void) __attribute__((weak_import));
int tb710fu_cdc_usb3_supply(int enable) __attribute__((weak_import));
int tb710fu_cdc_smmu_info(uint32_t *slot, uint32_t *bank) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kDwc3Base = 0x0a600000ULL;
constexpr uint64_t kDwc3GlobalBase = kDwc3Base + 0xc000ULL;
constexpr uint64_t kQscratchBase = kDwc3Base + 0xf8800ULL;
constexpr uint64_t kSmmuBase = 0x15000000ULL;
constexpr uint64_t kSmmuBytes = 0x100000ULL;
constexpr uint64_t kSpmiCoreBase = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgBase = 0x0c42d000ULL;
constexpr uint64_t kSpmiChnBase = 0x0c500000ULL;
constexpr uint32_t kUsbIrq = 133u + 32u; // GIC SPI 133 -> INTID 165
constexpr uint32_t kUsbSid = 0x40u;
// /arm-io translates intc's 0x100000 offset through its 0x17000000 range.
constexpr uint64_t kGicDistributor = 0x17100000ULL;

constexpr uint32_t kCbSctlr = 0x000u;
constexpr uint32_t kCbTtbr0 = 0x020u;
constexpr uint32_t kCbTtbr1 = 0x028u;
constexpr uint32_t kCbTcr = 0x030u;
constexpr uint32_t kCbTcr2 = 0x010u;
constexpr uint32_t kCbMair0 = 0x038u;
constexpr uint32_t kCbMair1 = 0x03cu;
constexpr uint32_t kCbFsr = 0x058u;
constexpr uint32_t kCbTlbiAsid = 0x610u;
constexpr uint32_t kCbTlbSync = 0x7f0u;
constexpr uint32_t kCbTlbStatus = 0x7f4u;

enum OtgRole : int {
    kRoleDevice = 0,
    kRoleHost = 1,
    kRoleBlocked = 2,
};

struct MmioRegion {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool mapMmio(MmioRegion &r, uint64_t pa, uint64_t bytes)
{
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

void unmapMmio(MmioRegion &r)
{
    if (r.map) {
        r.map->release();
        r.map = nullptr;
    }
    r.va = nullptr;
}

// ---------------------------------------------------------------------------
// PM8550B eUSB2 Repeater (SPMI SID 7, 0xfd00) host/device mode switch
// ---------------------------------------------------------------------------
bool spmiWait(volatile uint32_t *reg)
{
    for (unsigned i = 0; i < 1000; ++i) {
        const uint32_t st = reg[0x8 / 4];
        if (st & 1u) {
            return (st & 0x1eu) == 0;
        }
        IODelay(10);
    }
    return false;
}

bool spmiWriteByte(volatile uint32_t *chn, uint8_t off, uint8_t val)
{
    chn[0x10 / 4] = val;
    barrier();
    chn[0x0 / 4] = (0u << 27) | (static_cast<uint32_t>(off) << 4); // EXT_WRITEL, 1 byte
    barrier();
    return spmiWait(chn);
}

bool repeaterSetHostMode(bool host)
{
    MmioRegion core = {}, cnfg = {}, chn = {};
    if (!mapMmio(core, kSpmiCoreBase, 0x3000) || !mapMmio(cnfg, kSpmiCnfgBase, 0x2000)) {
        unmapMmio(core);
        unmapMmio(cnfg);
        return false;
    }
    int apid = -1;
    const uint32_t count = core.va[0x4 / 4] & 0x7ffu;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        const uint32_t m = core.va[(0x2000 + 4 * i) / 4];
        if (((m >> 8) & 0xfffu) != 0x7fdu) continue;
        const int owner = static_cast<int>(cnfg.va[i] & 7u);
        if (apid < 0 || owner == 0) apid = static_cast<int>(i);
    }
    bool ok = false;
    if (apid >= 0 && mapMmio(chn, kSpmiChnBase + 0x1000ULL * static_cast<uint64_t>(apid), 0x1000)) {
        const uint8_t force = host ? (1u << 6) : 0u; // F_CLK_19P2M_EN / V_CLK_19P2M_EN
        ok = spmiWriteByte(chn.va, 0xe8u, force) && spmiWriteByte(chn.va, 0xedu, force);
        printf("TB710FU OTG: PM8550B clock force=%02x ok=%u\n", force, ok ? 1u : 0u);
    }
    unmapMmio(chn);
    unmapMmio(cnfg);
    unmapMmio(core);
    return ok;
}

// ---------------------------------------------------------------------------
// SMMU SID 0x40 coherent WB-ISH Stage-1 identity map for AppleUSBXHCI DMA
// ---------------------------------------------------------------------------
IOBufferMemoryDescriptor *gSmmuTable = nullptr;
bool gSmmuCoherentActive = false;
bool gSmmuRestorePending = false;
uint32_t gSmmuSavedSctlr = 0;
uint32_t gSmmuSavedCbar = 0;
uint32_t gSmmuSavedCba2r = 0;
constexpr unsigned kContextRegs[] = {
    kCbTcr2, kCbTcr, kCbTtbr0, kCbTtbr0 + 4, kCbTtbr1, kCbTtbr1 + 4, kCbMair0, kCbMair1
};
constexpr unsigned kContextCount = sizeof(kContextRegs) / sizeof(kContextRegs[0]);
uint32_t gSavedContext[kContextCount] = {};
uint32_t gSmmuSlot = 0xffffffffu;
uint32_t gSmmuBank = 0xffffffffu;

bool ensureSmmuCoherent(bool enable)
{
    MmioRegion smmu = {};
    if (!mapMmio(smmu, kSmmuBase, kSmmuBytes)) return false;

    const uint32_t idr0 = smmu.va[0x20 / 4];
    const uint32_t idr1 = smmu.va[0x24 / 4];
    unsigned groups = idr0 & 0xffu;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 0xffu;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (!groups || banks < 2u || banks > 128u || pages > 128u || (pages + banks) * 4096u > kSmmuBytes) {
        unmapMmio(smmu);
        return false;
    }

    // Locate the slot & bank CDC already claimed for SID 0x40, or find a free one.
    if (gSmmuBank == 0xffffffffu) {
        uint32_t cSlot = 0xffffffffu, cBank = 0xffffffffu;
        if (tb710fu_cdc_smmu_info && tb710fu_cdc_smmu_info(&cSlot, &cBank) && cBank < banks) {
            gSmmuSlot = cSlot;
            gSmmuBank = cBank;
        } else {
            for (unsigned i = 0; i < groups; ++i) {
                const uint32_t smr = smmu.va[(0x800 + 4 * i) / 4];
                if (!(smr & 0x80000000u)) continue;
                const uint32_t mask = (smr >> 16) & 0x7fffu;
                if (((smr ^ kUsbSid) & 0xffffu & ~mask) == 0 && (mask & kUsbSid) == 0) {
                    const uint32_t s2cr = smmu.va[(0xc00 + 4 * i) / 4];
                    if (((s2cr >> 16) & 3u) == 0u) {
                        gSmmuSlot = i;
                        gSmmuBank = s2cr & 0x7fu;
                        break;
                    }
                }
            }
        }
    }

    if (gSmmuBank == 0xffffffffu || gSmmuBank >= banks) {
        printf("TB710FU OTG: SMMU SID 0x40 bank not found\n");
        unmapMmio(smmu);
        return false;
    }

    volatile uint32_t *cb = smmu.va + (pages + gSmmuBank) * 1024u;
    if (enable) {
        if (!gSmmuTable) {
            gSmmuTable = IOBufferMemoryDescriptor::withOptions(
                static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                4096, 4096);
            if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(gSmmuTable);
                unmapMmio(smmu);
                return false;
            }
            uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
            bzero(table, 4096);
            // 1 GiB blocks for 2..64 GiB: AF=1 (bit 10), SH=3 ISH (bits 9:8), AP=1 RW (bit 6), AttrIdx=0 (WB-RA-WA), Block=1.
            for (uint64_t i = 2; i < 64; ++i) {
                table[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
            }
            for (uintptr_t at = reinterpret_cast<uintptr_t>(table);
                 at < reinterpret_cast<uintptr_t>(table) + 4096; at += 64) {
                __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
            }
            barrier();
        }
        const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
        if (!gSmmuRestorePending) {
            gSmmuSavedSctlr = cb[kCbSctlr / 4];
            if (gSmmuSavedSctlr & 1u) {
                unmapMmio(smmu);
                return false;
            }
            gSmmuSavedCbar = smmu.va[0x1000 / 4 + gSmmuBank];
            gSmmuSavedCba2r = smmu.va[0x1800 / 4 + gSmmuBank];
            for (unsigned index = 0; index < kContextCount; ++index)
                gSavedContext[index] = cb[kContextRegs[index] / 4];
            gSmmuRestorePending = true;
        }
        smmu.va[(0x1800 + 4 * gSmmuBank) / 4] = 1u;                             // CBA2R: VA64
        smmu.va[(0x1000 + 4 * gSmmuBank) / 4] = (1u << 16) | (0xfu << 12) | (2u << 8); // CBAR: S1 + S2 bypass, ISH
        cb[kCbTcr2 / 4] = 2u | (7u << 15);                                      // 40-bit PA, sign-extend
        cb[kCbTcr / 4] = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);// T0SZ=28 (64G), WB-ISH walk, 4K, EPD1
        cb[kCbTtbr0 / 4] = static_cast<uint32_t>(tablePa);
        cb[kCbTtbr0 / 4 + 1] = static_cast<uint32_t>(tablePa >> 32);
        cb[kCbTtbr1 / 4] = 0;
        cb[kCbTtbr1 / 4 + 1] = 0;
        cb[kCbMair0 / 4] = 0xffu;                                               // Attr0: Normal WB-RA-WA
        cb[kCbMair1 / 4] = 0;
        barrier();
        cb[kCbTlbiAsid / 4] = 0;
        cb[kCbTlbSync / 4] = 0;
        barrier();
        for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
        cb[kCbFsr / 4] = cb[kCbFsr / 4];
        cb[kCbSctlr / 4] = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12); // M, TRE, AFE, CFRE, HUPCF, ASIDPNE
        barrier();
        gSmmuCoherentActive = (cb[kCbSctlr / 4] & 1u) != 0;
        printf("TB710FU OTG: SMMU slot=%u bank=%u coherent=%u sctlr=%08x\n",
               gSmmuSlot, gSmmuBank, gSmmuCoherentActive ? 1u : 0u, cb[kCbSctlr / 4]);
    } else if (gSmmuRestorePending) {
        // Capture any latched translation fault before giving the bank back to CDC.
        printf("TB710FU OTG: host SMMU exit bank=%u fsr=%08x\n",
               gSmmuBank, cb[kCbFsr / 4]);
        cb[kCbSctlr / 4] = gSmmuSavedSctlr;
        barrier();
        cb[kCbTlbiAsid / 4] = 0;
        cb[kCbTlbSync / 4] = 0;
        barrier();
        for (unsigned poll = 0; poll < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++poll)
            IODelay(10);
        if ((cb[kCbTlbStatus / 4] & 1u) || cb[kCbSctlr / 4] != gSmmuSavedSctlr) {
            unmapMmio(smmu);
            return false;
        }
        smmu.va[0x1800 / 4 + gSmmuBank] = gSmmuSavedCba2r;
        smmu.va[0x1000 / 4 + gSmmuBank] = gSmmuSavedCbar;
        for (unsigned index = 0; index < kContextCount; ++index)
            cb[kContextRegs[index] / 4] = gSavedContext[index];
        barrier();
        if (smmu.va[0x1000 / 4 + gSmmuBank] != gSmmuSavedCbar ||
            smmu.va[0x1800 / 4 + gSmmuBank] != gSmmuSavedCba2r) {
            unmapMmio(smmu);
            return false;
        }
        gSmmuCoherentActive = false;
        gSmmuRestorePending = false;
    }

    unmapMmio(smmu);
    return enable ? gSmmuCoherentActive : true;
}

// Sample once per host entry. A write never resets an attached drive.
// Default 8: post-start SUSPHY + per-attempt early-U3 resume during SS enumeration
// (override via boot-arg tb710fu-otg-usb3=0..8 or sysctl kern.tb710fu_otg_usb3).
static int gUsb3Requested = 8;
static struct sysctl_oid gUsb3Oid;

static int usb3Control(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    int value = __atomic_load_n(&gUsb3Requested, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oid, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > 8) return EINVAL;
    __atomic_store_n(&gUsb3Requested, value, __ATOMIC_RELEASE);
    return 0;
}

static void registerUsb3Control()
{
    uint32_t usb3Arg = 0;
    if (PE_parse_boot_argn("tb710fu-otg-usb3", &usb3Arg, sizeof(usb3Arg)) && usb3Arg <= 8u) {
        __atomic_store_n(&gUsb3Requested, static_cast<int>(usb3Arg), __ATOMIC_RELEASE);
    }
    gUsb3Oid.oid_parent = &sysctl__kern_children;
    gUsb3Oid.oid_number = OID_AUTO;
    gUsb3Oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gUsb3Oid.oid_name = "tb710fu_otg_usb3";
    gUsb3Oid.oid_handler = usb3Control;
    gUsb3Oid.oid_fmt = "I";
    gUsb3Oid.oid_descr = "Next host entry: 0 USB2, 1 SS, 2 invert, 3 PIPE reset, 4 Gen1, 5 combo, 6 sparse control, 7 post-start SUSPHY, 8 guard SS enumeration";
    gUsb3Oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gUsb3Oid);
}

static bool selectPipeClock(volatile uint32_t *qs, bool superspeed)
{
    constexpr uint32_t selection = 1u | (1u << 3);
    constexpr uint32_t disable = 1u << 8;
    const uint32_t wanted = superspeed ? 0u : selection;
    volatile uint32_t &config = qs[0x8 / 4];
    config = config | disable;
    barrier();
    IODelay(100);
    config = (config & ~selection) | wanted;
    barrier();
    IODelay(100);
    config = config & ~disable;
    barrier();
    return (config & (selection | disable)) == wanted;
}

#include "Tb710fuUsb3Phy.h"

// DWC_usb31 1.90a has a separate link register bank at 0xd000.
// Offsets here are relative to the global window at 0xc000.
constexpr unsigned kLinkLfpsRxTim = 0x1010 / 4; // DWC31_LINK_LU3LFPSRXTIM(0)
constexpr unsigned kLinkControl = 0x1024 / 4;
constexpr unsigned kLinkDebug = 0x1050 / 4;
constexpr unsigned kExtraInput = 0x1e4 / 4;
constexpr uint32_t kLfpsU3ExitMask = (0xffu << 16) | 0xffu;
// Qualcomm dwc3_msm: reduce U3 exit LFPS handshake timer (8 us -> ~300 ns: Gen2=6, Gen1=5).
constexpr uint32_t kLfpsU3Exit300ns = (6u << 16) | 5u;
// Qualcomm dwc3_msm host start: schedule control stages in separate microframes.
constexpr uint32_t kSparseControl = 1u << 17; // GUCTL.SPRSCTRLTRANSEN

static bool configureHostLink(volatile uint32_t *g, volatile uint32_t *qs, bool host, bool gen1)
{
    constexpr uint32_t forceUtmi = 1u << 26; // GUCTL1, set by CDC
    constexpr uint32_t disableSS = 1u << 5;  // Qualcomm EXTRA_INP_SS_DISABLE
    constexpr uint32_t forceGen1 = 1u << 10; // LLUCTL
    auto &st = Usb3Phy::state;
    if (!host && !st.linkConfigured) return true;
    volatile uint32_t &clock = g[0x11c / 4], &extra = qs[kExtraInput], &ll = g[kLinkControl];
    volatile uint32_t &lfps = g[kLinkLfpsRxTim];
    const uint32_t c = clock, e = extra, l = ll, t = lfps;
    if (c == UINT32_MAX || e == UINT32_MAX || l == UINT32_MAX || t == UINT32_MAX) return false;
    if (host) {
        st.savedClock = c & forceUtmi;
        st.savedExtra = e & disableSS;
        st.savedGen1 = l & forceGen1;
        st.savedLfpsTim = t & kLfpsU3ExitMask;
        st.linkConfigured = true;
    }
    const uint32_t wantC = (c & ~forceUtmi) | (host ? 0u : st.savedClock);
    const uint32_t wantE = (e & ~disableSS) | (host ? 0u : st.savedExtra);
    const uint32_t wantL = (l & ~forceGen1) | (host && gen1 ? forceGen1 : st.savedGen1);
    const uint32_t wantT = (t & ~kLfpsU3ExitMask) | (host ? kLfpsU3Exit300ns : st.savedLfpsTim);
    // Enter only with PIPE running. Restore CDC's clock request before
    // switching QSCRATCH back to UTMI and shutting down the QMP.
    if (l != wantL) ll = wantL;
    if (t != wantT) lfps = wantT;
    if (c != wantC) clock = wantC;
    if (e != wantE) extra = wantE;
    barrier();
    const uint32_t afterC = clock, afterE = extra, afterL = ll;
    printf("TB710FU OTG: link host=%u clk=%08x->%08x extra=%08x->%08x ll=%08x->%08x lfps=%08x->%08x ltssm=%08x\n",
           host ? 1u : 0u, c, afterC, e, afterE, l, afterL, t, lfps, g[kLinkDebug]);
    return !(((afterC ^ wantC) & forceUtmi) | ((afterE ^ wantE) & disableSS) |
             ((afterL ^ wantL) & forceGen1));
}

bool switchDwc3Role(bool host)
{
    MmioRegion gbl = {}, scratch = {};
    if (!mapMmio(gbl, kDwc3GlobalBase, 0x2000) || !mapMmio(scratch, kQscratchBase & ~0xfffULL, 0x1000)) {
        unmapMmio(gbl);
        unmapMmio(scratch);
        return false;
    }
    volatile uint32_t *qs = scratch.va + ((kQscratchBase & 0xfffULL) / 4);
    const uint32_t gsnpsid = gbl.va[0x120 / 4];
    const uint32_t gver = gbl.va[0x1a0 / 4];
    const uint32_t ip = gsnpsid >> 16;
    const bool needsCoreReset = (ip == 0x5533u) || (ip == 0x3331u && gver < 0x3139302au);

    if (host) {
        // Mask device event interrupt and halt device controller if running
        gbl.va[0x408 / 4] = gbl.va[0x408 / 4] | (1u << 31);
        barrier();
        const uint32_t dctl0 = gbl.va[0x704 / 4] & ~(0xfu << 5);
        if (dctl0 & (1u << 31)) {
            gbl.va[0x704 / 4] = dctl0 & ~(1u << 31);
            barrier();
            for (unsigned i = 0; i < 1000 && !(gbl.va[0x70c / 4] & (1u << 22)); ++i) IODelay(100);
        }

        // Clear device VBUS override bits in QSCRATCH
        qs[0x30 / 4] = qs[0x30 / 4] & ~(1u << 24);
        qs[0x10 / 4] = qs[0x10 / 4] & ~((1u << 20) | (1u << 28));
        barrier();
    }
    const int usb3Mode = host ? __atomic_load_n(&gUsb3Requested, __ATOMIC_ACQUIRE) : 0;
    if (host && usb3Mode > 0) {
        // Clear UX_EXIT_PX (bit 27) and SUSPHY (bit 17) before PHY init per Linux dwc3_ss_phy_setup.
        gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] & ~((1u << 27) | (1u << 17));
        barrier();
        (void)Usb3Phy::start(qs, usb3Mode == 2, usb3Mode == 5);
    }
    if (!host && Usb3Phy::state.suspendAfterStart) {
        // Undo the host setting while PIPE is still selected, before CDC clock recovery.
        gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] & ~(1u << 17);
        barrier();
        printf("TB710FU OTG: SUSPHY exit pipe=%08x\n", gbl.va[0x2c0 / 4]);
    }
    if (Usb3Phy::state.ready && ip == 0x3331u &&
        !configureHostLink(gbl.va, qs, host, usb3Mode == 4)) {
        printf("TB710FU OTG: USB31 link readback failed host=%u\n", host ? 1u : 0u);
        unmapMmio(scratch);
        unmapMmio(gbl);
        return false;
    }
    const bool restoreUtmi = host ? !Usb3Phy::state.ready : Usb3Phy::state.ready;
    if (restoreUtmi && !selectPipeClock(qs, false)) {
        unmapMmio(scratch);
        unmapMmio(gbl);
        return false;
    }

    if (host) {
        if (usb3Mode == 3 && Usb3Phy::state.ready) {
            gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] | (1u << 31);
            barrier();
            IOSleep(10);
            gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] & ~(1u << 31);
            barrier();
            IOSleep(10);
        }
        // Device-side soft reset (DCTL.CSFTRST) + 50 ms PHY domain settle
        gbl.va[0x704 / 4] = (gbl.va[0x704 / 4] & ~((1u << 31) | (0xfu << 5))) | (1u << 30);
        barrier();
        for (unsigned i = 0; i < 250 && (gbl.va[0x704 / 4] & (1u << 30)); ++i) IOSleep(1);
        IOSleep(50);
        if (Usb3Phy::state.linkConfigured) {
            printf("TB710FU OTG: USB31 reset mode=%d dctl=%08x ltssm=%08x hw3=%08x\n",
                   usb3Mode, gbl.va[0x704 / 4], gbl.va[kLinkDebug], gbl.va[0x14c / 4]);
        }
    }

    volatile uint32_t *gctl = gbl.va + (0x110 / 4);
    if (needsCoreReset) {
        *gctl = *gctl | (1u << 11);
        barrier();
        IOSleep(100);
        *gctl = *gctl & ~(1u << 11);
        barrier();
    }

    // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk, clear UX_EXIT_PX + SUSPHY
    gbl.va[0x200 / 4] = gbl.va[0x200 / 4] & ~((1u << 6) | (1u << 8));
    gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] & ~((1u << 27) | (1u << 17));
    barrier();

    auto &phy = Usb3Phy::state;
    if (host) {
        phy.guardEnumeration = usb3Mode == 8 && phy.ready && phy.linkConfigured;
        // Mode 7 tests post-start SUSPHY=1; Mode 8 keeps SUSPHY=0 while host is
        // active so PIPE clock gating never stalls U3->U0 LFPS exit on SCSI/Bulk I/O.
        phy.suspendAfterStart = usb3Mode == 7 && phy.ready && phy.linkConfigured;
    }
    if (host && usb3Mode == 6 && phy.linkConfigured) {
        phy.savedSparse = gbl.va[0x12c / 4] & kSparseControl;
        phy.sparseControl = true;
    }
    if (phy.sparseControl) {
        volatile uint32_t &reg = gbl.va[0x12c / 4];
        const uint32_t old = reg;
        const uint32_t wanted = host ? kSparseControl : phy.savedSparse;
        reg = (old & ~kSparseControl) | wanted;
        barrier();
        const uint32_t actual = reg;
        printf("TB710FU OTG: sparse host=%u guctl=%08x->%08x\n", host ? 1u : 0u, old, actual);
        if (host && !(actual & kSparseControl)) {
            unmapMmio(scratch);
            unmapMmio(gbl);
            return false;
        }
    }

    // Set PRTCAPDIR (1=Host, 2=Device) per mainline Linux dwc3 on SM8650
    // Set GSBUSCFG0[31:16] = 0xbbbb (cacheable AXI reqinfo for dma-coherent Host DMA).
    if (host) {
        *gctl = (*gctl & ~((3u << 12) | (3u << 4))) | (1u << 12);
        barrier();
        gbl.va[0x100 / 4] = (gbl.va[0x100 / 4] & 0x0000ffffu) | 0xbbbb0000u; // GSBUSCFG0: coherent AXI reqinfo
        gbl.va[0x12c / 4] = gbl.va[0x12c / 4] | (1u << 14); // GUCTL: HSTINAUTORETRY
        barrier();
        for (unsigned i = 0; i < 100 && (gbl.va[0x118 / 4] & 3u) != 1u; ++i) IODelay(100);
    } else {
        *gctl = (*gctl & ~(3u << 12)) | (2u << 12);
        barrier();
        for (unsigned poll = 0; poll < 100 && (gbl.va[0x118 / 4] & 3u); ++poll)
            IODelay(100);
    }

    printf("TB710FU OTG: dwc3 role=%s id=%08x ver=%08x gctl=%08x guctl=%08x guctl1=%08x gsts=%08x pipe=%08x u2=%08x qs=%08x/%08x/%08x\n",
           host ? "host" : "device", gsnpsid, gver, *gctl, gbl.va[0x12c / 4], gbl.va[0x11c / 4],
           gbl.va[0x118 / 4], gbl.va[0x2c0 / 4], gbl.va[0x200 / 4],
           qs[0x8 / 4], qs[0x10 / 4], qs[0x30 / 4]);

    const bool switched = ((*gctl >> 12) & 3u) == (host ? 1u : 2u) &&
                          (gbl.va[0x118 / 4] & 3u) == (host ? 1u : 0u);
    unmapMmio(scratch);
    unmapMmio(gbl);
    return switched;
}

// ---------------------------------------------------------------------------
// Runtime AppleUSBXHCI subclass (PAC-verified 427-slot vtable cloning)
// ---------------------------------------------------------------------------
class Tb710fuXhciMetaClass;
static Tb710fuXhciMetaClass *gXhciMeta = nullptr;
static void *gXhciVtable[tb710fu_otg_abi::kXhciSlotCount] __attribute__((aligned(16)));
static bool gXhciVtableReady = false;
static uint32_t gXhciDboff = 0;
static uint32_t gDb1Count = 0;
static uint32_t gSsResetRequests = 0;
static uint32_t gSsResetBefore = 0;
static uint32_t gSsResetWrite = 0;
static uint32_t gSsWriteCount = 0;
static uint32_t gSsWrites[8] = {};
static uint32_t gSsGuard = 0;
static uint32_t gSsBlocked = 0;

// Slot 7: getMetaClass()
static const OSMetaClass *tb710fu_xhci_getMetaClass(const void *)
{
    return reinterpret_cast<const OSMetaClass *>(gXhciMeta);
}

// Slot 292: defaultPowerState() -> always kPowerStateOn (3) while host nub exists
static unsigned long tb710fu_xhci_defaultPowerState(const void *)
{
    return 3ul;
}

// Slot 419: regRead64(uint64_t base, uint32_t offset) -> 2x32-bit low first
static uint64_t tb710fu_xhci_regRead64(void *, uint64_t base, uint32_t offset)
{
    volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(base + offset);
    const uint32_t low = at[0];
    const uint32_t high = at[1];
    return static_cast<uint64_t>(low) | (static_cast<uint64_t>(high) << 32);
}

// Slot 420: regWrite32(uint64_t base, uint32_t offset, uint32_t value)
// Enforce snps,usb2-lpm-disable (clear PORTPMSC1.HLE) and prevent USB2 Port 1 from
// entering U3 suspend (PLS=3) during enumeration.
static void tb710fu_xhci_regWrite32(void *, uint64_t base, uint32_t offset, uint32_t value)
{
    const uint32_t pageOff = static_cast<uint32_t>((base + offset) & 0xfffu);
    if (gXhciDboff != 0u && pageOff == ((gXhciDboff + 4u) & 0xfffu)) {
        __atomic_fetch_add(&gDb1Count, 1u, __ATOMIC_RELAXED);
    }
    if (pageOff == 0x430u) {
        const uint32_t idx = __atomic_fetch_add(&gSsWriteCount, 1u, __ATOMIC_RELAXED);
        if (idx < 8u) __atomic_store_n(&gSsWrites[idx], value, __ATOMIC_RELAXED);
        // A U3 transition preceded the first EP0 doorbell on this port.
        // Suppress only a link-state write to U3 during initial enumeration.
        if ((value & 0x800101f2u) == 0x00010060u &&
            __atomic_load_n(&gSsGuard, __ATOMIC_ACQUIRE)) {
            value &= ~0x000101e0u;
            __atomic_fetch_add(&gSsBlocked, 1u, __ATOMIC_RELAXED);
        }
    }
    if (pageOff == 0x430u && (value & ((1u << 31) | (1u << 4)))) {
        // Capture the first Port 2 reset request without changing the write.
        if (__atomic_fetch_add(&gSsResetRequests, 1u, __ATOMIC_RELAXED) == 0) {
            const uint32_t before = *reinterpret_cast<volatile uint32_t *>(base + offset);
            __atomic_store_n(&gSsResetBefore, before, __ATOMIC_RELAXED);
            __atomic_store_n(&gSsResetWrite, value, __ATOMIC_RELAXED);
        }
    } else if (pageOff == 0x434u) {
        // PORTPMSC2: enforce snps,dis-u1-entry-quirk / snps,dis-u2-entry-quirk (clear U1/U2 timeouts & FLA)
        value &= ~0x0001ffffu;
    } else if (pageOff == 0x424u) {
        // PORTPMSC1: disable USB2 Hardware LPM (HLE bit 3) per SM8650 DTB snps,usb2-lpm-disable
        value &= ~(1u << 3);
    } else if (pageOff == 0x420u) {
        // PORTSC1: block U3 suspend transitions (LWS=1, PLS=3) so transfers run in U0
        if ((value & (1u << 16)) && (((value >> 5) & 0xfu) == 3u)) {
            value &= ~((1u << 16) | (0xfu << 5));
        }
    }
    volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(base + offset);
    *at = value;
    barrier();
}

// Slot 421: regWrite64(uint64_t base, uint32_t offset, uint64_t value) -> hi-lo quirk
static void tb710fu_xhci_regWrite64(void *, uint64_t base, uint32_t offset, uint64_t value)
{
    volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(base + offset);
    at[1] = static_cast<uint32_t>(value >> 32);
    barrier();
    at[0] = static_cast<uint32_t>(value);
    barrier();
}

// Placement-new helper: invokes IOService(const OSMetaClass *) only (AppleUSBHostController
// and AppleUSBXHCI ctors do nothing else except set their vtable pointer).
struct Tb710fuXhciCtorHelper : public IOService {
    explicit Tb710fuXhciCtorHelper(const OSMetaClass *m) : IOService(m) {}
    static void *operator new(size_t, void *p) noexcept { return p; }
};

static constexpr char kXhciBundle[] = "com.apple.driver.usb.AppleUSBXHCI";

static kalloc_type_view_t xhciAllocationType()
{
    auto *collection = static_cast<kernel_mach_header_t *>(PE_get_kc_header(KCKindPrimary));
    if (!collection || collection->magic != MH_MAGIC_64 || collection->filetype != MH_FILESET)
        return nullptr;
    const auto *cursor = reinterpret_cast<const uint8_t *>(collection + 1);
    size_t remaining = collection->sizeofcmds;
    for (uint32_t index = 0; index < collection->ncmds; ++index) {
        if (remaining < sizeof(load_command)) return nullptr;
        const auto *command = reinterpret_cast<const load_command *>(cursor);
        const size_t length = command->cmdsize;
        if (length < sizeof(load_command) || length > remaining || (length & 7u)) return nullptr;
        cursor += length;
        remaining -= length;
        if (command->cmd != LC_FILESET_ENTRY) continue;
        if (length < sizeof(fileset_entry_command)) return nullptr;
        const auto *entry = reinterpret_cast<const fileset_entry_command *>(command);
        const size_t offset = entry->entry_id.offset;
        if (offset < sizeof(*entry) || offset >= length) return nullptr;
        const auto *name = reinterpret_cast<const char *>(entry) + offset;
        if (length - offset < sizeof(kXhciBundle) ||
            memcmp(name, kXhciBundle, sizeof(kXhciBundle)) != 0) continue;
        auto *header = reinterpret_cast<kernel_mach_header_t *>(entry->vmaddr);
        if (!header || header->magic != MH_MAGIC_64) return nullptr;
        const auto *section = getsectbynamefromheader(header, KALLOC_TYPE_SEGMENT, "__kalloc_type");
        if (!section || !section->addr || section->size % sizeof(kalloc_type_view)) return nullptr;
        auto *views = reinterpret_cast<kalloc_type_view_t>(section->addr);
        kalloc_type_view_t match = nullptr;
        for (size_t slot = 0; slot < section->size / sizeof(*views); ++slot) {
            auto *view = &views[slot];
            if (!view->kt_zv.zv_name || strcmp(view->kt_zv.zv_name, "site.AppleUSBXHCI")) continue;
            if (match || kalloc_type_size(view) != tb710fu_otg_abi::kXhciInstanceSize) return nullptr;
            match = view;
        }
        return match;
    }
    return nullptr;
}

class Tb710fuXhciMetaClass : public OSMetaClass {
    kalloc_type_view_t const allocationType;
public:
    Tb710fuXhciMetaClass(const OSMetaClass *superMeta, kalloc_type_view_t type)
        : OSMetaClass("Tb710fuXhci", superMeta, tb710fu_otg_abi::kXhciInstanceSize),
          allocationType(type) {}
    static void *operator new(size_t, void *p) noexcept { return p; }

    OSObject *alloc() const override
    {
        if (!gXhciVtableReady || !allocationType) return nullptr;
        void *mem = OSObject_typed_operator_new(allocationType, tb710fu_otg_abi::kXhciInstanceSize);
        if (!mem) return nullptr;
        bzero(mem, tb710fu_otg_abi::kXhciInstanceSize);
        new (mem) Tb710fuXhciCtorHelper(this);
        void *signedVt = ptrauth_sign_unauthenticated(
            &gXhciVtable[0],
            ptrauth_key_cxx_vtable_pointer,
            ptrauth_blend_discriminator(mem, tb710fu_otg_abi::kXhciVtablePtrDiv));
        *reinterpret_cast<void **>(mem) = signedVt;
        instanceConstructed();
        printf("TB710FU OTG: xhci constructed instances=%u\n", getInstanceCount());
        return reinterpret_cast<OSObject *>(mem);
    }
};

static bool buildXhciVtable(const OSMetaClass *appleXhciMeta)
{
    using namespace tb710fu_otg_abi;
    if (!appleXhciMeta) return false;
    if (appleXhciMeta->getClassSize() != kXhciInstanceSize) {
        printf("TB710FU OTG: AppleUSBXHCI size mismatch got=0x%x want=0x%x\n",
               appleXhciMeta->getClassSize(), kXhciInstanceSize);
        return false;
    }

    const intptr_t origAddr = reinterpret_cast<intptr_t>(appleXhciMeta) + kXhciVtableDelta;
    void *const *origVtable = reinterpret_cast<void *const *>(origAddr);

    // Self-check: verify slot 2 (OSObject::release(int)) authenticates cleanly against our own IOService vtable!
    IOService *plat = IOService::getPlatform();
    void *platVtRaw = *reinterpret_cast<void **>(plat);
    void **ioSvcVtable = reinterpret_cast<void **>(
        ptrauth_auth_data(platVtRaw,
                          ptrauth_key_cxx_vtable_pointer,
                          ptrauth_blend_discriminator(plat, kXhciVtablePtrDiv)));
    void *expectRelease = ptrauth_auth_function(
        ioSvcVtable[kSlotReleaseInt],
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(&ioSvcVtable[kSlotReleaseInt], kXhciSlotDiversity[kSlotReleaseInt]));
    void *gotRelease = ptrauth_auth_function(
        const_cast<void *>(origVtable[kSlotReleaseInt]),
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(const_cast<void *>(static_cast<const void *>(&origVtable[kSlotReleaseInt])),
                                    kXhciSlotDiversity[kSlotReleaseInt]));
    if (expectRelease != gotRelease) {
        printf("TB710FU OTG: vtable self-check failed expect=%p got=%p\n", expectRelease, gotRelease);
        return false;
    }

    // Re-sign all 427 slots into gXhciVtable
    for (uint32_t i = 0; i < kXhciSlotCount; ++i) {
        const uint16_t div = kXhciSlotDiversity[i];
        void *src = const_cast<void *>(origVtable[i]);
        if (!src) {
            gXhciVtable[i] = nullptr;
            continue;
        }
        gXhciVtable[i] = ptrauth_auth_and_resign(
            src,
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator(const_cast<void *>(static_cast<const void *>(&origVtable[i])), div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator(&gXhciVtable[i], div));
    }

    // Override slots 7, 292, 419, 420, 421
    auto installOverride = [](uint32_t slot, void *fn) {
        const uint16_t div = kXhciSlotDiversity[slot];
        gXhciVtable[slot] = ptrauth_auth_and_resign(
            fn,
            ptrauth_key_function_pointer,
            0,
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator(&gXhciVtable[slot], div));
    };
    installOverride(kSlotGetMetaClass, reinterpret_cast<void *>(&tb710fu_xhci_getMetaClass));
    installOverride(kSlotDefaultPowerState, reinterpret_cast<void *>(&tb710fu_xhci_defaultPowerState));
    installOverride(kSlotRegRead64, reinterpret_cast<void *>(&tb710fu_xhci_regRead64));
    installOverride(420u, reinterpret_cast<void *>(&tb710fu_xhci_regWrite32));
    installOverride(kSlotRegWrite64, reinterpret_cast<void *>(&tb710fu_xhci_regWrite64));

    gXhciVtableReady = true;
    printf("TB710FU OTG: cloned AppleUSBXHCI vtable (427 slots verified, 5 overrides installed)\n");
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// USB Host Nub (device memory [0x0a600000, 0x8000) + GIC SPI 165)
// ---------------------------------------------------------------------------
static volatile uint32_t gOtgIrqCount = 0;
static volatile uint32_t gSecondaryKicks = 0;
static IOSimpleLock *gOtgIrqLock = nullptr;
constexpr unsigned kXhciIrCount = 3;
constexpr uint32_t kImanPendingEnabled = 3u;
constexpr unsigned kGicBank = kUsbIrq / 32u;
constexpr uint32_t kGicBit = 1u << (kUsbIrq % 32u);
constexpr unsigned kGicIspendr = 0x200u / 4u + kGicBank;
constexpr unsigned kGicIcpendr = 0x280u / 4u + kGicBank;
constexpr unsigned kGicIsactiver = 0x300u / 4u + kGicBank;

class Tb710fuUsbHostNub : public IOService {
    OSDeclareDefaultStructors(Tb710fuUsbHostNub)
    struct Source {
        IOInterruptAction handler;
        OSObject *target;
        void *refCon;
        uint32_t delivered;
        bool running;
    };
    static Tb710fuUsbHostNub *gActive;
    static bool gSpiAttached;
    static bool gSpiMasked;
    Source sources[kXhciIrCount] = {};
    uint32_t enabledMask = 0;
    const volatile uint32_t *runtime = nullptr;
    const volatile uint32_t *opRegs = nullptr;
    volatile uint32_t *gicDist = nullptr;
    bool softPending = false;

    // IOFilterInterruptEventSource masks its logical source until its work loop
    // drains that ring. Keep the physical line available to enabled siblings, but
    // mask it if hardware IMAN[0] is actively asserting SPI 165 while source 0 is disabled.
    static void updateSpiMask()
    {
        const bool iman0Blocked = gActive && gActive->runtime &&
                                  !(gActive->enabledMask & 1u) &&
                                  (gActive->runtime[8u] & kImanPendingEnabled) == kImanPendingEnabled;
        const bool masked = !gActive || !gActive->enabledMask || iman0Blocked;
        if (gSpiAttached && masked != gSpiMasked && !armcpu_spi_mask(kUsbIrq, masked)) {
            gSpiMasked = masked;
        }
    }

    // Must be called with gOtgIrqLock held and interrupts disabled.
    bool pendSecondaryLocked()
    {
        if (!gicDist || !runtime || gSpiMasked) return false;
        for (unsigned i = 1; i < kXhciIrCount; ++i) {
            if ((enabledMask & (1u << i)) && !sources[i].running &&
                (runtime[8u * (i + 1u)] & kImanPendingEnabled) == kImanPendingEnabled) {
                if (!((gicDist[kGicIspendr] | gicDist[kGicIsactiver]) & kGicBit)) {
                    softPending = true;
                    gicDist[kGicIspendr] = kGicBit;
                    barrier();
                    __atomic_fetch_add(&gSecondaryKicks, 1u, __ATOMIC_RELAXED);
                    return true;
                }
                break;
            }
        }
        return false;
    }

    static void spiIsr(void *)
    {
        __atomic_fetch_add(&gOtgIrqCount, 1u, __ATOMIC_RELAXED);
        auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        Tb710fuUsbHostNub *nub = gActive;
        if (nub && nub->gicDist && nub->softPending) {
            // Clear GICD_ISPENDR software-pending latch on this level-sensitive SPI
            // so EOIR does not immediately re-fire spiIsr in an infinite storm.
            nub->gicDist[kGicIcpendr] = kGicBit;
            barrier();
            nub->softPending = false;
        }
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);

        bool dispatched = false;
        for (unsigned i = 0; i < kXhciIrCount; ++i) {
            state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
            nub = gActive;
            if (nub && nub->runtime && (nub->enabledMask & (1u << i)) &&
                (nub->runtime[8u * (i + 1u)] & kImanPendingEnabled) == kImanPendingEnabled) {
                Source &entry = nub->sources[i];
                const IOInterruptAction handler = entry.handler;
                OSObject *target = entry.target;
                void *refCon = entry.refCon;
                entry.running = true;
                ++entry.delivered;
                dispatched = true;
                IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
                handler(target, refCon, nub, static_cast<int>(i));
                state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
                entry.running = false;
            }
            IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        }

        state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        if (!dispatched) updateSpiMask();
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
    }

    void drain(unsigned index)
    {
        for (;;) {
            const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
            const bool running = sources[index].running;
            IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
            if (!running) return;
            IOSleep(1);
        }
    }

    IOReturn setSourceEnabled(int source, bool enabled)
    {
        if (static_cast<unsigned>(source) >= kXhciIrCount) return kIOReturnBadArgument;
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        if (enabled && sources[source].handler) {
            enabledMask |= 1u << source;
        } else {
            enabledMask &= ~(1u << source);
        }
        updateSpiMask();
        // Zero-latency chaining: if a secondary interrupter already has another event
        // pending when IOKit re-enables it after WorkLoop drain, kick immediately.
        if (enabled && this == gActive) {
            (void)pendSecondaryLocked();
        }
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        return kIOReturnSuccess;
    }

public:
    static void route(Tb710fuUsbHostNub *nub,
                      const volatile uint32_t *rtRegs = nullptr,
                      const volatile uint32_t *op = nullptr,
                      volatile uint32_t *gic = nullptr)
    {
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        Tb710fuUsbHostNub *old = gActive;
        if (old && !nub && old->gicDist && old->softPending) {
            old->gicDist[kGicIcpendr] = kGicBit;
            barrier();
            old->softPending = false;
        }
        if (nub) {
            nub->runtime = rtRegs;
            nub->opRegs = op;
            nub->gicDist = gic;
            nub->softPending = false;
        }
        gActive = nub;
        updateSpiMask();
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        if (old && !nub) {
            for (unsigned i = 0; i < kXhciIrCount; ++i) old->drain(i);
            const auto st2 = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
            old->enabledMask = 0;
            for (auto &source : old->sources) source = {};
            old->runtime = nullptr;
            old->opRegs = nullptr;
            old->gicDist = nullptr;
            IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, st2);
        }
    }

    static bool pollSecondary()
    {
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        Tb710fuUsbHostNub *nub = gActive;
        bool connected = false;
        if (nub && nub->opRegs) {
            connected = ((nub->opRegs[0x400u / 4u] | nub->opRegs[0x410u / 4u]) & 1u) != 0;
            if (connected) {
                (void)nub->pendSecondaryLocked();
            }
        }
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        return connected;
    }

    IOReturn getInterruptType(int source, int *interruptType) override
    {
        if (static_cast<unsigned>(source) >= kXhciIrCount || !interruptType) return kIOReturnBadArgument;
        *interruptType = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *t, IOInterruptAction h, void *r) override
    {
        if (static_cast<unsigned>(source) >= kXhciIrCount || !h || !runtime) return kIOReturnBadArgument;
        if (!gSpiAttached) {
            if (!armcpu_spi_attach || !armcpu_spi_mask) return kIOReturnUnsupported;
            uint32_t flags = 0;
            uint64_t token = 0;
            const int rc = armcpu_spi_attach(kUsbIrq, false, &Tb710fuUsbHostNub::spiIsr, nullptr, &flags, &token);
            if (rc != 0) return kIOReturnError;
            const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
            gSpiAttached = true;
            updateSpiMask();
            IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        }
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        Source &entry = sources[source];
        entry.target = t;
        entry.refCon = r;
        entry.handler = h;
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        return kIOReturnSuccess;
    }

    IOReturn unregisterInterrupt(int source) override
    {
        if (static_cast<unsigned>(source) >= kXhciIrCount) return kIOReturnBadArgument;
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        enabledMask &= ~(1u << source);
        sources[source].handler = nullptr;
        updateSpiMask();
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        drain(static_cast<unsigned>(source));
        printf("TB710FU OTG: interrupt %d unregistered\n", source);
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override
    {
        return setSourceEnabled(source, true);
    }

    IOReturn disableInterrupt(int source) override
    {
        return setSourceEnabled(source, false);
    }

    void snapshotInterrupts(uint32_t (&delivered)[kXhciIrCount], uint32_t &enabled)
    {
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        enabled = enabledMask;
        for (unsigned i = 0; i < kXhciIrCount; ++i) delivered[i] = sources[i].delivered;
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
    }
};
OSDefineMetaClassAndStructors(Tb710fuUsbHostNub, IOService)
Tb710fuUsbHostNub *Tb710fuUsbHostNub::gActive = nullptr;
bool Tb710fuUsbHostNub::gSpiAttached = false;
bool Tb710fuUsbHostNub::gSpiMasked = false;

// ---------------------------------------------------------------------------
// IORegistry Status Service (visible via `ioreg -r -c Tb710fuOtgStatus`)
// ---------------------------------------------------------------------------
class Tb710fuOtgStatus : public IOService {
    OSDeclareDefaultStructors(Tb710fuOtgStatus)
public:
    void publishState(int mode, int role, int stage, uint32_t ucsiStatus,
                      uint32_t usbcmd, uint32_t usbsts, uint32_t portsc1, uint32_t portsc2,
                      uint32_t devCount, uint32_t lastVidPid,
                      const uint32_t (&irqDelivered)[kXhciIrCount], uint32_t irqEnabledMask)
    {
        setProperty("Tb710fuOtgMode", static_cast<uint64_t>(mode), 32);
        setProperty("Tb710fuOtgRole", role == kRoleHost ? "host" :
                    role == kRoleDevice ? "device" : "blocked");
        setProperty("Tb710fuOtgStage", static_cast<uint64_t>(stage), 32);
        setProperty("Tb710fuOtgUcsiStatus", static_cast<uint64_t>(ucsiStatus), 32);
        setProperty("Tb710fuOtgXhciUsbcmd", static_cast<uint64_t>(usbcmd), 32);
        setProperty("Tb710fuOtgXhciUsbsts", static_cast<uint64_t>(usbsts), 32);
        setProperty("Tb710fuOtgXhciPortsc1", static_cast<uint64_t>(portsc1), 32);
        setProperty("Tb710fuOtgXhciPortsc2", static_cast<uint64_t>(portsc2), 32);
        setProperty("Tb710fuOtgDevices", static_cast<uint64_t>(devCount), 32);
        setProperty("Tb710fuOtgUsb3PhyReady", Usb3Phy::state.ready);
        setProperty("Tb710fuOtgUsb3Reverse", Usb3Phy::state.reverse);
        setProperty("Tb710fuOtgUsb3ResetRequests", static_cast<uint64_t>(__atomic_load_n(&gSsResetRequests, __ATOMIC_RELAXED)), 32);
        setProperty("Tb710fuOtgUsb3ResetBefore", static_cast<uint64_t>(__atomic_load_n(&gSsResetBefore, __ATOMIC_RELAXED)), 32);
        setProperty("Tb710fuOtgUsb3ResetWrite", static_cast<uint64_t>(__atomic_load_n(&gSsResetWrite, __ATOMIC_RELAXED)), 32);
        setProperty("Tb710fuOtgLastVidPid", static_cast<uint64_t>(lastVidPid), 32);
        setProperty("Tb710fuOtgIrqCount", static_cast<uint64_t>(__atomic_load_n(&gOtgIrqCount, __ATOMIC_RELAXED)), 32);
        setProperty("Tb710fuOtgSecondaryKicks", static_cast<uint64_t>(__atomic_load_n(&gSecondaryKicks, __ATOMIC_RELAXED)), 32);
        setProperty("Tb710fuOtgDb1Count", static_cast<uint64_t>(__atomic_load_n(&gDb1Count, __ATOMIC_RELAXED)), 32);
        uint32_t irqStats[kXhciIrCount + 1u] = { irqDelivered[0], irqDelivered[1], irqDelivered[2], irqEnabledMask };
        if (OSData *d = OSData::withBytes(irqStats, sizeof(irqStats))) {
            setProperty("Tb710fuOtgIrqStats", d);
            d->release();
        }
    }
};
OSDefineMetaClassAndStructors(Tb710fuOtgStatus, IOService)

namespace {

// ---------------------------------------------------------------------------
// Role Manager & Dedicated Secondary-Interrupter Threads
// ---------------------------------------------------------------------------
static uint32_t gOtgMode = 0;
static IOLock *gRoleLock = nullptr;
static int gRoleWanted = kRoleDevice;
static int gRoleApplied = kRoleDevice;
// Only valid UCSI reports set this, under gRoleLock. A missing report or a
// peripheral that has not enumerated yet is not a cable disconnect.
static bool gCableDetached = false;
static int gOtgStage = 0;
static uint32_t gLastUcsiStatus = 0;
static Tb710fuUsbHostNub *gHostNub = nullptr;
static IOService *gHostCtrl = nullptr;
static Tb710fuOtgStatus *gStatusSvc = nullptr;
static MmioRegion gXhciRegs = {};
static MmioRegion gGicDist = {};

static void pinUsbPortsOn()
{
    static const char *const kPortClasses[2] = { "AppleUSB20XHCIPort", "AppleUSB30XHCIPort" };
    for (unsigned c = 0; c < 2; ++c) {
        OSDictionary *match = IOService::serviceMatching(kPortClasses[c]);
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        while (OSObject *obj = it ? it->getNextObject() : nullptr) {
            if (IOService *port = OSDynamicCast(IOService, obj)) {
                (void)port->setIdleTimerPeriod(0);
                if (port->getPowerState() != 3ul) {
                    (void)port->changePowerStateTo(3);
                    (void)port->changePowerStateToPriv(3);
                }
            }
        }
        OSSafeReleaseNULL(it);
        OSSafeReleaseNULL(match);
    }
}

static void updateHostTelemetry()
{
    uint32_t usbcmd = 0, usbsts = 0, p1 = 0, p2 = 0, devCount = 0, lastVidPid = 0;
    uint32_t irqDelivered[kXhciIrCount] = {};
    uint32_t irqEnabledMask = 0;
    if (gRoleApplied == kRoleHost && gXhciRegs.va) {
        const uint32_t capLen = gXhciRegs.va[0] & 0xffu;
        const volatile uint32_t *op = gXhciRegs.va + (capLen / 4u);
        usbcmd = op[0];
        usbsts = op[1];
        p1 = op[0x400 / 4];
        p2 = op[0x410 / 4];
        if (gHostNub) gHostNub->snapshotInterrupts(irqDelivered, irqEnabledMask);

        OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        while (OSObject *obj = it ? it->getNextObject() : nullptr) {
            ++devCount;
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, obj);
            OSNumber *vid = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
            OSNumber *pid = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
            if (vid && pid) {
                lastVidPid = (vid->unsigned32BitValue() << 16) | (pid->unsigned32BitValue() & 0xffffu);
            }
        }
        OSSafeReleaseNULL(it);
        OSSafeReleaseNULL(match);
    }
    if (gStatusSvc) {
        gStatusSvc->publishState(static_cast<int>(gOtgMode), gRoleApplied, gOtgStage,
                                 __atomic_load_n(&gLastUcsiStatus, __ATOMIC_ACQUIRE),
                                 usbcmd, usbsts, p1, p2, devCount, lastVidPid,
                                 irqDelivered, irqEnabledMask);
    }
}

static void secondaryIrqWorker(void *, wait_result_t)
{
    for (;;) {
        const bool connected = Tb710fuUsbHostNub::pollSecondary();
        if (connected) {
            // 1 ms cadence while a USB peripheral is attached: ~0.01% CPU, <= 1 ms mouse latency
            // and 0 ms back-to-back chaining via setSourceEnabled() for U-disk Bulk transfers.
            IOSleep(1);
        } else {
            IOSleep(50);
        }
    }
}

static bool hostNubIdle()
{
    return !gHostNub->isInactive() && !gHostNub->getClient() && !gHostNub->isOpen();
}

static bool prepareHostNub()
{
    if (gHostNub) {
        if (!hostNubIdle()) return false;
        printf("TB710FU OTG: reusing usb-host0\n");
        return true;
    }

    Tb710fuUsbHostNub *nub = OSTypeAlloc(Tb710fuUsbHostNub);
    IODeviceMemory *range = IODeviceMemory::withRange(kDwc3Base, 0x8000);
    const OSObject *rangeObj = range;
    OSArray *ranges = rangeObj ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    if (nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (nub->attach(IOService::getPlatform())) {
            gHostNub = nub;
            nub->registerService();
            printf("TB710FU OTG: registered persistent usb-host0\n");
        }
    }
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(zero);
    if (!gHostNub) OSSafeReleaseNULL(nub);
    return gHostNub != nullptr;
}

static bool haltXhci(volatile uint32_t *op);

static int restoreDevice(bool restoreRepeater, bool restoreController)
{
    unmapMmio(gGicDist);
    if (restoreRepeater && !repeaterSetHostMode(false)) return -34;
    if (restoreController && !switchDwc3Role(false)) return -35;
    if (Usb3Phy::state.ready) Usb3Phy::stop();
    if (gSmmuRestorePending && !ensureSmmuCoherent(false)) return -36;
    printf("TB710FU OTG: CDC mapping restored bank=%u cbar=%08x sctlr=%08x\n",
           gSmmuBank, gSmmuSavedCbar, gSmmuSavedSctlr);
    if (tb710fu_cdc_reclaim_from_host) tb710fu_cdc_reclaim_from_host();
    return 5;
}

static OtgRole hostStartFailed(int failure, bool restoreRepeater, bool restoreController)
{
    const int restored = restoreDevice(restoreRepeater, restoreController);
    printf("TB710FU OTG: host start failed stage=%d restore=%d\n", failure, restored);
    gOtgStage = restored == 5 ? failure : restored;
    return restored == 5 ? kRoleDevice : kRoleBlocked;
}

static OtgRole enterHostMode()
{
    gOtgStage = 10;
    if (!gXhciVtableReady || !gXhciMeta) {
        gOtgStage = -10;
        printf("TB710FU OTG: AppleUSBXHCI runtime subclass not ready\n");
        return kRoleDevice;
    }

    if (gHostNub && !hostNubIdle()) {
        gOtgStage = -37;
        printf("TB710FU OTG: usb-host0 unavailable, keeping CDC\n");
        return kRoleDevice;
    }

    // Wait for CDC hardware bring-up if CDC is active
    if (tb710fu_cdc_hw_ready) {
        for (unsigned i = 0; i < 100 && !tb710fu_cdc_hw_ready(); ++i) {
            IOSleep(50);
        }
    }

    // Yield CDC device driver cleanly
    if (tb710fu_cdc_yield_to_host) {
        const int yielded = tb710fu_cdc_yield_to_host();
        printf("TB710FU OTG: cdc yield=%d\n", yielded);
        if (!yielded) {
            if (tb710fu_cdc_reclaim_from_host) tb710fu_cdc_reclaim_from_host();
            gOtgStage = -12;
            return kRoleDevice;
        }
    }
    gOtgStage = 11;

    // Coherent Stage-1 WB-ISH SMMU map for SID 0x40
    if (!ensureSmmuCoherent(true)) {
        return hostStartFailed(-11, false, false);
    }
    gOtgStage = 12;

    // PM8550B eUSB2 repeater -> Host mode
    if (!repeaterSetHostMode(true)) {
        return hostStartFailed(-14, true, false);
    }
    gOtgStage = 13;

    // DWC3 core soft reset + Host mode
    if (!switchDwc3Role(true)) {
        return hostStartFailed(-13, true, true);
    }
    gOtgStage = 14;

    if (!gXhciRegs.va) {
        mapMmio(gXhciRegs, kDwc3Base, 0x4000);
    }
    if (!gGicDist.va) {
        mapMmio(gGicDist, kGicDistributor, 0x1000);
    }
    const uint32_t capLen = gXhciRegs.va ? (gXhciRegs.va[0] & 0xffu) : 0u;
    const uint32_t runtimeOffset = gXhciRegs.va ? (gXhciRegs.va[0x18 / 4] & ~0x1fu) : 0u;
    if (gXhciRegs.va) gXhciDboff = gXhciRegs.va[0x14 / 4] & ~3u;

    bool started = false;

    if (gGicDist.va && capLen >= 0x20u && !(capLen & 3u) &&
        runtimeOffset && runtimeOffset <= 0x4000u - 0x20u * (kXhciIrCount + 1u) &&
        prepareHostNub()) {
        __atomic_store_n(&gSsResetRequests, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&gSsResetBefore, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&gSsResetWrite, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&gSsWriteCount, 0u, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < 8u; ++i) __atomic_store_n(&gSsWrites[i], 0u, __ATOMIC_RELAXED);
        const volatile uint32_t *preOp = gXhciRegs.va + capLen / 4u;
        printf("TB710FU OTG: pre-xhci ports=%08x/%08x cmd=%08x sts=%08x\n",
               preOp[0x400 / 4], preOp[0x410 / 4], preOp[0], preOp[1]);
        Tb710fuUsbHostNub::route(gHostNub, gXhciRegs.va + runtimeOffset / 4u,
                                 gXhciRegs.va + capLen / 4u, gGicDist.va);
        OSObject *object = gXhciMeta->alloc();
        IOService *host = OSDynamicCast(IOService, object);
        if (host && host->init() && host->attach(gHostNub)) {
            started = host->start(gHostNub);
            if (!started) {
                host->detach(gHostNub);
            } else {
                gHostCtrl = host;
            }
        }
        if (!started) {
            Tb710fuUsbHostNub::route(nullptr);
            if (!hostNubIdle() || !haltXhci(gXhciRegs.va + capLen / 4u)) {
                gHostCtrl = host;
                if (!host) OSSafeReleaseNULL(object);
                gOtgStage = -33;
                printf("TB710FU OTG: failed host still busy, blocking handoff\n");
                return kRoleBlocked;
            }
            OSSafeReleaseNULL(object);
        }
    }

    if (started) {
        __atomic_store_n(&gSecondaryKicks, 0u, __ATOMIC_RELAXED);
        gOtgStage = 20;
        // Re-verify DWC3 global/PHY registers after AppleUSBXHCI's USBCMD.HCRST:
        // HCRST can reset GUSB3PIPECTL/GUSB2PHYCFG/GSBUSCFG0/GUCTL back to defaults.
        MmioRegion gbl = {}, scratch = {};
        if (mapMmio(gbl, kDwc3GlobalBase, 0x2000) && mapMmio(scratch, kQscratchBase & ~0xfffULL, 0x1000)) {
            volatile uint32_t *qs = scratch.va + ((kQscratchBase & 0xfffULL) / 4);
            const uint32_t pipeBefore = gbl.va[0x2c0 / 4];
            const uint32_t u2Before = gbl.va[0x200 / 4];
            const uint32_t gctlBefore = gbl.va[0x110 / 4];
            const uint32_t gsbusBefore = gbl.va[0x100 / 4];
            const uint32_t guctlBefore = gbl.va[0x12c / 4];
            gbl.va[0x200 / 4] = u2Before & ~((1u << 6) | (1u << 8));
            // Keep SUSPHY clear unless mode 7 explicitly tests post-start SUSPHY,
            // and re-apply LU3LFPSRXTIM (300 ns U3 exit handshake) after HCRST.
            const uint32_t suspend = Usb3Phy::state.suspendAfterStart ? (1u << 17) : 0u;
            gbl.va[0x2c0 / 4] = (pipeBefore & ~((1u << 27) | (1u << 17))) | suspend;
            if (Usb3Phy::state.linkConfigured) {
                gbl.va[kLinkLfpsRxTim] = (gbl.va[kLinkLfpsRxTim] & ~kLfpsU3ExitMask) | kLfpsU3Exit300ns;
            }
            gbl.va[0x100 / 4] = (gsbusBefore & 0x0000ffffu) | 0xbbbb0000u;
            gbl.va[0x12c / 4] = guctlBefore | (1u << 14) |
                (Usb3Phy::state.sparseControl ? kSparseControl : 0u);
            barrier();
            if (Usb3Phy::state.sparseControl)
                printf("TB710FU OTG: sparse post-xhci guctl=%08x\n", gbl.va[0x12c / 4]);
            volatile uint32_t *op = gXhciRegs.va + capLen / 4u;
            if (Usb3Phy::state.linkConfigured) {
                // Clear U1/U2 LPM timeouts on SS Port 2 per SM8650 snps,dis-u1/u2-entry-quirk.
                op[0x414 / 4] = op[0x414 / 4] & ~0x0001ffffu;
                barrier();
            }
            const uint32_t p1a = op[0x400 / 4], p2a = op[0x410 / 4];
            if (Usb3Phy::state.linkConfigured) {
                // Sample the controller's own LTSSM during port power-up.
                // Never echo PORTSC.PR/PED or issue a second reset behind xHCI.
                const uint32_t first = gbl.va[kLinkDebug];
                uint32_t states = 1u << ((first >> 22) & 15u), delta = 0;
                uint32_t portStates = 1u << ((p2a >> 5) & 15u), events = 0;
                for (unsigned i = 0; i < 100; ++i) {
                    if (i < 50) IODelay(50); else IOSleep(1);
                    const uint32_t link = gbl.va[kLinkDebug], port = op[0x410 / 4];
                    states |= 1u << ((link >> 22) & 15u);
                    delta |= link ^ first;
                    portStates |= 1u << ((port >> 5) & 15u);
                    events |= port & 0x00fe0013u;
                }
                printf("TB710FU OTG: USB31 ltssm=%08x->%08x changed=%08x ls=%04x pls=%04x evt=%08x pcs=%08x pwr=%08x clk=%08x extra=%08x ll=%08x\n",
                       first, gbl.va[kLinkDebug], delta, states, portStates, events,
                       Usb3Phy::read(Usb3Phy::state.phy, Usb3Phy::kPcsStatus), qs[0x58 / 4],
                       gbl.va[0x11c / 4], qs[kExtraInput], gbl.va[kLinkControl]);
            } else {
                IOSleep(50);
            }
            const uint32_t p2b = op[0x410 / 4];
            printf("TB710FU OTG: post-xhci pipe=%08x->%08x u2=%08x->%08x gctl=%08x gsbus=%08x guctl=%08x qs=%08x ports=%08x/%08x->%08x/%08x\n",
                   pipeBefore, gbl.va[0x2c0 / 4], u2Before, gbl.va[0x200 / 4],
                   gctlBefore, gsbusBefore, guctlBefore, qs[0x8 / 4],
                   p1a, p2a, op[0x400 / 4], p2b);
        }
        unmapMmio(scratch);
        unmapMmio(gbl);
        pinUsbPortsOn();
        printf("TB710FU OTG: AppleUSBXHCI host controller STARTED on usb-host0!\n");
        return kRoleHost;
    }
    return hostStartFailed(-20, true, true);
}

static bool waitForPortDisconnect(volatile uint32_t *op)
{
    constexpr uint32_t connectedOrReset = 1u | (1u << 4) | (1u << 31);
    unsigned quiet = 0;
    for (unsigned poll = 0; poll < 150; ++poll) {
        const uint32_t usb2 = op[0x400 / 4];
        const uint32_t usb3 = op[0x410 / 4];
        if ((usb2 & connectedOrReset) || (usb3 & 1u)) quiet = 0;
        else if (++quiet >= 11) return true;
        IOSleep(10);
    }
    return false;
}

static bool haltXhci(volatile uint32_t *op)
{
    constexpr uint32_t runAndInterrupts = 1u | (1u << 2) | (1u << 3) | (1u << 10);
    constexpr uint32_t reset = 1u << 1;
    constexpr uint32_t notReady = 1u << 11;
    const uint32_t command = op[0];
    if (command == 0xffffffffu || (command & reset) || (op[1] & notReady)) return false;
    op[0] = command & ~runAndInterrupts;
    barrier();
    for (unsigned poll = 0; poll < 100; ++poll) {
        const uint32_t status = op[1];
        if ((status & (notReady | 1u)) == 1u && !(op[0] & (reset | runAndInterrupts)))
            return true;
        IOSleep(1);
    }
    return false;
}

static bool terminateAndWaitForDetach(IOService *service, const char *label)
{
    printf("TB710FU OTG: %s terminate begin busy=%u\n", label,
           static_cast<unsigned>(service->getBusyState()));
    if (!service->isInactive() && !service->terminate()) {
        printf("TB710FU OTG: %s termination rejected\n", label);
        return false;
    }
    printf("TB710FU OTG: %s termination requested\n", label);
    for (unsigned poll = 0; poll < 500; ++poll) {
        if (service->isInactive() && !service->getBusyState() && !service->getProvider()) {
            printf("TB710FU OTG: %s detached\n", label);
            return true;
        }
        IOSleep(10);
    }
    printf("TB710FU OTG: %s detach timeout inactive=%d busy=%u attached=%d\n",
           label, service->isInactive(), static_cast<unsigned>(service->getBusyState()),
           service->getProvider() != nullptr);
    return false;
}

static int leaveHostMode()
{
    if (!gHostNub || !gHostCtrl || !gXhciRegs.va) return -30;
    const unsigned capLen = gXhciRegs.va[0] & 0xffu;
    if (capLen < 0x20 || (capLen & 3u)) return -30;
    volatile uint32_t *op = gXhciRegs.va + capLen / 4;
    printf("TB710FU OTG: leave begin cmd=%08x sts=%08x ports=%08x/%08x\n",
           op[0], op[1], op[0x400 / 4], op[0x410 / 4]);
    const bool disconnected = waitForPortDisconnect(op);
    IOLockLock(gRoleLock);
    const bool stillWanted = gRoleWanted == kRoleDevice;
    IOLockUnlock(gRoleLock);
    if (!stillWanted) return 20;
    if (!disconnected) return -31;
    if (!terminateAndWaitForDetach(gHostCtrl, "xhci")) return -32;
    Tb710fuUsbHostNub::route(nullptr);
    printf("TB710FU OTG: IRQ route drained\n");
    if (!hostNubIdle()) return -37;
    printf("TB710FU OTG: usb-host0 idle, halting xhci\n");
    const bool halted = haltXhci(op);
    printf("TB710FU OTG: host detached halt=%u cmd=%08x sts=%08x\n",
           halted ? 1u : 0u, op[0], op[1]);
    if (!halted) return -33;
    printf("TB710FU OTG: xhci releasing instances=%u refs=%d\n",
           gXhciMeta->getInstanceCount(), gHostCtrl->getRetainCount());
    IOSleep(250);
    OSSafeReleaseNULL(gHostCtrl);
    printf("TB710FU OTG: xhci released, usb-host0 retained instances=%u\n",
           gXhciMeta->getInstanceCount());
    IOSleep(250);
    return restoreDevice(true, true);
}

// Keep the USB2 hot-swap path. A running QMP, however, has latched a specific
// Type-C lane selection. Release it during a confirmed idle interval so the
// next attachment goes through orientation() before PHY start.
static bool idleSuperSpeedHost(bool detached, uint32_t p1, uint32_t p2)
{
    constexpr uint32_t busy = 1u | (1u << 4) | (1u << 31); // CCS, PR, WPR
    // Both v8 and v9 report 0x0e0002b0 (RxDetect with PR) on the
    // disconnected SS companion. Require UCSI unplug and CCS=PED=0.
    const bool emptyRxDetect = (p2 & 0x800001e3u) == (5u << 5);
    return detached && !(p1 & (busy | 2u)) && emptyRxDetect;
}

// v19 hardware: U3 entry before the first EP0 doorbell bypasses regWrite32
// (guard writes=0). Request U0 if we observe a suspended, enabled SS port.
// Carry forward only PP/PIC/wake enables, never PED, resets or W1C flags.
static bool resumeEarlySs(volatile uint32_t *port)
{
    const uint32_t live = *port;
    if ((live & 0x800003fbu) != 0x263u) return false;
    *port = (live & 0x0e00c200u) | (1u << 16);
    barrier();
    return true;
}

// Mode 8 enumeration window, in ~1 ms worker ticks. AppleUSBHostPort retries a
// failed SS attempt roughly every 1.4 s (v18: 8 attempts), so cover all of them.
static constexpr uint32_t kSsEnumTraceTicks = 500;
static constexpr uint32_t kSsEnumBudgetTicks = 15000;
// A failed attempt rings slot 1 once; a successful one >= 10 times (v19).
static constexpr uint32_t kSsEnumDoneDb = 4;
static constexpr uint32_t kSsMaxResumes = 16;
static constexpr uint32_t kSsResumeGapTicks = 20;

static void otgWorker(void *, wait_result_t)
{
    if (gOtgMode == 2) {
        // Force host mode after short settle so boot & Wi-Fi come up cleanly first
        IOSleep(8000);
        IOLockLock(gRoleLock);
        gRoleWanted = kRoleHost;
        IOLockUnlock(gRoleLock);
    }

    for (;;) {
        IOLockLock(gRoleLock);
        uint32_t telemetryTicks = 0;
        unsigned idleSamples = 0;
        unsigned samples = 0;
        unsigned enumerationTicks = 0;
        uint32_t enumerationStates = 0, enumerationChanges = 0, maxErrors = 0;
        uint32_t initialDb = 0, initialIrq = 0;
        uint32_t firstDbPort = 0, firstDbTick = 0, firstSuspendTick = 0;
        uint32_t resumeTick = 0, lastResumeTick = 0, resumeCount = 0;
        uint32_t enumerationTick = 0, prevPls = 0;
        bool ssEnumerated = false;
        uint32_t states = 0;
        uint32_t events = 0;
        while (gRoleWanted == gRoleApplied) {
            uint64_t deadline;
            const bool host = gRoleApplied == kRoleHost;
            // Capture short Polling/Recovery states missed by 2 s snapshots.
            // No register writes or logging from the interrupt handler.
            const bool trace = host && Usb3Phy::state.ready && !gCableDetached && samples < 200;
            const bool enumerating = host && enumerationTicks && !gCableDetached;
            const uint32_t intervalMs = enumerating ? 1u : (trace ? 10u : (host ? 500u : 2000u));
            clock_interval_to_deadline(intervalMs, kMillisecondScale, &deadline);
            IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
            if (gRoleWanted == gRoleApplied) {
                if (host && Usb3Phy::state.ready && gXhciRegs.va) {
                    const uint32_t cap = gXhciRegs.va[0] & 0xffu;
                    const volatile uint32_t *op = gXhciRegs.va + cap / 4;
                    const uint32_t p1 = op[0x400 / 4], p2 = op[0x410 / 4];
                    if (idleSuperSpeedHost(gCableDetached, p1, p2)) {
                        if (++idleSamples >= 2) {
                            printf("TB710FU OTG: unplugged, releasing USB3 lane selection\n");
                            gRoleWanted = kRoleDevice;
                            break;
                        }
                    } else {
                        idleSamples = 0;
                    }
                    // v16 saw the first descriptor fail ~200 ms after CCS. Sample the
                    // next 500 ticks (mode 8: until enumerated, at most kSsEnumBudgetTicks)
                    // without touching interrupt or transfer rings.
                    if (gCableDetached) {
                        __atomic_store_n(&gSsGuard, 0u, __ATOMIC_RELEASE);
                        enumerationTicks = 0;
                        ssEnumerated = false;
                    } else if (Usb3Phy::state.guardEnumeration && ssEnumerated && !enumerating &&
                               ((p2 >> 5) & 15u) == 3u) {
                        // Match USB2 Port 1 behavior: keep an enumerated SS device in U0 so
                        // post-enumeration SCSI INQUIRY/MODE_SENSE and fskit mount never hit
                        // a 10 s U3 wake timeout.
                        (void)resumeEarlySs(gXhciRegs.va + (cap + 0x410u) / 4u);
                    }
                    if (enumerating && !gCableDetached) {
                        enumerationStates |= 1u << ((p2 >> 5) & 15u);
                        enumerationChanges |= p2 & 0x00fe0000u;
                        const uint32_t errors = op[0x418 / 4] & 0xffffu;
                        if (errors > maxErrors) maxErrors = errors;
                        const uint32_t db = __atomic_load_n(&gDb1Count, __ATOMIC_RELAXED);
                        const uint32_t dbDelta = db - initialDb;
                        const uint32_t tick = ++enumerationTick;
                        const uint32_t pls = (p2 >> 5) & 15u;
                        const bool suspendEdge = pls == 3u && prevPls != 3u;
                        prevPls = pls;
                        if (db != initialDb && firstDbTick == 0) {
                            firstDbTick = tick;
                            firstDbPort = p2;
                        }
                        if (!firstSuspendTick && ((p2 >> 5) & 15u) == 3u)
                            firstSuspendTick = tick;
                        // A failed attempt is retried by AppleUSBHostPort (new Address
                        // Device) and hits the same early U3. Keep resuming until the
                        // device has enumerated (several EP0 doorbells), rate-limited.
                        // Edge-triggered so a port Apple keeps suspended between attempts
                        // does not consume the budget.
                        if (Usb3Phy::state.guardEnumeration && dbDelta < kSsEnumDoneDb &&
                            resumeCount < kSsMaxResumes && suspendEdge &&
                            (!resumeCount || tick - lastResumeTick >= kSsResumeGapTicks) &&
                            resumeEarlySs(gXhciRegs.va + (cap + 0x410u) / 4u)) {
                            if (!resumeCount) resumeTick = tick;
                            lastResumeTick = tick;
                            ++resumeCount;
                        }
                        // Enumerated: stop 1 ms sampling and arm steady-state U0 keep-awake.
                        if (dbDelta >= kSsEnumDoneDb) {
                            ssEnumerated = true;
                            if (tick >= kSsEnumTraceTicks) enumerationTicks = 1;
                        }
                        --enumerationTicks;
                        const bool report = !enumerationTicks ||
                            (tick <= kSsEnumTraceTicks ? tick % 100u == 0u : tick % 1000u == 0u);
                        if (report) {
                            if (!enumerationTicks) __atomic_store_n(&gSsGuard, 0u, __ATOMIC_RELEASE);
                            const uint32_t irq = __atomic_load_n(&gOtgIrqCount, __ATOMIC_RELAXED);
                            const uint32_t pm = op[0x414 / 4], status = op[1];
                            IOLockUnlock(gRoleLock);
                            printf("TB710FU OTG: SS enum tick=%u p2=%08x pm=%08x pls=%04x changes=%08x maxLEC=%u sts=%08x dbDelta=%u irqDelta=%u firstDb=%u/%08x firstU3=%u\n",
                                   tick, p2, pm, enumerationStates, enumerationChanges, maxErrors, status,
                                   db - initialDb, irq - initialIrq, firstDbTick, firstDbPort, firstSuspendTick);
                            if (Usb3Phy::state.guardEnumeration && !enumerationTicks)
                                printf("TB710FU OTG: SS guard blocked=%u resumeTick=%u resumes=%u lastResume=%u writes=%u tick=%u dbDelta=%u\n",
                                       __atomic_load_n(&gSsBlocked, __ATOMIC_RELAXED), resumeTick,
                                       resumeCount, lastResumeTick,
                                       __atomic_load_n(&gSsWriteCount, __ATOMIC_RELAXED), tick, dbDelta);
                            IOLockLock(gRoleLock);
                        }
                        if (enumerationTicks || gRoleWanted != gRoleApplied) continue;
                    }
                    if (trace && !gCableDetached) {
                        states |= 1u << ((p2 >> 5) & 15u);
                        events |= p2 & 0x00fe0003u;
                        if (++samples == 200 || ((p1 | p2) & 1u)) {
                            const uint32_t wc = __atomic_load_n(&gSsWriteCount, __ATOMIC_RELAXED);
                            printf("TB710FU OTG: USB3 training samples=%u plsMask=%04x events=%08x ports=%08x/%08x p2w=%u(%08x,%08x,%08x,%08x)\n",
                                   samples, states, events, p1, p2, wc,
                                   gSsWrites[0], gSsWrites[1], gSsWrites[2], gSsWrites[3]);
                            if (p2 & 1u) {
                                initialDb = __atomic_load_n(&gDb1Count, __ATOMIC_RELAXED);
                                initialIrq = __atomic_load_n(&gOtgIrqCount, __ATOMIC_RELAXED);
                                __atomic_store_n(&gSsBlocked, 0u, __ATOMIC_RELAXED);
                                __atomic_store_n(&gSsGuard, Usb3Phy::state.guardEnumeration ? 1u : 0u, __ATOMIC_RELEASE);
                                enumerationTicks = Usb3Phy::state.guardEnumeration ? kSsEnumBudgetTicks
                                                                                   : kSsEnumTraceTicks;
                                enumerationTick = prevPls = 0;
                                resumeTick = lastResumeTick = resumeCount = 0;
                                ssEnumerated = false;
                            }
                            samples = 200;
                        } else if (samples % 50u) {
                            continue;
                        }
                    }
                }
                IOLockUnlock(gRoleLock);
                if (host) {
                    pinUsbPortsOn();
                    if ((++telemetryTicks % 4u) == 0u) {
                        updateHostTelemetry();
                    }
                } else {
                    updateHostTelemetry();
                }
                IOLockLock(gRoleLock);
            }
        }
        const int targetRole = gRoleWanted;
        __atomic_store_n(&gSsGuard, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gRoleLock);

        if (targetRole == kRoleHost && gRoleApplied != kRoleHost) {
            gRoleApplied = enterHostMode();
            if (gRoleApplied != kRoleHost) {
                IOLockLock(gRoleLock);
                gRoleWanted = gRoleApplied;
                IOLockUnlock(gRoleLock);
            }
        } else if (targetRole == kRoleDevice && gRoleApplied == kRoleHost) {
            gOtgStage = leaveHostMode();
            if (gOtgStage == 5) {
                gRoleApplied = kRoleDevice;
                printf("TB710FU OTG: device role ready, CDC reclaim requested\n");
            } else if (gOtgStage < 0) {
                printf("TB710FU OTG: handoff stopped stage=%d\n", gOtgStage);
                IOLockLock(gRoleLock);
                gRoleApplied = gRoleWanted = kRoleBlocked;
                IOLockUnlock(gRoleLock);
            }
        }
        updateHostTelemetry();
    }
}

} // namespace

extern "C" void tb710fu_otg_meta_init(void) __asm__("__GLOBAL__sub_I_Tb710fuOtg.cpp");

extern "C" void tb710fu_otg_ucsi_update(int connected, int usb, int partner, uint32_t status)
{
    __atomic_store_n(&gLastUcsiStatus, status, __ATOMIC_RELEASE);
    if (gOtgMode != 1 || !gRoleLock) return;
    // partner: 1=DFP (PC/charger), 2=UFP (peripheral), 4=Cable+UFP
    // The worker debounces unplug and checks both ports before releasing QMP.
    IOLockLock(gRoleLock);
    if (gRoleWanted == kRoleBlocked) {
        IOLockUnlock(gRoleLock);
        return;
    }
    int nextRole = gRoleWanted;
    gCableDetached = connected == 0;
    if (connected != 0 && (partner == 2 || partner == 4)) {
        nextRole = kRoleHost;
    } else if (connected != 0 && partner == 1) {
        nextRole = kRoleDevice;
    }
    if (gRoleWanted != nextRole) {
        printf("TB710FU OTG: UCSI conn=%d usb=%d partner=%d status=%08x -> role=%s\n",
               connected, usb, partner, status, nextRole == kRoleHost ? "host" : "device");
        gRoleWanted = nextRole;
        IOLockWakeup(gRoleLock, &gRoleWanted, false);
    }
    IOLockUnlock(gRoleLock);
}

extern "C" void tb710fu_otg_start(void)
{
    uint32_t mode = 1;
    (void)PE_parse_boot_argn("tb710fu-otg", &mode, sizeof(mode));
    if (!mode) {
        return;
    }
    gOtgMode = mode;
    gOtgStage = 1;

    // Load AppleUSBXHCI kext so its OSMetaClass is registered
    const OSReturn loadRc = OSKextLoadKextWithIdentifier(kXhciBundle);
    const OSSymbol *sym = OSSymbol::withCString("AppleUSBXHCI");
    const OSMetaClass *xhciMeta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    printf("TB710FU OTG: mode=%u AppleUSBXHCI load=%x meta=%p size=0x%x\n",
           mode, loadRc, xhciMeta, xhciMeta ? xhciMeta->getClassSize() : 0u);

    const auto allocationType = xhciAllocationType();
    if (!allocationType) {
        printf("TB710FU OTG: AppleUSBXHCI allocation type unavailable, keeping CDC\n");
        gOtgStage = -4;
        return;
    }
    printf("TB710FU OTG: allocation type=%s size=%u\n",
           allocationType->kt_zv.zv_name, kalloc_type_size(allocationType));
    if (!xhciMeta || !buildXhciVtable(xhciMeta)) {
        gOtgStage = -2;
        return;
    }

    // Register dynamic Tb710fuXhciMetaClass
    static uint8_t gXhciMetaStorage[sizeof(Tb710fuXhciMetaClass)] __attribute__((aligned(16)));
    extern kmod_info_t g_kernel_kmod_info;
    void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (h) {
        gXhciMeta = new (gXhciMetaStorage) Tb710fuXhciMetaClass(xhciMeta, allocationType);
        const OSReturn postRc = OSMetaClass::postModLoad(h);
        if (postRc != kOSReturnSuccess) {
            printf("TB710FU OTG: postModLoad failed %x\n", postRc);
            gOtgStage = -3;
            return;
        }
    }

    // Publish status IOService on IOResources
    if (IOService *res = IOService::getResourceService()) {
        gStatusSvc = OSTypeAlloc(Tb710fuOtgStatus);
        if (gStatusSvc && gStatusSvc->init() && gStatusSvc->attach(res)) {
            gStatusSvc->setName("Tb710fuOtgStatus");
            gStatusSvc->registerService();
        } else {
            OSSafeReleaseNULL(gStatusSvc);
        }
    }

    gRoleLock = IOLockAlloc();
    registerUsb3Control();
    gOtgStage = 5;
    updateHostTelemetry();

    thread_t th = nullptr;
    gOtgIrqLock = IOSimpleLockAlloc();
    if (gRoleLock && gOtgIrqLock && kernel_thread_start(otgWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        thread_t irqTh = nullptr;
        if (kernel_thread_start(secondaryIrqWorker, nullptr, &irqTh) == KERN_SUCCESS) {
            thread_deallocate(irqTh);
        }
        printf("TB710FU OTG: role manager started (mode=%u)\n", mode);
    }
}
