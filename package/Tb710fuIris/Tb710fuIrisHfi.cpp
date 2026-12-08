// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuIrisHfi.h"

#include <stddef.h>

namespace {
// Caihong Iris33 on SM8650: 800 KiB per ring, in a 3 MiB shared region.
constexpr uint32_t kRingBytes = 800 * 1024;
constexpr uint32_t kSfrOffset = 0x2fd000;
constexpr uint32_t kCmdInit = 0x01000001;
constexpr uint32_t kFirstUbwcProperty = 0x03000003;
constexpr uint32_t kInitFlags = 7; // Interrupt, response and non-discardable.
constexpr uint32_t kHfiU32 = 1;
constexpr uint32_t kVideoArchLx = 1;
constexpr uint32_t kUbwcConfig[] = {8, 32, 16, 0, 1, 1, 1};
constexpr char kQueueName[] = "iris-hfi-queues";

static_assert(sizeof(IrisHfiQueue) == 56 && offsetof(IrisHfiQueue, write_index) == 52);
static_assert(sizeof(IrisHfiQueueTable) == 456 && offsetof(IrisHfiQueueTable, queue) == 288);
static_assert(sizeof(IrisHfiQueueTable) + kIrisHfiQueueCount * kRingBytes <= kSfrOffset);
static_assert(sizeof(IrisHfiPacket) == 36 && offsetof(IrisHfiPacket, value) == 32);
static_assert(sizeof(IrisHfiSystemInit) == 320 && offsetof(IrisHfiSystemInit, packet) == 32);
static_assert(kIrisHfiInitPacketCount == 1 + sizeof(kUbwcConfig) / sizeof(kUbwcConfig[0]));
} // namespace

bool tb710fu_iris_hfi_bootstrap(uint32_t command_iova, IrisHfiQueueTable &table,
                                IrisHfiSystemInit &init)
{
    if ((command_iova & 4095u) || command_iova < kIrisCommandIovaBase ||
        command_iova > kIrisCommandIovaEnd - kIrisHfiSharedBytes)
        return false;

    table = {};
    table.size = sizeof(table);
    table.first_queue_offset = offsetof(IrisHfiQueueTable, queue);
    table.queue_header_size = sizeof(IrisHfiQueue);
    table.queues = table.active_queues = kIrisHfiQueueCount;
    for (unsigned i = 0; i < sizeof(kQueueName); ++i)
        table.name[i] = kQueueName[i];

    for (unsigned q = 0; q < kIrisHfiQueueCount; ++q) {
        auto &queue = table.queue[q];
        queue.status = 1;
        queue.iova = command_iova + sizeof(table) + q * kRingBytes;
        queue.type = static_cast<uint16_t>(q);
        queue.header_type = 0x0101;
        queue.size_words = kRingBytes / sizeof(uint32_t);
        queue.rx_watermark = queue.tx_watermark = 1;
        queue.rx_request = q < 2;
    }

    init = {};
    init.size = sizeof(init);
    init.packets = kIrisHfiInitPacketCount;
    init.packet[0] = {sizeof(IrisHfiPacket), kCmdInit, kInitFlags, kHfiU32, 0, 0, {}, kVideoArchLx};
    for (unsigned i = 1; i < kIrisHfiInitPacketCount; ++i)
        init.packet[i] = {sizeof(IrisHfiPacket), kFirstUbwcProperty + i - 1, 0, kHfiU32, 0, i, {}, kUbwcConfig[i - 1]};
    return true;
}
