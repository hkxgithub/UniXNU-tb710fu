// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_APPS_SMMU_H
#define TB710FU_APPS_SMMU_H

#include <stdint.h>

#define TB710FU_APPS_SMMU_BASE UINT64_C(0x15000000)
#define TB710FU_APPS_SMMU_BYTES 0x100000u

struct tb710fu_apps_smmu_geometry {
    uint32_t scr0, id0, id1, id2;
    unsigned groups, banks, pages, address_bits;
};

static inline unsigned tb710fu_apps_smmu_width(unsigned field)
{
    static const unsigned widths[] = {32, 36, 40, 42, 44, 48};
    return field < sizeof(widths) / sizeof(widths[0]) ? widths[field] : 0;
}

static inline int tb710fu_apps_smmu_geometry_read(
    uint32_t (*read)(void *, unsigned), void *context,
    struct tb710fu_apps_smmu_geometry *g)
{
    g->scr0 = read(context, 0);
    g->id0 = read(context, 0x20);
    g->id1 = read(context, 0x24);
    g->id2 = read(context, 0x28);
    g->groups = g->id0 & 255u;
    g->banks = g->id1 & 255u;
    // Linux arm-smmu.c: size = 1 << (NUMPAGENDXB + 1); CB = (size + bank) << 12.
    g->pages = 1u << (((g->id1 >> 28) & 7u) + 1u);
    g->address_bits = 64;
    // CLIENTPD must be clear. EXIDENABLE changes stream validity semantics;
    // this bounded path only implements SMR.VALID with 4 KiB register pages.
    if ((g->scr0 & 9u) || !(g->id0 & (1u << 27)) ||
        !g->groups || g->groups > 128u || (g->id1 & (1u << 31)) ||
        !g->banks || g->banks > 128u || g->pages > 128u ||
        (g->pages + g->banks) * 4096u > TB710FU_APPS_SMMU_BYTES)
        return 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        const unsigned bits = tb710fu_apps_smmu_width((g->id2 >> shift) & 15u);
        if (!bits) return 0;
        if (bits < g->address_bits) g->address_bits = bits;
    }
    return 1;
}

#endif
