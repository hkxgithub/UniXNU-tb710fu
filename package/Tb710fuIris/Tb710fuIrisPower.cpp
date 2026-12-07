// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <sys/errno.h>

#include "../Tb710fuA750/QcomRpmh.h"
#include "../Tb710fuA750/Tb710fuQualcommScm.h"
#include "../Tb710fuAdsp/QcomScm.h"
#include "Tb710fuIrisClock.h"
#include "Tb710fuIrisHfi.h"
#include "Tb710fuIrisSmmu.h"

extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void);
extern "C" uint32_t tb710fu_rpmh_irq_update(uintptr_t, uint32_t, uint32_t);

namespace {
// TB710FU SM8650 DTSI: apps_rsc RSC_DRV2, cmd-db, and the first iris_opp_table
// entry. The VPU's clock controller needs MXC and MMCX at LOW_SVS_D1.
constexpr uint64_t kCmdDb = 0x81c60000ull;
constexpr uint64_t kCmdDbBytes = 0x20000;
constexpr uint64_t kRsc = 0x17a20000ull;
constexpr uint64_t kRscBytes = 0x10000;
constexpr uint32_t kTcsOffset = 0xd00u;
constexpr unsigned kTcs = 2;
constexpr uint32_t kIrqBit = 1u << kTcs;
constexpr uint32_t kMinCorner = 56;
constexpr uint32_t kActiveMode = 1u << 16;
constexpr uint32_t kCmdResponseComplete = (1u << 16) | (1u << 8);
constexpr unsigned kRails = 2;
constexpr uint32_t kIrisPas = 9;
constexpr uint64_t kGcc = 0x00100000ull, kVideoCc = 0x0aaf0000ull;
constexpr uint64_t kGccVideoBytes = 0x33000ull, kVideoCcBytes = 0x10000ull;
uint32_t gClockCycleAttempted;

IOMemoryMap *mapRange(uint64_t address, uint64_t bytes)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(address, bytes);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    return map;
}

uint32_t read(uintptr_t base, uint32_t offset)
{
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}

void write(uintptr_t base, uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

int resolveRails(uint32_t addresses[kRails], uint32_t values[kRails])
{
    IOMemoryMap *map = mapRange(kCmdDb, kCmdDbBytes);
    if (!map) return ENXIO;
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    if (!copy) {
        map->release();
        return ENOMEM;
    }
    for (uint32_t offset = 0; offset < kCmdDbBytes; offset += sizeof(uint32_t)) {
        const uint32_t value = read(uintptr_t(map->getVirtualAddress()), offset);
        memcpy(copy + offset, &value, sizeof(value));
    }
    map->release();

    const char *const names[kRails] = {"mxc.lvl", "mmcx.lvl"};
    int result = 0;
    for (unsigned rail = 0; rail < kRails; ++rail) {
        QcomRpmhResource resource = {};
        if (qcom_cmd_db_find(copy, kCmdDbBytes, names[rail], &resource) != QcomRpmhOk ||
            qcom_rpmh_level_index(&resource, kMinCorner, &values[rail]) != QcomRpmhOk ||
            values[rail] >= resource.level_count || resource.levels[values[rail]] < kMinCorner ||
            !resource.address) {
            printf("TB710FU Iris: unavailable RPMh corner for %s\n", names[rail]);
            result = ENXIO;
            break;
        }
        addresses[rail] = resource.address;
    }
    IOFreeData(copy, kCmdDbBytes);
    return result;
}

int issueVote(uintptr_t rsc, const uint32_t addresses[kRails], const uint32_t values[kRails])
{
    const uint32_t drv = read(rsc, 0);
    if (drv == UINT32_MAX) return ENXIO;
    const QcomRscLayout layout = qcom_rsc_layout(drv);
    const uintptr_t tcs = rsc + kTcsOffset;
    const uint32_t slot = kTcs * layout.tcs_stride;

    IOLock *lock = tb710fu_rpmh_tcs2_lock();
    if (!lock) return ENOMEM;
    IOLockLock(lock);
    QcomRpmhWrite command[16];
    const unsigned count = qcom_rpmh_active_request(&layout, kTcs, addresses, values,
                                                   kRails, command, sizeof(command) / sizeof(command[0]));
    const uint32_t waitMask = read(tcs, slot + layout.wait_for_cmpl);
    int result = EBUSY;
    if (count && waitMask != UINT32_MAX && !(read(tcs, layout.irq_status) & kIrqBit) &&
        read(tcs, slot + layout.status) == 1u && read(tcs, slot + layout.cmd_enable) == 0u) {
        const uint32_t irqBefore = tb710fu_rpmh_irq_update(tcs, kIrqBit, kIrqBit);
        if (irqBefore != UINT32_MAX) {
            for (unsigned i = 0; i < count; ++i) write(tcs, command[i].offset, command[i].value);
            result = ETIMEDOUT;
            for (unsigned us = 0; us < 20000; us += 10) {
                if ((read(tcs, layout.irq_status) & kIrqBit) && read(tcs, slot + layout.status) == 1u) {
                    result = 0;
                    break;
                }
                IODelay(10);
            }
            if (!result) {
                for (unsigned rail = 0; rail < kRails; ++rail) {
                    const uint32_t offset = slot + rail * layout.cmd_stride + layout.cmd_data + 4u;
                    const uint32_t response = read(tcs, offset);
                    if (response == UINT32_MAX || (response & kCmdResponseComplete) != kCmdResponseComplete)
                        result = EIO;
                }
            }
            write(tcs, slot + layout.control, kActiveMode);
            const unsigned fin = qcom_rpmh_finish(&layout, kTcs, command, sizeof(command) / sizeof(command[0]));
            for (unsigned i = 0; i < fin; ++i) write(tcs, command[i].offset, command[i].value);
            write(tcs, slot + layout.wait_for_cmpl, waitMask);
            (void)tb710fu_rpmh_irq_update(tcs, kIrqBit, irqBefore);
        } else {
            result = EIO;
        }
    }
    IOLockUnlock(lock);
    return result;
}
struct IrisClockWindows {
    uintptr_t gcc;
    uintptr_t video;
};

uintptr_t clockBase(void *context, IrisClockBank bank)
{
    const auto &windows = *static_cast<const IrisClockWindows *>(context);
    return bank == IrisClockBank::Gcc ? windows.gcc : windows.video;
}

uint32_t clockRead(void *context, IrisClockBank bank, uint32_t offset)
{
    return read(clockBase(context, bank), offset);
}

void clockWrite(void *context, IrisClockBank bank, uint32_t offset, uint32_t value)
{
    write(clockBase(context, bank), offset, value);
}

void clockDelay(void *, unsigned us)
{
    IODelay(us);
}
uint32_t smmuRead(void *cookie, unsigned offset)
{
    const uintptr_t address = reinterpret_cast<uintptr_t>(cookie) + offset;
    uint32_t value;
    // Apps SMMU accepts scalar 32-bit accesses. The compiler must not pair reads.
    __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

using IrisLog = void (*)(const char *, ...);

void logStream(IrisLog log, unsigned sid, const IrisSmmuStream &stream)
{
    log("TB710FU Iris: SMMU sid=%04x exact=%u masked=%u first=%u smr=%08x s2cr=%08x\n",
           sid, stream.exact, stream.masked, stream.first_slot, stream.smr, stream.s2cr);
}
} // namespace

extern "C" void tb710fu_iris_inspect_smmu(uintptr_t base, IrisLog log)
{
    IrisSmmuReport report{};
    const auto status = tb710fu_iris_scan_smmu(smmuRead, reinterpret_cast<void *>(base), report);
    log("TB710FU Iris: SMMU snapshot result=%u sCR0=%08x ID=%08x/%08x/%08x sGFSR=%08x\n",
           static_cast<unsigned>(status), report.scr0, report.id0, report.id1, report.id2, report.gfsr);
    if (status != IrisSmmuStatus::Ok) return;

    logStream(log, kIrisCommandSid, report.command);
    logStream(log, kIrisPixelSid, report.pixel);
    log("TB710FU Iris: SMMU slots=%u invalid_fault_slots=%u banks=%u stage2=%u OAS=%u "
           "unrouted=%08x:%08x:%08x:%08x\n",
           report.slots, report.invalid_fault_slots, report.banks, report.stage2_banks, report.output_bits,
           report.unrouted[3], report.unrouted[2],
           report.unrouted[1], report.unrouted[0]);
}

extern "C" void tb710fu_iris_query_pas(void)
{
    const auto result = tb710fuScmCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED),
                                      qcom_scm_args(1, QCOM_SCM_VAL, 0, 0), kIrisPas);
    printf("TB710FU Iris: PAS id=%u transport=%lld value=%llu\n", kIrisPas,
           static_cast<long long>(result.transport), static_cast<unsigned long long>(result.result));
}

extern "C" void tb710fu_iris_check_hfi_bootstrap(void)
{
    IrisHfiQueueTable table;
    IrisHfiSystemInit init;
    if (!tb710fu_iris_hfi_bootstrap(kIrisCommandIovaBase, table, init)) {
        printf("TB710FU Iris: HFI bootstrap layout rejected\n");
        return;
    }
    printf("TB710FU Iris: HFI bootstrap table=%u queues=%u ring_bytes=%u SYS_INIT=%u packets=%u\n",
           table.size, table.active_queues, table.queue[0].size_words * 4u, init.size, init.packets);
}

extern "C" int tb710fu_iris_prepare_rails(void)
{
    uint32_t addresses[kRails] = {}, values[kRails] = {};
    const int resolved = resolveRails(addresses, values);
    if (resolved) return resolved;
    IOMemoryMap *rsc = mapRange(kRsc, kRscBytes);
    if (!rsc) return ENXIO;
    const int result = issueVote(uintptr_t(rsc->getVirtualAddress()), addresses, values);
    rsc->release();
    printf("TB710FU Iris: RPMh MXC/MMCX indices=%u/%u result=%d\n", values[0], values[1], result);
    return result;
}

extern "C" int tb710fu_iris_exercise_clocks(void)
{
    // The one-shot test can leave parents powered if a domain won't collapse.
    if (__atomic_exchange_n(&gClockCycleAttempted, 1u, __ATOMIC_ACQ_REL)) return EBUSY;
    IOMemoryMap *gcc = mapRange(kGcc, kGccVideoBytes);
    if (!gcc) return ENXIO;
    IOMemoryMap *video = mapRange(kVideoCc, kVideoCcBytes);
    if (!video) {
        gcc->release();
        return ENXIO;
    }

    IrisClockWindows windows{uintptr_t(gcc->getVirtualAddress()),
                             uintptr_t(video->getVirtualAddress())};
    IrisClockReport report{};
    const IrisClockIo io{&windows, clockRead, clockWrite, clockDelay};
    const bool ready = tb710fu_iris_clock_cycle(io, report);
    video->release();
    gcc->release();
    printf("TB710FU Iris: VideoCC result=%d stage=%u restore=%u controller=%u codec=%u\n",
           ready ? 0 : EIO, static_cast<unsigned>(report.stage),
           static_cast<unsigned>(report.restore_failed), report.controller_hz, report.codec_hz);
    if (report.restore_failed != IrisClockStage::None)
        printf("TB710FU Iris: VideoCC cleanup failed; remaining parent clocks held until reboot\n");
    return ready ? 0 : EIO;
}
