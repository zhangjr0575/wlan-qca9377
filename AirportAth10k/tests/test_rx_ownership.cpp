// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kRxOwnership.hpp"

void testRxOwnership() {
    Ath10k::RXBufferOwnership<8> owners;
    CHECK_EQ(owners.bufferCount(), 8u);
    CHECK_EQ(owners.firmwareOwnedCount(), 0u);
    CHECK_EQ(owners.hostOwnedCount(), 8u);

    // A successful RX_RING_CFG posts the full pool to firmware.
    owners.resetFirmwarePosted();
    CHECK_EQ(owners.firmwareOwnedCount(), 8u);
    CHECK_EQ(owners.hostOwnedCount(), 0u);

    const uint16_t firstBatch[] = {1, 3, 6};
    CHECK(owners.takeFirmwareBatch(firstBatch, 3));
    CHECK_EQ(owners.firmwareOwnedCount(), 5u);
    CHECK_EQ(owners.hostOwnedCount(), 3u);
    CHECK(owners.isHostOwned(1));
    CHECK(owners.isFirmwareOwned(2));

    // A stale/repeated paddr is rejected and cannot change any ownership.
    const uint16_t stale[] = {1};
    CHECK(!owners.takeFirmwareBatch(stale, 1));
    CHECK_EQ(owners.firmwareOwnedCount(), 5u);
    CHECK_EQ(owners.hostOwnedCount(), 3u);

    // Duplicate IDs inside one indication reject the complete batch.
    const uint16_t duplicate[] = {2, 2};
    CHECK(!owners.takeFirmwareBatch(duplicate, 2));
    CHECK(owners.isFirmwareOwned(2));
    CHECK_EQ(owners.firmwareOwnedCount(), 5u);
    CHECK_EQ(owners.hostOwnedCount(), 3u);

    const uint16_t outOfRange[] = {4, 8};
    CHECK(!owners.takeFirmwareBatch(outOfRange, 2));
    CHECK(owners.isFirmwareOwned(4));
    CHECK_EQ(owners.firmwareOwnedCount(), 5u);
    CHECK_EQ(owners.hostOwnedCount(), 3u);

    CHECK(!owners.takeFirmwareBatch(nullptr, 1));
    CHECK(!owners.takeFirmwareBatch(firstBatch, 0));

    // Repost only returns a host-owned buffer to firmware ownership.
    CHECK(owners.repostToFirmware(1));
    CHECK(owners.isFirmwareOwned(1));
    CHECK_EQ(owners.firmwareOwnedCount(), 6u);
    CHECK_EQ(owners.hostOwnedCount(), 2u);
    CHECK(!owners.repostToFirmware(1));
    CHECK(!owners.repostToFirmware(8));

    const uint16_t next[] = {1};
    CHECK(owners.takeFirmwareBatch(next, 1));
    CHECK(owners.isHostOwned(1));

    // Ring reset invalidates all prior host leases and restores the posted pool.
    owners.resetFirmwarePosted();
    CHECK_EQ(owners.firmwareOwnedCount(), 8u);
    CHECK_EQ(owners.hostOwnedCount(), 0u);
    CHECK(owners.isFirmwareOwned(1));
    CHECK(owners.isFirmwareOwned(6));

    // Deferred PADDR retry queue is bounded, FIFO, and rejects duplicate IDs.
    Ath10k::RXPendingQueue<3> pending;
    CHECK(pending.empty());
    CHECK(pending.push(1, 1));
    CHECK(pending.push(2, 8));
    CHECK(pending.push(0, 1));
    CHECK_EQ(pending.count(), 3u);
    CHECK(!pending.push(1, 1));
    CHECK(!pending.push(3, 1));
    Ath10k::RXPendingBuffer item{};
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 1u);
    CHECK_EQ(item.status, 1u);
    CHECK(!pending.contains(1));
    CHECK(pending.push(1, 8)); // wrapped tail
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 2u);
    CHECK_EQ(item.status, 8u);
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 0u);
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 1u);
    CHECK_EQ(item.status, 8u);
    CHECK(!pending.pop(item));
    CHECK(pending.empty());
    CHECK(!pending.push(3, 1));

    CHECK(pending.push(2, 1));
    pending.clear();
    CHECK(pending.empty());
    CHECK(!pending.contains(2));
}
