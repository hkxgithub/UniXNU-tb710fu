// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuIrisSmmu.h"

#include "../Tb710fuUsbCdc/AppsSmmu.h"

namespace {
constexpr uint32_t kClientsPoweredDown = 1u << 0;
constexpr uint32_t kExtendedIdsEnabled = 1u << 3;
constexpr uint32_t kFaultUnmatched = 1u << 10;
constexpr uint32_t kSmrValid = 1u << 31;
constexpr uint32_t kS2crFault = 2u << 16;

void recordMatch(IrisSmmuStream &stream, unsigned slot, uint32_t smr, uint32_t s2cr,
                 unsigned sid, uint32_t sidMask)
{
    const uint32_t wildcard = (smr >> 16) & sidMask;
    if ((smr ^ sid) & sidMask & ~wildcard) return;
    if (!stream.exact && !stream.masked) {
        stream.first_slot = slot;
        stream.smr = smr;
        stream.s2cr = s2cr;
    }
    if (wildcard) ++stream.masked;
    else ++stream.exact;
}
} // namespace

IrisSmmuStatus tb710fu_iris_scan_smmu(IrisSmmuRead read, void *cookie,
                                    IrisSmmuReport &report)
{
    report = {};
    tb710fu_apps_smmu_geometry geometry{};
    const bool validGeometry = tb710fu_apps_smmu_geometry_read(read, cookie, &geometry);
    report.scr0 = geometry.scr0;
    report.id0 = geometry.id0;
    report.id1 = geometry.id1;
    report.id2 = geometry.id2;
    const unsigned sidBits = (geometry.id0 >> 9) & 15u;
    const unsigned stage2Banks = (geometry.id1 >> 16) & 255u;
    const uint32_t policy = kClientsPoweredDown | kExtendedIdsEnabled | kFaultUnmatched;
    if (!validGeometry || (report.scr0 & policy) != kFaultUnmatched ||
        (geometry.id0 & (1u << 8)) || !(geometry.id0 & (1u << 30)) ||
        !(geometry.id2 & (1u << 12)) || stage2Banks >= geometry.banks ||
        (kIrisPixelSid >> sidBits))
        return IrisSmmuStatus::Geometry;

    report.slots = geometry.groups;
    report.banks = geometry.banks;
    report.stage2_banks = stage2Banks;
    report.output_bits = tb710fu_apps_smmu_width((geometry.id2 >> 4) & 15u);
    report.gfsr = read(cookie, 0x48u);
    if (report.gfsr == UINT32_MAX) return IrisSmmuStatus::RegisterRead;

    report.command.first_slot = geometry.groups;
    report.pixel.first_slot = geometry.groups;
    const uint32_t sidMask = (1u << sidBits) - 1u;
    bool routed[kIrisSmmuBankWords * 32]{};
    for (unsigned slot = 0; slot < geometry.groups; ++slot) {
        const uint32_t smr = read(cookie, 0x800u + 4u * slot);
        const uint32_t s2cr = read(cookie, 0xc00u + 4u * slot);
        if (smr == UINT32_MAX || s2cr == UINT32_MAX) return IrisSmmuStatus::RegisterRead;
        if (!(smr & kSmrValid)) {
            // The last slot is reserved by the board's UFS path.
            if (slot + 1u < geometry.groups && s2cr == kS2crFault)
                ++report.invalid_fault_slots;
            continue;
        }

        const unsigned type = (s2cr >> 16) & 3u;
        const unsigned bank = s2cr & 255u;
        if (type == 3u || (type == 0u && bank >= geometry.banks))
            return IrisSmmuStatus::InvalidRoute;
        if (type == 0u) routed[bank] = true;

        recordMatch(report.command, slot, smr, s2cr, kIrisCommandSid, sidMask);
        recordMatch(report.pixel, slot, smr, s2cr, kIrisPixelSid, sidMask);
    }

    // Respect the established UFS allocation range used by CDC.
    const unsigned stop = geometry.banks > 8u ? geometry.banks - 8u : 0u;
    for (unsigned bank = stage2Banks; bank < stop; ++bank) {
        if (routed[bank]) continue;
        report.unrouted[bank / 32] |= 1u << (bank % 32);
    }
    return IrisSmmuStatus::Ok;
}
