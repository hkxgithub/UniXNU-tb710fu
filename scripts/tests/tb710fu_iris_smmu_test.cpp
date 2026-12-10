// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuIrisSmmu.h"

#include <cassert>
#include <cstdio>

namespace {
constexpr unsigned kSlots = 107;
constexpr unsigned kBanks = 71;
constexpr unsigned kStage2Banks = 2;
constexpr uint32_t kSmrValid = 0x80000000;
constexpr uint32_t kFault = 0x20000;

struct Smmu {
    uint32_t scr0 = 0x002b0406;
    uint32_t id0 = 0x4c017e6b;
    uint32_t id1 = 0x60020047;
    uint32_t id2 = 0x00005511;
    uint32_t gfsr = 0;
    uint32_t smr[kSlots]{}, s2cr[kSlots]{};

    static uint32_t read(void *cookie, unsigned offset)
    {
        const auto &smmu = *static_cast<Smmu *>(cookie);
        assert(offset % 4 == 0);
        switch (offset) {
        case 0x00: return smmu.scr0;
        case 0x20: return smmu.id0;
        case 0x24: return smmu.id1;
        case 0x28: return smmu.id2;
        case 0x48: return smmu.gfsr;
        }
        if (offset >= 0x800 && offset < 0x800 + 4 * kSlots)
            return smmu.smr[(offset - 0x800) / 4];
        if (offset >= 0xc00 && offset < 0xc00 + 4 * kSlots)
            return smmu.s2cr[(offset - 0xc00) / 4];

        assert(false && "The snapshot may only read the global register page");
        return UINT32_MAX;
    }
};

bool observedUnrouted(const IrisSmmuReport &report, unsigned bank)
{
    return report.unrouted[bank / 32] & (1u << (bank % 32));
}

void testSnapshot()
{
    Smmu smmu;
    smmu.smr[0] = kSmrValid | 0x40;
    smmu.s2cr[0] = 62; // USB's identity route still owns the bank.
    smmu.smr[10] = kSmrValid | kIrisCommandSid;
    smmu.s2cr[10] = kFault;
    smmu.smr[11] = kSmrValid | kIrisCommandSid | (7u << 16); // Matches both.
    smmu.s2cr[11] = 32;
    smmu.smr[12] = kIrisPixelSid; // Stale SID in an invalid SMR.
    smmu.s2cr[12] = kFault;
    smmu.smr[105] = kSmrValid | 0x1401;
    smmu.s2cr[105] = 68;
    smmu.smr[106] = kSmrValid | kIrisPixelSid; // Audit the reserved slot too.
    smmu.s2cr[106] = kFault;
    smmu.gfsr = 2;

    IrisSmmuReport report{};
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::Ok);
    assert(report.gfsr == 2 && report.slots == kSlots && report.banks == kBanks);
    assert(report.stage2_banks == kStage2Banks && report.output_bits == 36);
    assert(report.command.exact == 1 && report.command.masked == 1);
    assert(report.command.first_slot == 10 && report.command.s2cr == kFault);
    assert(report.pixel.exact == 1 && report.pixel.masked == 1);
    assert(report.pixel.first_slot == 11 && report.pixel.s2cr == 32);
    assert(report.invalid_fault_slots == 1);
    assert(!observedUnrouted(report, 1) && observedUnrouted(report, 2));
    assert(observedUnrouted(report, 31) && !observedUnrouted(report, 32));
    assert(!observedUnrouted(report, 62) && !observedUnrouted(report, 63));
    assert(!observedUnrouted(report, 68));

    smmu.smr[106] = 0;
    smmu.smr[11] = 0;
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::Ok);
    assert(report.pixel.exact == 0 && report.pixel.masked == 0);
    assert(report.pixel.first_slot == kSlots && report.invalid_fault_slots == 1);
}

void testRefusals()
{
    Smmu smmu;
    IrisSmmuReport report{};
    smmu.scr0 &= ~0x400u;
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::Geometry);
    smmu.scr0 |= 0x400u;
    smmu.id0 |= 0x100u;
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::Geometry);
    smmu.id0 &= ~0x100u;
    smmu.gfsr = UINT32_MAX;
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::RegisterRead);
    smmu.gfsr = 0;
    smmu.smr[0] = kSmrValid | 0x40;
    smmu.s2cr[0] = kBanks;
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::InvalidRoute);
    smmu.s2cr[0] = kFault;
    smmu.s2cr[1] = UINT32_MAX;
    assert(tb710fu_iris_scan_smmu(Smmu::read, &smmu, report) == IrisSmmuStatus::RegisterRead);
}
} // namespace

int main()
{
    testSnapshot();
    testRefusals();
    std::puts("PASS Iris Apps SMMU snapshot");
}
