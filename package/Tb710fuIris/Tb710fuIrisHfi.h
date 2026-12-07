// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_IRIS_HFI_H
#define TB710FU_IRIS_HFI_H

#include <stdint.h>

constexpr uint32_t kIrisCommandIovaBase = 0x25800000;
constexpr uint32_t kIrisCommandIovaEnd = 0xe0000000;
constexpr uint32_t kIrisHfiSharedBytes = 0x300000;
constexpr unsigned kIrisHfiQueueCount = 3;
constexpr unsigned kIrisHfiInitPacketCount = 8;

struct IrisHfiQueue {
    uint32_t status, iova;
    uint16_t type, header_type;
    uint32_t size_words, packet_size, dropped;
    uint32_t rx_watermark, tx_watermark, rx_request, tx_request;
    uint32_t rx_irq, tx_irq, read_index, write_index;
};

struct IrisHfiQueueTable {
    uint32_t version, size, first_queue_offset, queue_header_size;
    uint32_t queues, active_queues;
    uint64_t host_cookie;
    char name[256];
    IrisHfiQueue queue[kIrisHfiQueueCount];
};

struct IrisHfiPacket {
    uint32_t size, type, flags, payload_type, port, packet_id, reserved[2], value;
};

struct IrisHfiSystemInit {
    uint32_t size, session, header_id, reserved[4], packets;
    IrisHfiPacket packet[kIrisHfiInitPacketCount];
};

// Builds the initial descriptors and SYS_INIT message for a fresh firmware
// session. The caller owns the command window and publishes DMA memory later.
bool tb710fu_iris_hfi_bootstrap(uint32_t command_iova, IrisHfiQueueTable &table,
                                IrisHfiSystemInit &init);

#endif
