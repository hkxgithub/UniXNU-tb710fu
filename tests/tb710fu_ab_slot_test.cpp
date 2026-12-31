// Host unit test for SM8650 LUN 4 (sde) GPT A/B slot switch (AbSlotSwitch.h).
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "AbSlotSwitch.h"

using namespace tb710fu_ab;

static void writeEntry(uint8_t *entries, int idx, const uint8_t typeGuid[16],
                       uint8_t b48, uint8_t b54, uint8_t b55, const char *name)
{
    uint8_t *e = entries + idx * kGptEntrySize;
    memset(e, 0, kGptEntrySize);
    memcpy(e, typeGuid, 16);
    e[16] = uint8_t(idx + 1); // unique GUID
    putLe32(e + 32, uint32_t(100 + idx * 10));
    putLe32(e + 40, uint32_t(109 + idx * 10));
    e[48] = b48;
    e[54] = b54;
    e[55] = b55;
    for (size_t i = 0; name[i] && i < 36; ++i) {
        e[56 + i * 2] = uint8_t(name[i]);
        e[57 + i * 2] = 0;
    }
}

static void buildHeaders(uint8_t *hdr1, uint8_t *hdr2, const uint8_t *entries,
                         uint32_t numEntries, uint64_t lastLba)
{
    const uint32_t entBytes = numEntries * kGptEntrySize;
    const uint32_t entBlocks = (entBytes + kGptBlockSize - 1) / kGptBlockSize;
    const uint32_t entCrc = crc32(entries, entBytes);

    memset(hdr1, 0, kGptBlockSize);
    memcpy(hdr1, "EFI PART", 8);
    putLe32(hdr1 + 8, 0x00010000u);
    putLe32(hdr1 + 12, kGptHeaderSize);
    putLe32(hdr1 + 24, 1);
    putLe32(hdr1 + 32, uint32_t(lastLba));
    putLe32(hdr1 + 72, 2);
    putLe32(hdr1 + 80, numEntries);
    putLe32(hdr1 + 84, kGptEntrySize);
    putLe32(hdr1 + 88, entCrc);
    putLe32(hdr1 + 16, gptHeaderCrc(hdr1));

    memset(hdr2, 0, kGptBlockSize);
    memcpy(hdr2, "EFI PART", 8);
    putLe32(hdr2 + 8, 0x00010000u);
    putLe32(hdr2 + 12, kGptHeaderSize);
    putLe32(hdr2 + 24, uint32_t(lastLba));
    putLe32(hdr2 + 32, 1);
    putLe32(hdr2 + 72, uint32_t(lastLba - entBlocks));
    putLe32(hdr2 + 80, numEntries);
    putLe32(hdr2 + 84, kGptEntrySize);
    putLe32(hdr2 + 88, entCrc);
    putLe32(hdr2 + 16, gptHeaderCrc(hdr2));
}

int main()
{
    const uint32_t numEntries = 128;
    const uint64_t lastLba = 32767;
    std::vector<uint8_t> hdr1(kGptBlockSize), hdr2(kGptBlockSize);
    std::vector<uint8_t> ent1(numEntries * kGptEntrySize, 0);

    const uint8_t guidBoot[16]  = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t guidVend[16]  = {2,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t guidAbl[16]   = {3,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t guidUefi[16]  = {4,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t guidMisc[16]  = {5,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};

    // Simulate Slot B active: *_a holds kQcomInactiveGuid, *_b holds real GUIDs;
    // uefi_a/uefi_b both hold guidUefi; persist is non-A/B.
    writeEntry(ent1.data(), 0, kQcomInactiveGuid, 0x01, 0x32, 0x80, "boot_a");
    writeEntry(ent1.data(), 1, guidBoot,          0x01, 0x7f, 0x80, "boot_b");
    writeEntry(ent1.data(), 2, kQcomInactiveGuid, 0x00, 0x00, 0x10, "vendor_boot_a");
    writeEntry(ent1.data(), 3, guidVend,          0x00, 0x04, 0x10, "vendor_boot_b");
    writeEntry(ent1.data(), 4, kQcomInactiveGuid, 0x01, 0x00, 0x00, "abl_a");
    writeEntry(ent1.data(), 5, guidAbl,           0x01, 0x04, 0x00, "abl_b");
    writeEntry(ent1.data(), 6, guidUefi,          0x00, 0x00, 0x00, "uefi_a");
    writeEntry(ent1.data(), 7, guidUefi,          0x00, 0x04, 0x00, "uefi_b");
    writeEntry(ent1.data(), 8, guidMisc,          0x01, 0xaa, 0x55, "persist");

    buildHeaders(hdr1.data(), hdr2.data(), ent1.data(), numEntries, lastLba);
    std::vector<uint8_t> ent2 = ent1;

    // 1. Validate Slot B -> Slot A switch
    GptInfo info{};
    int rc = prepareSwitchToSlotA(hdr1.data(), ent1.data(), hdr2.data(), ent2.data(), lastLba, &info);
    assert(rc == 0);
    assert(info.pairCount == 4);
    assert(info.swappedPairs == 4);
    assert(!info.bootAInactive && info.bootBInactive);

    // Check GUIDs swapped
    assert(memcmp(ent1.data() + 0 * 128, guidBoot, 16) == 0);
    assert(memcmp(ent1.data() + 1 * 128, kQcomInactiveGuid, 16) == 0);
    assert(memcmp(ent1.data() + 2 * 128, guidVend, 16) == 0);
    assert(memcmp(ent1.data() + 3 * 128, kQcomInactiveGuid, 16) == 0);
    assert(memcmp(ent1.data() + 4 * 128, guidAbl, 16) == 0);
    assert(memcmp(ent1.data() + 5 * 128, kQcomInactiveGuid, 16) == 0);
    assert(memcmp(ent1.data() + 6 * 128, guidUefi, 16) == 0);
    assert(memcmp(ent1.data() + 7 * 128, guidUefi, 16) == 0);
    assert(memcmp(ent1.data() + 8 * 128, guidMisc, 16) == 0);

    // Check byte 54 exact values + bytes 48 & 55 preserved
    assert(ent1[0 * 128 + 48] == 0x01 && ent1[0 * 128 + 54] == 0x3f && ent1[0 * 128 + 55] == 0x80);
    assert(ent1[1 * 128 + 48] == 0x01 && ent1[1 * 128 + 54] == 0x32 && ent1[1 * 128 + 55] == 0x80);
    assert(ent1[2 * 128 + 48] == 0x00 && ent1[2 * 128 + 54] == 0x04 && ent1[2 * 128 + 55] == 0x10);
    assert(ent1[3 * 128 + 48] == 0x00 && ent1[3 * 128 + 54] == 0x00 && ent1[3 * 128 + 55] == 0x10);
    assert(ent1[4 * 128 + 48] == 0x01 && ent1[4 * 128 + 54] == 0x04 && ent1[4 * 128 + 55] == 0x00);
    assert(ent1[5 * 128 + 48] == 0x01 && ent1[5 * 128 + 54] == 0x00 && ent1[5 * 128 + 55] == 0x00);
    assert(ent1[6 * 128 + 54] == 0x04 && ent1[7 * 128 + 54] == 0x00);
    // Non-A/B partition completely untouched
    assert(ent1[8 * 128 + 48] == 0x01 && ent1[8 * 128 + 54] == 0xaa && ent1[8 * 128 + 55] == 0x55);

    // Re-validate primary & backup CRCs
    ent2 = ent1;
    GptInfo post{};
    assert(validateGpt(hdr1.data(), ent1.data(), hdr2.data(), ent2.data(), lastLba, &post) == 0);

    // 2. Idempotency: calling again when Slot A already active must NOT swap back to B
    rc = prepareSwitchToSlotA(hdr1.data(), ent1.data(), hdr2.data(), ent2.data(), lastLba, &post);
    assert(rc == 0 && post.swappedPairs == 0);
    assert(memcmp(ent1.data() + 0 * 128, guidBoot, 16) == 0);
    assert(memcmp(ent1.data() + 1 * 128, kQcomInactiveGuid, 16) == 0);

    // 3. Corrupted CRC must be rejected before any write
    hdr1[16] ^= 0xff;
    assert(prepareSwitchToSlotA(hdr1.data(), ent1.data(), hdr2.data(), ent2.data(), lastLba, &post) == -11);

    printf("PASS tb710fu_ab_slot_test (GUID swap, byte 54 attrs, bytes 48/55 preserved, primary+backup CRC32, idempotency, corrupt-CRC reject)\n");
    return 0;
}
