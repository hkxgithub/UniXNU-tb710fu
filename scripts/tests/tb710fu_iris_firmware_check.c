/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb710fuIrisFirmware.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>

static int read_image(void *context, uint64_t offset, void *destination, size_t length)
{
    FILE *file = context;
    if (offset > LONG_MAX || fseek(file, (long)offset, SEEK_SET)) return -1;
    return fread(destination, 1, length, file) == length ? 0 : -1;
}

static int check_image(FILE *file, uint64_t size)
{
    struct tb710fu_iris_firmware_layout layout;
    const int result = tb710fu_iris_firmware_layout(&layout, size, read_image, file);
    if (result) {
        fprintf(stderr, "VPU firmware layout error %d\n", result);
        return 1;
    }

    printf("{\"segments\":%u,\"load_segments\":%u,\"carveout_base\":%" PRIu64
           ",\"load_span_bytes\":%" PRIu64 ",\"pas_metadata_bytes\":%" PRIu64 "}\n",
           layout.program_headers, layout.load_segments, TB710FU_IRIS_CARVEOUT,
           layout.span, layout.metadata_bytes);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    FILE *file = fopen(argv[1], "rb");
    if (!file) {
        perror(argv[1]);
        return 1;
    }
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    int result = size >= 0 ? check_image(file, (uint64_t)size) : 1;
    fclose(file);
    return result;
}
