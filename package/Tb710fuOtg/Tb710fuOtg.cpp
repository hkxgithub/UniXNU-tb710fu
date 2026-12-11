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
#include <kern/thread.h>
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

extern "C" {
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                      uint32_t *out_flags, uint64_t *out_token) __attribute__((weak_import));
int armcpu_spi_mask(uint32_t intid, bool mask) __attribute__((weak_import));
int tb710fu_cdc_yield_to_host(void) __attribute__((weak_import));
void tb710fu_cdc_reclaim_from_host(void) __attribute__((weak_import));
int tb710fu_cdc_hw_ready(void) __attribute__((weak_import));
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
        if (ok && host) {
            // Stock Qualcomm PM8550B eUSB2 repeater host-mode tuning
            (void)spmiWriteByte(chn.va, 0x51u, 0x0fu);
            (void)spmiWriteByte(chn.va, 0x54u, 0x01u);
            (void)spmiWriteByte(chn.va, 0x56u, 0x03u);
            (void)spmiWriteByte(chn.va, 0x57u, 0x05u);
        } else if (ok && !host) {
            (void)spmiWriteByte(chn.va, 0x51u, 0x08u);
            (void)spmiWriteByte(chn.va, 0x54u, 0x03u);
            (void)spmiWriteByte(chn.va, 0x57u, 0x05u);
        }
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
uint32_t gSmmuSavedSctlr = 0;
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
        if (!gSmmuCoherentActive) {
            gSmmuSavedSctlr = cb[kCbSctlr / 4];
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
    } else if (gSmmuCoherentActive) {
        cb[kCbSctlr / 4] = gSmmuSavedSctlr;
        barrier();
        cb[kCbTlbiAsid / 4] = 0;
        cb[kCbTlbSync / 4] = 0;
        barrier();
        gSmmuCoherentActive = false;
    }

    unmapMmio(smmu);
    return enable ? gSmmuCoherentActive : true;
}

// ---------------------------------------------------------------------------
// DWC3 Host / Device core mode switch (0x0a60c000 + QSCRATCH 0x0a6f8800)
// Matches verified XhciHost.h sequence: halt device -> QSCRATCH overrides off ->
// UTMI-as-PIPE -> DCTL.CSFTRST (not unconditional GCTL.CORESOFTRESET on DWC31>=1.90a) ->
// PHY suspend quirks -> GCTL.PRTCAPDIR=1 + GUCTL.HSTINAUTORETRY -> wait GSTS.CURMOD=1.
// ---------------------------------------------------------------------------
bool switchDwc3Role(bool host)
{
    MmioRegion gbl = {}, scratch = {};
    if (!mapMmio(gbl, kDwc3GlobalBase, 0x1000) || !mapMmio(scratch, kQscratchBase & ~0xfffULL, 0x1000)) {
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

        // Select UTMI clock as PIPE clock (100 us steps per dwc3-qcom)
        qs[0x8 / 4] = qs[0x8 / 4] | (1u << 8);
        barrier();
        IODelay(100);
        qs[0x8 / 4] = qs[0x8 / 4] | 1u | (1u << 3);
        barrier();
        IODelay(100);
        qs[0x8 / 4] = qs[0x8 / 4] & ~(1u << 8);
        barrier();

        // Device-side soft reset (DCTL.CSFTRST) + 50 ms PHY domain settle
        gbl.va[0x704 / 4] = (gbl.va[0x704 / 4] & ~((1u << 31) | (0xfu << 5))) | (1u << 30);
        barrier();
        for (unsigned i = 0; i < 250 && (gbl.va[0x704 / 4] & (1u << 30)); ++i) IOSleep(1);
        IOSleep(50);
    }

    volatile uint32_t *gctl = gbl.va + (0x110 / 4);
    if (needsCoreReset) {
        *gctl = *gctl | (1u << 11);
        barrier();
        IOSleep(100);
        *gctl = *gctl & ~(1u << 11);
        barrier();
    }

    // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk, disable USB3 suspend
    gbl.va[0x200 / 4] = gbl.va[0x200 / 4] & ~((1u << 6) | (1u << 8));
    gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] & ~(1u << 17);
    barrier();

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
    }

    printf("TB710FU OTG: dwc3 role=%s id=%08x ver=%08x gctl=%08x guctl=%08x gsts=%08x\n",
           host ? "host" : "device", gsnpsid, gver, *gctl, gbl.va[0x12c / 4], gbl.va[0x118 / 4]);

    unmapMmio(scratch);
    unmapMmio(gbl);
    return true;
}

// ---------------------------------------------------------------------------
// Runtime AppleUSBXHCI subclass (PAC-verified 427-slot vtable cloning)
// ---------------------------------------------------------------------------
class Tb710fuXhciMetaClass;
static Tb710fuXhciMetaClass *gXhciMeta = nullptr;
static void *gXhciVtable[tb710fu_otg_abi::kXhciSlotCount] __attribute__((aligned(16)));
static bool gXhciVtableReady = false;
static uint64_t gRead64Count = 0;
static uint64_t gWrite64Count = 0;
static uint32_t gRegWrite32Count = 0;
static uint32_t gXhciDboff = 0;
static uint32_t gDb0Count = 0;
static uint32_t gDb1Count = 0;
static uint32_t gDb1Mask = 0;
static uint32_t gDb1LastVal = 0;
static uint32_t gPortsc1WriteCount = 0;
static uint32_t gPortsc1BlockedU3 = 0;
static uint32_t gLastPortsc1Write = 0;
static uint32_t gLastPortpmsc1Write = 0;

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
    ++gRead64Count;
    return static_cast<uint64_t>(low) | (static_cast<uint64_t>(high) << 32);
}

// Slot 420: regWrite32(uint64_t base, uint32_t offset, uint32_t value)
// Enforce snps,usb2-lpm-disable (clear PORTPMSC1.HLE) and prevent USB2 Port 1 from
// entering U3 suspend (PLS=3) during enumeration.
static void tb710fu_xhci_regWrite32(void *, uint64_t base, uint32_t offset, uint32_t value)
{
    ++gRegWrite32Count;
    const uint32_t pageOff = static_cast<uint32_t>((base + offset) & 0xfffu);
    if (gXhciDboff != 0u) {
        const uint32_t db0Off = gXhciDboff & 0xfffu;
        if (pageOff == db0Off) {
            ++gDb0Count;
        } else if (pageOff == ((db0Off + 4u) & 0xfffu)) {
            ++gDb1Count;
            gDb1Mask |= (1u << (value & 31u));
            gDb1LastVal = value;
        }
    }
    if (pageOff == 0x424u) {
        // PORTPMSC1: disable USB2 Hardware LPM (HLE bit 3) per SM8650 DTB snps,usb2-lpm-disable
        gLastPortpmsc1Write = value;
        value &= ~(1u << 3);
    } else if (pageOff == 0x420u) {
        // PORTSC1: block U3 suspend transitions (LWS=1, PLS=3) so EP0 transfers run in U0
        ++gPortsc1WriteCount;
        gLastPortsc1Write = value;
        if ((value & (1u << 16)) && (((value >> 5) & 0xfu) == 3u)) {
            ++gPortsc1BlockedU3;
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
    ++gWrite64Count;
}

// Placement-new helper: invokes IOService(const OSMetaClass *) only (AppleUSBHostController
// and AppleUSBXHCI ctors do nothing else except set their vtable pointer).
struct Tb710fuXhciCtorHelper : public IOService {
    explicit Tb710fuXhciCtorHelper(const OSMetaClass *m) : IOService(m) {}
    static void *operator new(size_t, void *p) noexcept { return p; }
};

class Tb710fuXhciMetaClass : public OSMetaClass {
public:
    explicit Tb710fuXhciMetaClass(const OSMetaClass *superMeta)
        : OSMetaClass("Tb710fuXhci", superMeta, tb710fu_otg_abi::kXhciInstanceSize) {}
    static void *operator new(size_t, void *p) noexcept { return p; }

    OSObject *alloc() const override
    {
        if (!gXhciVtableReady) return nullptr;
        void *mem = IOService::operator new(tb710fu_otg_abi::kXhciInstanceSize);
        if (!mem) return nullptr;
        bzero(mem, tb710fu_otg_abi::kXhciInstanceSize);
        new (mem) Tb710fuXhciCtorHelper(this);
        void *signedVt = ptrauth_sign_unauthenticated(
            &gXhciVtable[0],
            ptrauth_key_cxx_vtable_pointer,
            ptrauth_blend_discriminator(mem, tb710fu_otg_abi::kXhciVtablePtrDiv));
        *reinterpret_cast<void **>(mem) = signedVt;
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
static IOSimpleLock *gOtgIrqLock = nullptr;
constexpr unsigned kXhciIrCount = 3;
constexpr uint32_t kImanPendingEnabled = 3u;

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

    // IOFilterInterruptEventSource masks its logical source until its work loop
    // drains that ring. Leave the physical line available to enabled siblings.
    static void updateSpiMask()
    {
        const bool masked = !gActive || !gActive->enabledMask;
        if (gSpiAttached && masked != gSpiMasked && !armcpu_spi_mask(kUsbIrq, masked)) gSpiMasked = masked;
    }

    static void spiIsr(void *)
    {
        __atomic_fetch_add(&gOtgIrqCount, 1u, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < kXhciIrCount; ++i) {
            auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
            Tb710fuUsbHostNub *nub = gActive;
            if (nub && (nub->enabledMask & (1u << i)) &&
                (nub->runtime[8u * (i + 1u)] & kImanPendingEnabled) == kImanPendingEnabled) {
                Source &entry = nub->sources[i];
                const IOInterruptAction handler = entry.handler;
                OSObject *target = entry.target;
                void *refCon = entry.refCon;
                entry.running = true;
                ++entry.delivered;
                IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
                handler(target, refCon, nub, i);
                state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
                entry.running = false;
            }
            IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        }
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
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        return kIOReturnSuccess;
    }

public:
    static void route(Tb710fuUsbHostNub *nub, const volatile uint32_t *regs = nullptr)
    {
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        Tb710fuUsbHostNub *old = gActive;
        if (nub) nub->runtime = regs;
        gActive = nub;
        updateSpiMask();
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        if (old && !nub) {
            for (unsigned i = 0; i < kXhciIrCount; ++i) old->drain(i);
        }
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
        drain(source);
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

    bool pendSecondary(volatile uint32_t *gic)
    {
        constexpr unsigned bank = kUsbIrq / 32u;
        constexpr uint32_t bit = 1u << (kUsbIrq % 32u);
        constexpr unsigned pending = 0x200u / 4u + bank;
        constexpr unsigned active = 0x300u / 4u + bank;
        const auto state = IOSimpleLockLockDisableInterrupt(gOtgIrqLock);
        bool kicked = false;
        for (unsigned i = 1; i < kXhciIrCount; ++i) {
            if ((enabledMask & (1u << i)) && !sources[i].running &&
                (runtime[8u * (i + 1u)] & kImanPendingEnabled) == kImanPendingEnabled &&
                !((gic[pending] | gic[active]) & bit)) {
                // The apps CPU has one physical DWC3 SPI. Run its usual ISR
                // for a pending secondary without acknowledging any xHCI bits here.
                gic[pending] = bit;
                barrier();
                kicked = true;
                break;
            }
        }
        IOSimpleLockUnlockEnableInterrupt(gOtgIrqLock, state);
        return kicked;
    }
};
OSDefineMetaClassAndStructors(Tb710fuUsbHostNub, IOService)
Tb710fuUsbHostNub *Tb710fuUsbHostNub::gActive = nullptr;
bool Tb710fuUsbHostNub::gSpiAttached = false;
bool Tb710fuUsbHostNub::gSpiMasked = false;

// ---------------------------------------------------------------------------
// IORegistry Status Service (visible via Wi-Fi SSH `ioreg -r -c Tb710fuOtgStatus`)
// ---------------------------------------------------------------------------
struct OtgXray {
    uint32_t slot1Dw0, slot1Dw1, slot1Dw3;
    uint32_t ep0Dw0, ep0Dw1, ep0DeqLo;
    uint32_t ep3Dw4, ep3DeqHi;
    uint32_t ep3TrbDw0, ep3TrbDw1, ep3TrbDw2;
    uint32_t ir0Iman, ir0Erstsz, ir0ErdpLo;
    uint32_t ir1Iman, ir1Erstsz, ir1ErdpLo;
    uint32_t dwcGsbus0, dwcGsbus1, dwcGusb3;
    uint32_t dwcGdbgfifo, dwcGdbgltssm, dwcGdbglsp;
    uint32_t ir1ErdpHi, ir1ErstEntries, ir1Event[4], ir1PreviousEvent[4], ir1Valid;
    uint32_t irqDelivered[kXhciIrCount], irqEnabledMask;
    uint32_t secondaryKicks;
};

class Tb710fuOtgStatus : public IOService {
    OSDeclareDefaultStructors(Tb710fuOtgStatus)
public:
    void publishState(int mode, int role, int stage, uint32_t ucsiStatus,
                      uint32_t usbcmd, uint32_t usbsts, uint32_t portsc1, uint32_t portsc2,
                      uint32_t hcsparams1, uint32_t devCount, uint32_t lastVidPid,
                      uint32_t mf1, uint32_t mf2, uint32_t smmuFsr, uint32_t smmuFarLo,
                      uint32_t smmuSctlr, uint32_t dwcGctl, uint32_t dwcGsts,
                      uint32_t dwcGusb2, uint32_t dwcGuctl, uint32_t dwcGuctl1,
                      uint32_t dwcGfladj, uint32_t qsGen, uint32_t qsHs,
                      uint32_t capLen, uint32_t portpmsc1, uint32_t slot1EpStates,
                      uint32_t ep3Dw0, uint32_t ep3Dw1, uint32_t ep3DeqLo,
                      uint32_t ep3TrbCtrl, uint32_t ep3LinkLo, uint32_t ep3NextCtrl,
                      uint32_t ep2Dw0, uint32_t ep2TrbCtrl, const OtgXray &xr)
    {
        setProperty("Tb710fuOtgMode", static_cast<uint64_t>(mode), 32);
        setProperty("Tb710fuOtgRole", role == kRoleHost ? "host" : "device");
        setProperty("Tb710fuOtgStage", static_cast<uint64_t>(stage), 32);
        setProperty("Tb710fuOtgUcsiStatus", static_cast<uint64_t>(ucsiStatus), 32);
        setProperty("Tb710fuOtgXhciUsbcmd", static_cast<uint64_t>(usbcmd), 32);
        setProperty("Tb710fuOtgXhciUsbsts", static_cast<uint64_t>(usbsts), 32);
        setProperty("Tb710fuOtgXhciPortsc1", static_cast<uint64_t>(portsc1), 32);
        setProperty("Tb710fuOtgXhciPortsc2", static_cast<uint64_t>(portsc2), 32);
        setProperty("Tb710fuOtgXhciHcsParams1", static_cast<uint64_t>(hcsparams1), 32);
        setProperty("Tb710fuOtgDevices", static_cast<uint64_t>(devCount), 32);
        setProperty("Tb710fuOtgLastVidPid", static_cast<uint64_t>(lastVidPid), 32);
        setProperty("Tb710fuOtgIrqCount", static_cast<uint64_t>(__atomic_load_n(&gOtgIrqCount, __ATOMIC_RELAXED)), 32);
        setProperty("Tb710fuOtgMfindex1", static_cast<uint64_t>(mf1), 32);
        setProperty("Tb710fuOtgMfindex2", static_cast<uint64_t>(mf2), 32);
        setProperty("Tb710fuOtgSmmuFsr", static_cast<uint64_t>(smmuFsr), 32);
        setProperty("Tb710fuOtgSmmuFarLo", static_cast<uint64_t>(smmuFarLo), 32);
        setProperty("Tb710fuOtgSmmuSctlr", static_cast<uint64_t>(smmuSctlr), 32);
        setProperty("Tb710fuOtgDwcGctl", static_cast<uint64_t>(dwcGctl), 32);
        setProperty("Tb710fuOtgDwcGsts", static_cast<uint64_t>(dwcGsts), 32);
        setProperty("Tb710fuOtgDwcGusb2", static_cast<uint64_t>(dwcGusb2), 32);
        setProperty("Tb710fuOtgDwcGuctl", static_cast<uint64_t>(dwcGuctl), 32);
        setProperty("Tb710fuOtgDwcGuctl1", static_cast<uint64_t>(dwcGuctl1), 32);
        setProperty("Tb710fuOtgDwcGfladj", static_cast<uint64_t>(dwcGfladj), 32);
        setProperty("Tb710fuOtgQscratchGen", static_cast<uint64_t>(qsGen), 32);
        setProperty("Tb710fuOtgQscratchHs", static_cast<uint64_t>(qsHs), 32);
        setProperty("Tb710fuOtgRead64Count", static_cast<uint64_t>(gRead64Count), 32);
        setProperty("Tb710fuOtgWrite64Count", static_cast<uint64_t>(gWrite64Count), 32);
        setProperty("Tb710fuOtgPortsc1Writes", static_cast<uint64_t>(gPortsc1WriteCount), 32);
        setProperty("Tb710fuOtgPortsc1BlockedU3", static_cast<uint64_t>(gPortsc1BlockedU3), 32);
        setProperty("Tb710fuOtgLastPortsc1Write", static_cast<uint64_t>(gLastPortsc1Write), 32);
        setProperty("Tb710fuOtgLastPortpmsc1Write", static_cast<uint64_t>(gLastPortpmsc1Write), 32);
        setProperty("Tb710fuOtgXhciCapLen", static_cast<uint64_t>(capLen), 32);
        setProperty("Tb710fuOtgXhciPortpmsc1", static_cast<uint64_t>(portpmsc1), 32);
        setProperty("Tb710fuOtgSlot1EpStates", static_cast<uint64_t>(slot1EpStates), 32);
        setProperty("Tb710fuOtgEp3Dw0", static_cast<uint64_t>(ep3Dw0), 32);
        setProperty("Tb710fuOtgEp3Dw1", static_cast<uint64_t>(ep3Dw1), 32);
        setProperty("Tb710fuOtgEp3DeqLo", static_cast<uint64_t>(ep3DeqLo), 32);
        setProperty("Tb710fuOtgEp3TrbCtrl", static_cast<uint64_t>(ep3TrbCtrl), 32);
        setProperty("Tb710fuOtgEp3LinkLo", static_cast<uint64_t>(ep3LinkLo), 32);
        setProperty("Tb710fuOtgEp3NextCtrl", static_cast<uint64_t>(ep3NextCtrl), 32);
        setProperty("Tb710fuOtgEp2Dw0", static_cast<uint64_t>(ep2Dw0), 32);
        setProperty("Tb710fuOtgEp2TrbCtrl", static_cast<uint64_t>(ep2TrbCtrl), 32);
        setProperty("Tb710fuOtgRegWrite32Count", static_cast<uint64_t>(gRegWrite32Count), 32);
        setProperty("Tb710fuOtgXhciDboff", static_cast<uint64_t>(gXhciDboff), 32);
        setProperty("Tb710fuOtgDb0Count", static_cast<uint64_t>(gDb0Count), 32);
        setProperty("Tb710fuOtgDb1Count", static_cast<uint64_t>(gDb1Count), 32);
        setProperty("Tb710fuOtgDb1Mask", static_cast<uint64_t>(gDb1Mask), 32);
        setProperty("Tb710fuOtgDb1LastVal", static_cast<uint64_t>(gDb1LastVal), 32);
        if (OSData *xd = OSData::withBytes(&xr, sizeof(xr))) {
            setProperty("Tb710fuOtgXray", xd);
            xd->release();
        }
    }
};
OSDefineMetaClassAndStructors(Tb710fuOtgStatus, IOService)

namespace {

// ---------------------------------------------------------------------------
// Role Manager Thread
// ---------------------------------------------------------------------------
static uint32_t gOtgMode = 0;
static IOLock *gRoleLock = nullptr;
static int gRoleWanted = kRoleDevice;
static int gRoleApplied = kRoleDevice;
static int gOtgStage = 0;
static uint32_t gLastUcsiStatus = 0;
static Tb710fuUsbHostNub *gHostNub = nullptr;
static IOService *gHostCtrl = nullptr;
static Tb710fuOtgStatus *gStatusSvc = nullptr;
static MmioRegion gXhciRegs = {};
static MmioRegion gGicDist = {};
static uint32_t gSecondaryKicks = 0;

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

static bool validDramPa(uint64_t pa)
{
    return pa >= 0x80000000ULL && pa < 0x1000000000ULL;
}

static bool readPhysWords(uint64_t pa, uint32_t *words, unsigned count)
{
    const unsigned offset = pa & 0xfffULL;
    if (!validDramPa(pa) || offset + count * sizeof(uint32_t) > 0x1000u) return false;
    bool copied = false;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(pa & ~0xfffULL, 0x1000, kIODirectionIn)) {
        if (IOMemoryMap *m = d->map()) {
            const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(m->getVirtualAddress() + offset);
            for (unsigned i = 0; i < count; ++i) words[i] = p[i];
            copied = true;
            m->release();
        }
        d->release();
    }
    return copied;
}

static uint32_t readPhysU32(uint64_t pa)
{
    uint32_t word = 0;
    readPhysWords(pa, &word, 1);
    return word;
}

static void sampleTransferEventRing(const volatile uint32_t *ir, OtgXray &xr)
{
    xr.ir1ErdpHi = ir[7];
    if ((xr.ir1Erstsz & 0xffffu) != 1u) return;
    const uint64_t erst = ((static_cast<uint64_t>(ir[5]) << 32) | ir[4]) & ~63ULL;
    const uint64_t deq = (static_cast<uint64_t>(xr.ir1ErdpHi) << 32) | (xr.ir1ErdpLo & ~15u);
    uint32_t segment[3];
    if (!readPhysWords(erst, segment, 3)) return;
    const uint64_t base = (static_cast<uint64_t>(segment[1]) << 32) | segment[0];
    const uint32_t entries = segment[2] & 0xffffu;
    xr.ir1ErstEntries = entries;
    if (!validDramPa(base) || (base & 63u) || entries < 16u || entries > 4096u) return;
    const uint64_t end = base + entries * 16u;
    if (deq < base || deq >= end || !validDramPa(end - 1)) return;
    const uint64_t prev = (deq == base ? end : deq) - 16u;
    if (readPhysWords(deq, xr.ir1Event, 4)) xr.ir1Valid |= 1u;
    if (readPhysWords(prev, xr.ir1PreviousEvent, 4)) xr.ir1Valid |= 2u;
    if (ir[6] != xr.ir1ErdpLo || ir[7] != xr.ir1ErdpHi) xr.ir1Valid = 0;
}

static uint32_t readSlot1EpStates(volatile uint32_t *xhci, const volatile uint32_t *op,
                                  uint32_t &ep3Dw0, uint32_t &ep3Dw1, uint32_t &ep3DeqLo,
                                  uint32_t &ep3TrbCtrl, uint32_t &ep3LinkLo, uint32_t &ep3NextCtrl,
                                  uint32_t &ep2Dw0, uint32_t &ep2TrbCtrl, OtgXray &xr)
{
    if (!(op[0] & 1u) || (op[1] & 1u)) return 0; // require Run=1, HCH=0
    const uint64_t dcbaap = static_cast<uint64_t>(op[0x30 / 4]) |
                            (static_cast<uint64_t>(op[0x34 / 4]) << 32);
    if (!validDramPa(dcbaap)) return 0;
    uint64_t slot1Pa = 0;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(dcbaap & ~0xfffULL, 0x1000, kIODirectionIn)) {
        if (IOMemoryMap *m = d->map()) {
            const uint8_t *p = reinterpret_cast<const uint8_t *>(m->getVirtualAddress()) + (dcbaap & 0xfffULL);
            slot1Pa = *reinterpret_cast<const uint64_t *>(p + 8);
            m->release();
        }
        d->release();
    }
    if (!validDramPa(slot1Pa)) return 0;
    const uint32_t csz = (xhci[0x10 / 4] & (1u << 2)) ? 64u : 32u;
    uint32_t packed = 0;
    if (IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(slot1Pa & ~0xfffULL, 0x1000, kIODirectionIn)) {
        if (IOMemoryMap *m = d->map()) {
            const uint8_t *base = reinterpret_cast<const uint8_t *>(m->getVirtualAddress()) + (slot1Pa & 0xfffULL);
            const uint32_t *sc = reinterpret_cast<const uint32_t *>(base);
            xr.slot1Dw0 = sc[0];
            xr.slot1Dw1 = sc[1];
            xr.slot1Dw3 = sc[3];
            const uint32_t slotState = (sc[3] >> 27) & 0x1fu;
            packed |= (slotState & 0xfu);
            for (unsigned dci = 1; dci <= 5; ++dci) {
                const uint32_t *ep = reinterpret_cast<const uint32_t *>(base + dci * csz);
                packed |= ((ep[0] & 0x7u) << (dci * 4));
                if (dci == 1) {
                    xr.ep0Dw0 = ep[0];
                    xr.ep0Dw1 = ep[1];
                    xr.ep0DeqLo = ep[2];
                } else if (dci == 2) {
                    ep2Dw0 = ep[0];
                    const uint64_t deq = (static_cast<uint64_t>(ep[2]) | (static_cast<uint64_t>(ep[3]) << 32)) & ~0xfULL;
                    if (validDramPa(deq)) ep2TrbCtrl = readPhysU32(deq + 12);
                } else if (dci == 3) {
                    ep3Dw0 = ep[0];
                    ep3Dw1 = ep[1];
                    ep3DeqLo = ep[2];
                    xr.ep3DeqHi = ep[3];
                    xr.ep3Dw4 = ep[4];
                    const uint64_t deq = (static_cast<uint64_t>(ep[2]) | (static_cast<uint64_t>(ep[3]) << 32)) & ~0xfULL;
                    if (validDramPa(deq)) {
                        ep3TrbCtrl = readPhysU32(deq + 12);
                        const uint64_t linkPa = static_cast<uint64_t>(readPhysU32(deq)) |
                                                (static_cast<uint64_t>(readPhysU32(deq + 4)) << 32);
                        ep3LinkLo = static_cast<uint32_t>(linkPa);
                        if (validDramPa(linkPa)) {
                            xr.ep3TrbDw0 = readPhysU32(linkPa);
                            xr.ep3TrbDw1 = readPhysU32(linkPa + 4);
                            xr.ep3TrbDw2 = readPhysU32(linkPa + 8);
                            ep3NextCtrl = readPhysU32(linkPa + 12);
                        }
                    }
                }
            }
            m->release();
        }
        d->release();
    }
    return packed;
}

static void updateHostTelemetry()
{
    uint32_t usbcmd = 0, usbsts = 0, p1 = 0, p2 = 0, hcs1 = 0, devCount = 0, lastVidPid = 0;
    uint32_t mf1 = 0, mf2 = 0, smmuFsr = 0, smmuFarLo = 0, smmuSctlr = 0;
    uint32_t dwcGctl = 0, dwcGsts = 0, dwcGusb2 = 0, dwcGuctl = 0, dwcGuctl1 = 0, dwcGfladj = 0;
    uint32_t qsGen = 0, qsHs = 0, capLen = 0, portpmsc1 = 0, slot1EpStates = 0;
    uint32_t ep3Dw0 = 0, ep3Dw1 = 0, ep3DeqLo = 0, ep3TrbCtrl = 0, ep3LinkLo = 0, ep3NextCtrl = 0, ep2Dw0 = 0, ep2TrbCtrl = 0;
    OtgXray xr = {};
    if (gRoleApplied == kRoleHost && gXhciRegs.va) {
        pinUsbPortsOn();
        const uint32_t cap = gXhciRegs.va[0];
        capLen = cap & 0xffu;
        gXhciDboff = gXhciRegs.va[0x14 / 4] & ~3u;
        const volatile uint32_t *op = gXhciRegs.va + (capLen / 4);
        const uint32_t rtsoff = gXhciRegs.va[0x18 / 4] & ~0x1fu;
        hcs1 = gXhciRegs.va[1];
        usbcmd = op[0];
        usbsts = op[1];
        p1 = op[0x400 / 4];
        portpmsc1 = op[0x404 / 4];
        p2 = op[0x410 / 4];
        slot1EpStates = readSlot1EpStates(gXhciRegs.va, op, ep3Dw0, ep3Dw1, ep3DeqLo, ep3TrbCtrl, ep3LinkLo, ep3NextCtrl, ep2Dw0, ep2TrbCtrl, xr);
        if (rtsoff < 0x3f00u) {
            mf1 = gXhciRegs.va[rtsoff / 4];
            IODelay(2000);
            mf2 = gXhciRegs.va[rtsoff / 4];
            const volatile uint32_t *ir0 = gXhciRegs.va + ((rtsoff + 0x20u) / 4u);
            const volatile uint32_t *ir1 = gXhciRegs.va + ((rtsoff + 0x40u) / 4u);
            xr.ir0Iman = ir0[0];
            xr.ir0Erstsz = ir0[2];
            xr.ir0ErdpLo = ir0[6];
            xr.ir1Iman = ir1[0];
            xr.ir1Erstsz = ir1[2];
            xr.ir1ErdpLo = ir1[6];
            if ((usbcmd & 1u) && !(usbsts & 1u)) sampleTransferEventRing(ir1, xr);
        }
        if (gHostNub) gHostNub->snapshotInterrupts(xr.irqDelivered, xr.irqEnabledMask);
        xr.secondaryKicks = gSecondaryKicks;
        MmioRegion gbl = {}, scratch = {}, smmu = {};
        if (mapMmio(gbl, kDwc3GlobalBase, 0x1000)) {
            xr.dwcGsbus0 = gbl.va[0x100 / 4];
            xr.dwcGsbus1 = gbl.va[0x104 / 4];
            dwcGctl = gbl.va[0x110 / 4];
            dwcGsts = gbl.va[0x118 / 4];
            dwcGusb2 = gbl.va[0x200 / 4];
            xr.dwcGusb3 = gbl.va[0x2c0 / 4];
            dwcGuctl = gbl.va[0x12c / 4];
            dwcGuctl1 = gbl.va[0x11c / 4];
            dwcGfladj = gbl.va[0x630 / 4];
            xr.dwcGdbgfifo = gbl.va[0x160 / 4];
            xr.dwcGdbgltssm = gbl.va[0x164 / 4];
            xr.dwcGdbglsp = gbl.va[0x168 / 4];
            unmapMmio(gbl);
        }
        if (mapMmio(scratch, kQscratchBase & ~0xfffULL, 0x1000)) {
            volatile uint32_t *qs = scratch.va + ((kQscratchBase & 0xfffULL) / 4);
            qsGen = qs[0x8 / 4];
            qsHs = qs[0x10 / 4];
            unmapMmio(scratch);
        }
        if (gSmmuBank != 0xffffffffu && mapMmio(smmu, kSmmuBase, kSmmuBytes)) {
            const uint32_t idr1 = smmu.va[0x24 / 4];
            const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
            volatile uint32_t *cb = smmu.va + (pages + gSmmuBank) * 1024u;
            smmuSctlr = cb[kCbSctlr / 4];
            smmuFsr = cb[kCbFsr / 4];
            smmuFarLo = cb[0x60 / 4];
            unmapMmio(smmu);
        }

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
                                 gLastUcsiStatus, usbcmd, usbsts, p1, p2, hcs1, devCount, lastVidPid,
                                 mf1, mf2, smmuFsr, smmuFarLo, smmuSctlr,
                                 dwcGctl, dwcGsts, dwcGusb2, dwcGuctl, dwcGuctl1, dwcGfladj, qsGen, qsHs,
                                 capLen, portpmsc1, slot1EpStates,
                                 ep3Dw0, ep3Dw1, ep3DeqLo, ep3TrbCtrl, ep3LinkLo, ep3NextCtrl, ep2Dw0, ep2TrbCtrl, xr);
    }
}

static void enterHostMode()
{
    gOtgStage = 10;
    if (!gXhciVtableReady || !gXhciMeta) {
        gOtgStage = -10;
        printf("TB710FU OTG: AppleUSBXHCI runtime subclass not ready\n");
        return;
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
    }
    gOtgStage = 11;

    // Coherent Stage-1 WB-ISH SMMU map for SID 0x40
    if (!ensureSmmuCoherent(true)) {
        gOtgStage = -11;
        return;
    }
    gOtgStage = 12;

    // PM8550B eUSB2 repeater -> Host mode
    if (!repeaterSetHostMode(true)) {
        printf("TB710FU OTG: warning repeaterSetHostMode(true) failed\n");
    }
    gOtgStage = 13;

    // DWC3 core soft reset + Host mode
    if (!switchDwc3Role(true)) {
        gOtgStage = -13;
        return;
    }
    gOtgStage = 14;

    if (!gXhciRegs.va) {
        mapMmio(gXhciRegs, kDwc3Base, 0x4000);
    }
    const uint32_t runtimeOffset = gXhciRegs.va ? (gXhciRegs.va[0x18 / 4] & ~0x1fu) : 0u;
    if (gXhciRegs.va) gXhciDboff = gXhciRegs.va[0x14 / 4] & ~3u;

    // Create Nub + Tb710fuXhci (AppleUSBXHCI subclass)
    Tb710fuUsbHostNub *nub = OSTypeAlloc(Tb710fuUsbHostNub);
    IODeviceMemory *range = IODeviceMemory::withRange(kDwc3Base, 0x8000);
    const OSObject *rangeObj = range;
    OSArray *ranges = rangeObj ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool started = false;

    if (runtimeOffset && runtimeOffset <= 0x4000u - 0x20u * (kXhciIrCount + 1u) &&
        nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (nub->attach(IOService::getPlatform())) {
            nub->registerService();
            Tb710fuUsbHostNub::route(nub, gXhciRegs.va + runtimeOffset / 4u);
            IOService *host = OSDynamicCast(IOService, gXhciMeta->alloc());
            if (host && host->init() && host->attach(nub)) {
                started = host->start(nub);
                if (!started) {
                    host->detach(nub);
                } else {
                    gHostCtrl = host;
                    gHostCtrl->retain();
                }
            }
            OSSafeReleaseNULL(host);
        }
    }
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(zero);

    if (started) {
        gHostNub = nub;
        gSecondaryKicks = 0;
        mapMmio(gGicDist, kGicDistributor, 0x1000);
        gOtgStage = 20;
        // Re-enable USB3 PHY suspend after xHCI start per Linux dwc3_host_init
        MmioRegion gbl = {};
        if (mapMmio(gbl, kDwc3GlobalBase, 0x1000)) {
            gbl.va[0x2c0 / 4] = gbl.va[0x2c0 / 4] | (1u << 17);
            barrier();
            unmapMmio(gbl);
        }
        pinUsbPortsOn();
        printf("TB710FU OTG: AppleUSBXHCI host controller STARTED on usb-host0!\n");
    } else {
        gOtgStage = -20;
        printf("TB710FU OTG: AppleUSBXHCI start failed\n");
        if (nub) {
            Tb710fuUsbHostNub::route(nullptr);
            nub->terminate(kIOServiceSynchronous);
            nub->release();
        }
    }
}

static void leaveHostMode()
{
    if (gHostNub) {
        Tb710fuUsbHostNub::route(nullptr);
        gHostNub->terminate(kIOServiceSynchronous);
        gHostNub->release();
        gHostNub = nullptr;
    }
    unmapMmio(gGicDist);
    OSSafeReleaseNULL(gHostCtrl);
    repeaterSetHostMode(false);
    switchDwc3Role(false);
    ensureSmmuCoherent(false);
    if (tb710fu_cdc_reclaim_from_host) {
        tb710fu_cdc_reclaim_from_host();
    }
    gOtgStage = 5;
    printf("TB710FU OTG: returned to device/CDC role\n");
}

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
        uint32_t pinElapsed = 0, telemetryElapsed = 0;
        while (gRoleWanted == gRoleApplied) {
            uint64_t deadline;
            const bool host = gRoleApplied == kRoleHost;
            bool poll = false;
            if (host && gGicDist.va) {
                const volatile uint32_t *op = gXhciRegs.va + ((gXhciRegs.va[0] & 0xffu) / 4u);
                poll = ((op[0x400u / 4u] | op[0x410u / 4u]) & 1u) != 0;
            }
            const uint32_t intervalMs = host ? (poll ? 4u : 150u) : 2000u;
            clock_interval_to_deadline(intervalMs, kMillisecondScale, &deadline);
            IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
            if (gRoleWanted == gRoleApplied) {
                IOLockUnlock(gRoleLock);
                if (host) {
                    if (poll && gHostNub->pendSecondary(gGicDist.va)) ++gSecondaryKicks;
                    pinElapsed += intervalMs;
                    telemetryElapsed += intervalMs;
                    if (pinElapsed >= 150u) {
                        pinElapsed = 0;
                        pinUsbPortsOn();
                    }
                    if (telemetryElapsed >= 1950u) {
                        telemetryElapsed = 0;
                        updateHostTelemetry();
                    }
                } else {
                    updateHostTelemetry();
                }
                IOLockLock(gRoleLock);
            }
        }
        const int targetRole = gRoleWanted;
        IOLockUnlock(gRoleLock);

        if (targetRole == kRoleHost && gRoleApplied != kRoleHost) {
            enterHostMode();
            gRoleApplied = (gOtgStage == 20) ? kRoleHost : kRoleDevice;
            if (gRoleApplied != kRoleHost) {
                IOLockLock(gRoleLock);
                gRoleWanted = kRoleDevice;
                IOLockUnlock(gRoleLock);
            }
        } else if (targetRole == kRoleDevice && gRoleApplied == kRoleHost) {
            leaveHostMode();
            gRoleApplied = kRoleDevice;
        }
        updateHostTelemetry();
    }
}

} // namespace

extern "C" void tb710fu_otg_meta_init(void) __asm__("__GLOBAL__sub_I_Tb710fuOtg.cpp");

extern "C" void tb710fu_otg_ucsi_update(int connected, int usb, int partner, uint32_t status)
{
    gLastUcsiStatus = status;
    if (gOtgMode != 1 || !gRoleLock) return;
    // partner: 1=DFP (PC/charger), 2=UFP (peripheral), 4=Cable+UFP
    // Stay in Host mode across peripheral hot-swaps (connected==0) so unplugging a mouse
    // and plugging a U disk never tears down/restarts DWC3/SMMU/CDC; return to Device
    // only when a DFP (PC/charger, partner==1) is attached.
    int nextRole = gRoleWanted;
    if (connected != 0 && (partner == 2 || partner == 4)) {
        nextRole = kRoleHost;
    } else if (connected != 0 && partner == 1) {
        nextRole = kRoleDevice;
    }
    IOLockLock(gRoleLock);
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
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("tb710fu-otg", &mode, sizeof(mode)) || !mode) {
        return;
    }
    gOtgMode = mode;
    gOtgStage = 1;

    // Load AppleUSBXHCI kext so its OSMetaClass is registered
    const OSReturn loadRc = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    const OSSymbol *sym = OSSymbol::withCString("AppleUSBXHCI");
    const OSMetaClass *xhciMeta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    printf("TB710FU OTG: mode=%u AppleUSBXHCI load=%x meta=%p size=0x%x\n",
           mode, loadRc, xhciMeta, xhciMeta ? xhciMeta->getClassSize() : 0u);

    if (!xhciMeta || !buildXhciVtable(xhciMeta)) {
        gOtgStage = -2;
        return;
    }

    // Register dynamic Tb710fuXhciMetaClass
    static uint8_t gXhciMetaStorage[sizeof(Tb710fuXhciMetaClass)] __attribute__((aligned(16)));
    extern kmod_info_t g_kernel_kmod_info;
    void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (h) {
        gXhciMeta = new (gXhciMetaStorage) Tb710fuXhciMetaClass(xhciMeta);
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
    gOtgStage = 5;
    updateHostTelemetry();

    thread_t th = nullptr;
    gOtgIrqLock = IOSimpleLockAlloc();
    if (gRoleLock && gOtgIrqLock && kernel_thread_start(otgWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        printf("TB710FU OTG: role manager started (mode=%u)\n", mode);
    }
}
