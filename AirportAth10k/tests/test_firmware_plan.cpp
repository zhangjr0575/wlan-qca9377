// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kFirmwarePlan.hpp"

using namespace Ath10kCore;

void testFirmwarePlan() {
    const FirmwareSegment segments[] = {
        {0x00980000u, 0x0000u, 0x0300u}, // 768 -> 244*3 + 36
        {0x00414000u, 0x0400u, 0x0100u}, // 256 -> 244 + 12
    };
    BmiWrite writes[8];
    const char *error = nullptr;
    const uint32_t count = planSegmentWrites(segments, 2, writes, 8, &error);
    CHECK_EQ(count, 6u);
    CHECK_EQ(writes[0].targetAddress, 0x00980000u);
    CHECK_EQ(writes[0].sourceOffset, 0u);
    CHECK_EQ(writes[0].length, 244u);
    CHECK_EQ(writes[2].targetAddress, 0x00980000u + 488u);
    CHECK_EQ(writes[2].length, 244u);
    CHECK_EQ(writes[3].targetAddress, 0x00980000u + 732u);
    CHECK_EQ(writes[3].length, 36u);
    CHECK_EQ(writes[4].targetAddress, 0x00414000u);
    CHECK_EQ(writes[4].sourceOffset, 0x0400u);
    CHECK_EQ(writes[4].length, 244u);
    CHECK_EQ(writes[5].length, 12u);

    BmiWrite tooSmall[2];
    CHECK_EQ(planSegmentWrites(segments, 2, tooSmall, 2, &error), 0u);
    CHECK(error && error[0] == 'c');

    const FirmwareSegment unaligned[] = {{0x00980002u, 0x0000u, 0x0100u}};
    CHECK_EQ(planSegmentWrites(unaligned, 1, writes, 8, &error), 0u);
    const FirmwareSegment notMultiple[] = {{0x00980000u, 0x0000u, 0x0102u}};
    CHECK_EQ(planSegmentWrites(notMultiple, 1, writes, 8, &error), 0u);

    uint32_t chunks[128];
    CHECK_EQ(planLzChunks(24193u, chunks, 128, &error), 0u); // not 4-byte multiple
    // 24196 / 248 = 97 rem 140 -> 98 chunks
    CHECK_EQ(planLzChunks(24196u, chunks, 128, &error), 98u);
    CHECK_EQ(chunks[0], 248u);
    CHECK_EQ(chunks[97], 140u);
    CHECK_EQ(planLzChunks(496u, chunks, 128, &error), 2u);
    CHECK_EQ(chunks[1], 248u);
    CHECK_EQ(planLzChunks(248u, chunks, 1, &error), 1u);
    CHECK_EQ(chunks[0], 248u);
    CHECK_EQ(planLzChunks(24196u, chunks, 4, &error), 0u); // capacity
}
