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
static uint32_t gXhciDboff = 0;
static uint32_t gDb1Count = 0;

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
    if (pageOff == 0x424u) {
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
                handler(target, refCon, nub, i);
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
        setProperty("Tb710fuOtgRole", role == kRoleHost ? "host" : "device");
        setProperty("Tb710fuOtgStage", static_cast<uint64_t>(stage), 32);
        setProperty("Tb710fuOtgUcsiStatus", static_cast<uint64_t>(ucsiStatus), 32);
        setProperty("Tb710fuOtgXhciUsbcmd", static_cast<uint64_t>(usbcmd), 32);
        setProperty("Tb710fuOtgXhciUsbsts", static_cast<uint64_t>(usbsts), 32);
        setProperty("Tb710fuOtgXhciPortsc1", static_cast<uint64_t>(portsc1), 32);
        setProperty("Tb710fuOtgXhciPortsc2", static_cast<uint64_t>(portsc2), 32);
        setProperty("Tb710fuOtgDevices", static_cast<uint64_t>(devCount), 32);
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
                                 gLastUcsiStatus, usbcmd, usbsts, p1, p2, devCount, lastVidPid,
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
    if (!gGicDist.va) {
        mapMmio(gGicDist, kGicDistributor, 0x1000);
    }
    const uint32_t capLen = gXhciRegs.va ? (gXhciRegs.va[0] & 0xffu) : 0u;
    const uint32_t runtimeOffset = gXhciRegs.va ? (gXhciRegs.va[0x18 / 4] & ~0x1fu) : 0u;
    if (gXhciRegs.va) gXhciDboff = gXhciRegs.va[0x14 / 4] & ~3u;

    // Create Nub + Tb710fuXhci (AppleUSBXHCI subclass)
    Tb710fuUsbHostNub *nub = OSTypeAlloc(Tb710fuUsbHostNub);
    IODeviceMemory *range = IODeviceMemory::withRange(kDwc3Base, 0x8000);
    const OSObject *rangeObj = range;
    OSArray *ranges = rangeObj ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool started = false;

    if (capLen >= 0x20u && capLen <= 0x200u &&
        runtimeOffset && runtimeOffset <= 0x4000u - 0x20u * (kXhciIrCount + 1u) &&
        nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (nub->attach(IOService::getPlatform())) {
            nub->registerService();
            Tb710fuUsbHostNub::route(nub, gXhciRegs.va + runtimeOffset / 4u,
                                     gXhciRegs.va + capLen / 4u, gGicDist.va);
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
        __atomic_store_n(&gSecondaryKicks, 0u, __ATOMIC_RELAXED);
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
        unmapMmio(gGicDist);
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
        uint32_t telemetryTicks = 0;
        while (gRoleWanted == gRoleApplied) {
            uint64_t deadline;
            const bool host = gRoleApplied == kRoleHost;
            const uint32_t intervalMs = host ? 500u : 2000u;
            clock_interval_to_deadline(intervalMs, kMillisecondScale, &deadline);
            IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
            if (gRoleWanted == gRoleApplied) {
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
    uint32_t mode = 1;
    (void)PE_parse_boot_argn("tb710fu-otg", &mode, sizeof(mode));
    if (!mode) {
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
        thread_t irqTh = nullptr;
        if (kernel_thread_start(secondaryIrqWorker, nullptr, &irqTh) == KERN_SUCCESS) {
            thread_deallocate(irqTh);
        }
        printf("TB710FU OTG: role manager started (mode=%u)\n", mode);
    }
}
