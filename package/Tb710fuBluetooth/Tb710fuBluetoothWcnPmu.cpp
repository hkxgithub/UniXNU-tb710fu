/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* WCN7850 board rail bring-up for TB710FU, used by the Bluetooth driver.
 *
 * The driver's rail hook (TbBtRailOps in Tb710fuBluetoothPower.h) exists so that a provider can
 * raise the module's board rails before the QCA ROM is spoken to. Without it the ROM never
 * answers, which is exactly what bt=2 showed: the first HCI Reset timed out (rc=-60, status=ff)
 * with bt_en already pulsed, so the UART was fine and the module was simply not powered.
 *
 * This file installs that hook. The rail list and the RPMH transaction come from
 * Tb710fuWcnPmu.{h,c}, which resolves each rail against the live command database using the
 * same helper the USB CDC transport drives its own rails with.
 *
 * Two deliberate properties:
 *
 *  - Resolution happens before any write. A rail the command database does not describe is
 *    never encoded, so a derived resource name cannot turn into an arbitrary PMIC write.
 *  - Until the survey has confirmed every rail, the provider reports the rails as unavailable
 *    rather than claiming success. The bring-up stage then fails with a named reason instead of
 *    timing out later inside the QCA loader.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>

#include "Tb710fuBluetoothPower.h"
#include "Tb710fuWcnPmu.h"
#include "CdcQcomRpmh.h"

/* The two devices below are the apps RSC and the command database, both already mapped by the
 * USB CDC transport on this board (CdcHardware.h: 0x17a20000 and 0x81c60000). */
extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void) __attribute__((weak_import));

namespace {

constexpr uint64_t kWcnCmdDbBase = TB_WCN_CMD_DB_BASE;
constexpr uint32_t kWcnCmdDbBytes = TB_WCN_CMD_DB_BYTES;
constexpr uint64_t kWcnRscBase = TB_WCN_RSC_BASE;
constexpr uint32_t kWcnRscBytes = TB_WCN_RSC_BYTES;

/* One active-only TCS slot, the same one the CDC transport uses for its rail votes. */
constexpr unsigned kWcnTcs = 2u;

struct WcnPmu {
    IOMemoryMap *cmdMap;
    IOMemoryMap *rscMap;
    struct tb_wcn_pmu_state state;
    bool surveyed;
    bool railsOn;
    volatile int32_t busy;
};

WcnPmu gWcn;

IOMemoryMap *wcnMap(uint64_t address, uint32_t bytes)
{
    IOMemoryDescriptor *desc =
        IOMemoryDescriptor::withPhysicalAddress(address, bytes, kIODirectionInOut);
    if (!desc) return nullptr;
    /* Device registers: uncached, exactly as Tb710fuWifiPcie.cpp and Tb710fuBluetooth.cpp map
     * their windows. A cached read here would report a stale TCS state. */
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    desc->release();
    return map;
}

/* Byte-addressed RSC access, matching CdcXnu.c's cdc_write/cdc_read. The offsets the RPMH helper
 * produces are byte offsets from the TCS block base, so they are added to the byte pointer and
 * the store is followed by a DSB - the same barrier the CDC transport uses before it relies on
 * the request having reached the RSC. */
uint32_t rscWord(const volatile uint8_t *base, unsigned offset)
{
    return *reinterpret_cast<const volatile uint32_t *>(base + offset);
}

void rscWrite(volatile uint8_t *base, unsigned offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

bool wcnSurvey(void)
{
    if (gWcn.surveyed) return gWcn.state.rails_found == TB_WCN_RAIL_COUNT;

    gWcn.cmdMap = wcnMap(kWcnCmdDbBase, kWcnCmdDbBytes);
    if (!gWcn.cmdMap) {
        printf("TB710FU WcnPmu: command database not mappable at %llx\n",
               (unsigned long long)kWcnCmdDbBase);
        return false;
    }
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kWcnCmdDbBytes));
    if (!copy) return false;
    const volatile uint32_t *words =
        reinterpret_cast<const volatile uint32_t *>(gWcn.cmdMap->getVirtualAddress());
    for (uint32_t offset = 0; offset < kWcnCmdDbBytes; offset += 4u) {
        const uint32_t word = words[offset / 4u];
        copy[offset + 0] = static_cast<uint8_t>(word);
        copy[offset + 1] = static_cast<uint8_t>(word >> 8);
        copy[offset + 2] = static_cast<uint8_t>(word >> 16);
        copy[offset + 3] = static_cast<uint8_t>(word >> 24);
    }
    const unsigned found = tb_wcn_resolve(copy, kWcnCmdDbBytes, &gWcn.state);
    IOFreeData(copy, kWcnCmdDbBytes);
    gWcn.surveyed = true;

    printf("TB710FU WcnPmu: cmd-db %u/%u rails resolved, first unresolved index %u\n",
           found, static_cast<unsigned>(TB_WCN_RAIL_COUNT),
           static_cast<unsigned>(gWcn.state.failed_at));
    for (unsigned i = 0; i < TB_WCN_RAIL_COUNT; ++i) {
        printf("TB710FU WcnPmu: rail %u %-7s %-14s %4u mV %s%08x\n", i,
               tb_wcn_rails[i].resource, tb_wcn_rails[i].node,
               static_cast<unsigned>(tb_wcn_rails[i].millivolts),
               gWcn.state.rail[i].found ? "at " : "MISSING ",
               static_cast<unsigned>(gWcn.state.rail[i].address));
    }
    return found == TB_WCN_RAIL_COUNT;
}

bool wcnSetPower(void *, bool on)
{
    if (!on) {
        /* The module is powered down through BT_EN/SW_CTRL by the caller; the PMIC rails are
         * owned by the bootloaders' vote and are deliberately left alone on the way down. */
        __atomic_store_n(&gWcn.railsOn, false, __ATOMIC_RELEASE);
        return true;
    }
    if (__atomic_load_n(&gWcn.railsOn, __ATOMIC_ACQUIRE)) return true;
    /* Serialize concurrent WiFi + BT worker bring-up so both do not race on TCS slot 2. */
    while (__atomic_exchange_n(&gWcn.busy, 1, __ATOMIC_ACQ_REL) != 0) {
        IOSleep(1);
    }
    if (__atomic_load_n(&gWcn.railsOn, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gWcn.busy, 0, __ATOMIC_RELEASE);
        return true;
    }
    if (!wcnSurvey()) {
        printf("TB710FU WcnPmu: refusing to drive the rails, the survey is incomplete\n");
        __atomic_store_n(&gWcn.busy, 0, __ATOMIC_RELEASE);
        return false;
    }
    if (!gWcn.rscMap) gWcn.rscMap = wcnMap(kWcnRscBase, kWcnRscBytes);
    if (!gWcn.rscMap) {
        printf("TB710FU WcnPmu: RSC not mappable at %llx\n", (unsigned long long)kWcnRscBase);
        __atomic_store_n(&gWcn.busy, 0, __ATOMIC_RELEASE);
        return false;
    }

    volatile uint8_t *rsc =
        reinterpret_cast<volatile uint8_t *>(gWcn.rscMap->getVirtualAddress());
    const struct tb710fu_cdc_rsc_layout layout = tb710fu_cdc_rsc_layout(rscWord(rsc, 0));
    IOLock *const setLock = tb710fu_rpmh_tcs2_lock ? tb710fu_rpmh_tcs2_lock() : nullptr;
    if (tb710fu_rpmh_tcs2_lock && !setLock) {
        __atomic_store_n(&gWcn.busy, 0, __ATOMIC_RELEASE);
        return false;
    }
    if (setLock) IOLockLock(setLock);
    for (unsigned i = 0; i < TB_WCN_RAIL_COUNT; ++i) {
        struct tb710fu_cdc_rpmh_write writes[24];
        unsigned n = tb_wcn_rail_writes(&gWcn.state, i, &layout, kWcnTcs, writes,
                                        sizeof writes / sizeof writes[0]);
        if (!n) {
            printf("TB710FU WcnPmu: rail %u produced no request\n", i);
            if (setLock) IOLockUnlock(setLock);
            __atomic_store_n(&gWcn.busy, 0, __ATOMIC_RELEASE);
            return false;
        }
        for (unsigned w = 0; w < n; ++w) rscWrite(rsc, 0xd00u + writes[w].offset, writes[w].value);
        /* The active-TCS completion latch is not visible through the CPU on this board, so match
         * the bounded delay CdcXnu.c uses and always return the TCS to idle. */
        IODelay(2000);
        n = tb_wcn_finish_writes(&layout, kWcnTcs, writes, sizeof writes / sizeof writes[0]);
        for (unsigned w = 0; w < n; ++w) rscWrite(rsc, 0xd00u + writes[w].offset, writes[w].value);
        gWcn.state.rail[i].enabled = static_cast<uint32_t>(1u);
    }
    if (setLock) IOLockUnlock(setLock);
    __atomic_store_n(&gWcn.railsOn, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gWcn.busy, 0, __ATOMIC_RELEASE);
    printf("TB710FU WcnPmu: %u rails enabled\n", static_cast<unsigned>(TB_WCN_RAIL_COUNT));
    return true;
}

const TbBtRailOps kWcnRailOps = {wcnSetPower, nullptr};

} // namespace

/* Called once from the Bluetooth probe before the worker starts, so the hook is in place before
 * bt_bt_power_on() asks for the rails. */
void tb710fu_wcn_pmu_install(void)
{
    tb710fu_bluetooth_set_rail_provider(&kWcnRailOps);
}

/* Shared idempotent entry point so WiFi (PCIe) and Bluetooth (UART) can both power the 7
 * WCN7850 PMIC board rails without racing on TCS slot 2. */
extern "C" int tb710fu_wcn_pmu_power_on(void)
{
    return wcnSetPower(nullptr, true) ? 0 : -1;
}

/* Fills the flight-recorder words the Bluetooth driver publishes, so a failed boot names the
 * rail that did not resolve without needing a second run. */
void tb710fu_wcn_pmu_stats(int32_t *found, int32_t *unresolved)
{
    if (found) *found = static_cast<int32_t>(gWcn.state.rails_found);
    if (unresolved) *unresolved = static_cast<int32_t>(gWcn.state.failed_at);
}
