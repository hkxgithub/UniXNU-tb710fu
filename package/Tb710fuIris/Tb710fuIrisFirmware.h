/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TB710FU_IRIS_FIRMWARE_H
#define TB710FU_IRIS_FIRMWARE_H

#include "QcomMdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* video_mem in the board's pinned SM8650 DTSI and stock TB710FU FDT. */
#define TB710FU_IRIS_CARVEOUT UINT64_C(0x9bb00000)
#define TB710FU_IRIS_CARVEOUT_SIZE UINT64_C(0x800000)
#define TB710FU_IRIS_FIRMWARE_SIZE UINT64_C(2339528)
#define TB710FU_IRIS_ADDON_PATH "EFI/UniXNU/firmware/Video/vpu33_4v.mbn"

struct tb710fu_iris_firmware_layout {
    uint64_t span;
    uint64_t metadata_bytes;
    unsigned program_headers;
    unsigned load_segments;
};

/* Check the board's monolithic MDT format and 8 MiB memory window. PAS
 * authenticates the image when the VPU platform loader starts it. */
int tb710fu_iris_firmware_layout(struct tb710fu_iris_firmware_layout *layout,
                                uint64_t size, QcomMdtRead read, void *context);

#ifdef __cplusplus
}
#endif

#endif
