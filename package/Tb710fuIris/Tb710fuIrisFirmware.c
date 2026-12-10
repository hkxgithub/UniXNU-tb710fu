/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb710fuIrisFirmware.h"

int tb710fu_iris_firmware_layout(struct tb710fu_iris_firmware_layout *layout,
                                uint64_t size, QcomMdtRead read, void *context)
{
    if (!layout) return QcomMdtReadError;
    if (size != TB710FU_IRIS_FIRMWARE_SIZE) return QcomMdtOutside;
    QcomMdtImage image;
    int result = qcom_mdt_parse(&image, size, read, context);
    if (result) return result;
    const uint64_t span = qcom_mdt_span(&image);
    if (image.elf64 || !image.relocatable || span != TB710FU_IRIS_CARVEOUT_SIZE)
        return QcomMdtBadHeaders;

    unsigned loads = 0;
    for (unsigned index = 0; index < image.count; ++index) {
        if (!image.segment[index].load) continue;
        uint64_t offset;
        result = qcom_mdt_place(&image, index, TB710FU_IRIS_CARVEOUT,
                                TB710FU_IRIS_CARVEOUT_SIZE, &offset);
        if (result) return result;
        ++loads;
    }
    const QcomMdtSegment *hash = &image.segment[image.hash];
    if (!hash->file_size || hash->file_offset < image.header_size ||
        hash->file_offset > size || hash->file_size > size - hash->file_offset)
        return QcomMdtOutside;

    *layout = (struct tb710fu_iris_firmware_layout) {
        .span = span,
        .metadata_bytes = qcom_mdt_metadata_size(&image),
        .program_headers = image.count,
        .load_segments = loads,
    };
    return QcomMdtOk;
}
