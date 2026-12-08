// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Tb710fuIrisHfi.h"

#include <cassert>
#include <cstdio>
#include <cstring>

int main()
{
    IrisHfiQueueTable table{};
    IrisHfiSystemInit init{};
    assert(tb710fu_iris_hfi_bootstrap(0x25800000, table, init));

    // Compare the entire firmware descriptor and packet against Iris33 wire words.
    uint32_t expectedTable[114] = {0, 456, 288, 56, 3, 3, 0, 0};
    std::memcpy(expectedTable + 8, "iris-hfi-queues", sizeof("iris-hfi-queues"));
    const uint32_t expectedRings[][14] = {
        {1, 0x258001c8, 0x01010000, 204800, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0},
        {1, 0x258c81c8, 0x01010001, 204800, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0},
        {1, 0x259901c8, 0x01010002, 204800, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0},
    };
    std::memcpy(expectedTable + 72, expectedRings, sizeof(expectedRings));
    assert(sizeof(expectedTable) == sizeof(table));
    assert(std::memcmp(expectedTable, &table, sizeof(table)) == 0);

    const uint32_t expectedInit[] = {
        320, 0, 0, 0, 0, 0, 0, 8,
        36, 0x01000001, 7, 1, 0, 0, 0, 0, 1,
        36, 0x03000003, 0, 1, 0, 1, 0, 0, 8,
        36, 0x03000004, 0, 1, 0, 2, 0, 0, 32,
        36, 0x03000005, 0, 1, 0, 3, 0, 0, 16,
        36, 0x03000006, 0, 1, 0, 4, 0, 0, 0,
        36, 0x03000007, 0, 1, 0, 5, 0, 0, 1,
        36, 0x03000008, 0, 1, 0, 6, 0, 0, 1,
        36, 0x03000009, 0, 1, 0, 7, 0, 0, 1,
    };
    assert(sizeof(expectedInit) == sizeof(init));
    assert(std::memcmp(expectedInit, &init, sizeof(init)) == 0);

    assert(tb710fu_iris_hfi_bootstrap(0xdfd00000, table, init));
    assert(table.queue[0].iova == 0xdfd001c8);
    assert(table.queue[2].iova == 0xdfe901c8);
    assert(!tb710fu_iris_hfi_bootstrap(0x257ff000, table, init));
    assert(!tb710fu_iris_hfi_bootstrap(0x25800004, table, init));
    assert(!tb710fu_iris_hfi_bootstrap(0xdfd01000, table, init));
    assert(!tb710fu_iris_hfi_bootstrap(0xfffff000, table, init));
    assert(table.queue[0].iova == 0xdfd001c8);
    assert(std::memcmp(expectedInit, &init, sizeof(init)) == 0);

    std::puts("PASS Iris33 queue descriptors, SYS_INIT and command IOVA bounds");
}
