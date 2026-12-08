// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_IRIS_SMMU_H
#define TB710FU_IRIS_SMMU_H

#include <stdint.h>

constexpr unsigned kIrisCommandSid = 0x1940;
constexpr unsigned kIrisPixelSid = 0x1947;
constexpr unsigned kIrisSmmuBankWords = 4;

enum class IrisSmmuStatus {
    Ok,
    Geometry,
    RegisterRead,
    InvalidRoute,
};

struct IrisSmmuStream {
    unsigned exact, masked;
    unsigned first_slot;
    uint32_t smr, s2cr;
};

struct IrisSmmuReport {
    uint32_t scr0, id0, id1, id2, gfsr;
    unsigned slots, banks, stage2_banks, output_bits;
    unsigned invalid_fault_slots;
    uint32_t unrouted[kIrisSmmuBankWords];
    IrisSmmuStream command, pixel;
};

using IrisSmmuRead = uint32_t (*)(void *, unsigned);

// A snapshot of the existing Apps SMMU. The bank bitmap confers no ownership.
IrisSmmuStatus tb710fu_iris_scan_smmu(IrisSmmuRead read, void *cookie,
                                    IrisSmmuReport &report);

#endif
