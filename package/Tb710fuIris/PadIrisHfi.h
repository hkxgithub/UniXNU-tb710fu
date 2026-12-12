// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {
    PadIrisSharedBytes = 3 * 1024 * 1024,
    PadIrisSfrOffset = PadIrisSharedBytes - 3 * 4096,
    PadIrisMapOffset = PadIrisSharedBytes - 4096,
    PadIrisTimer = 0xffade000u, PadIrisFence = 0xffadf000u, PadIrisAon = 0xffae0000u
};
struct PadIrisHfi {
    volatile uint8_t *memory;
    uint32_t deviceAddress;
    uint32_t headerId, packetId;
};
enum PadIrisAction { PadIrisInit, PadIrisOpen, PadIrisConfigure, PadIrisClose };
struct PadIrisReply { uint32_t session, command, packet; };
int pad_iris_hfi_prepare(struct PadIrisHfi *, volatile uint8_t *, uint32_t iova);
int pad_iris_hfi_init_command(struct PadIrisHfi *, struct PadIrisReply *);
int pad_iris_hfi_response(struct PadIrisHfi *, const struct PadIrisReply *, uint32_t *last_type);
int pad_iris_hfi_session(struct PadIrisHfi *, enum PadIrisAction, uint32_t session, uint32_t codec,
                         uint32_t width, uint32_t height, struct PadIrisReply *);
#ifdef __cplusplus
}
#endif
