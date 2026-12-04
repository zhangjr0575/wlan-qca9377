// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kRxOwnership.hpp"
#include "Ath10kPeerMap.hpp"

struct FakeRXRefillPublisher {
    uint16_t ring[8]{};
    uint32_t ringWriteCount = 0;
    uint32_t ringSyncCount = 0;
    uint32_t indexWriteCount = 0;
    uint32_t indexSyncCount = 0;
    uint32_t stagedIndex = 0;
    uint32_t visibleIndex = 0;
    bool failRingSync = false;
    bool failIndexSync = false;

    bool canPublish(const uint16_t *, uint32_t count,
                    uint32_t, uint32_t entries) const {
        return count <= entries;
    }
    bool writeRing(const uint16_t *ids, uint32_t count,
                   uint32_t start, uint32_t entries) {
        ++ringWriteCount;
        for (uint32_t i = 0; i < count; ++i)
            ring[(start + i) & (entries - 1u)] = ids[i];
        return true;
    }
    bool syncRing() {
        ++ringSyncCount;
        return !failRingSync;
    }
    bool writeIndex(uint32_t index) {
        ++indexWriteCount;
        stagedIndex = index;
        return true;
    }
    Ath10k::RXIndexSyncResult syncIndex() {
        ++indexSyncCount;
        if (failIndexSync)
            return Ath10k::RXIndexSyncResult::NotVisible;
        visibleIndex = stagedIndex;
        return Ath10k::RXIndexSyncResult::Published;
    }
};

void testRxPaddrHeader() {
    uint8_t frame[16 + 8 * 2]{};
    Ath10k::RXPaddrHeader header{};

    CHECK(!Ath10k::parseRXPaddrHeader(nullptr, sizeof(frame), header));
    CHECK(!Ath10k::parseRXPaddrHeader(frame, 15, header));

    // Count is LE16 at bytes 14..15; offload / fragment are info byte 9 bits 5 / 6.
    frame[9] = 0x03; // TID 3
    frame[10] = 0x34; frame[11] = 0x12; // peer ID 0x1234
    frame[12] = 7; // vdev ID
    frame[14] = 2;
    frame[15] = 0;
    CHECK(!Ath10k::parseRXPaddrHeader(frame, sizeof(frame) - 1, header));
    CHECK(Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    CHECK_EQ(header.count, 2u);
    CHECK_EQ(header.peerId, 0x1234u);
    CHECK_EQ(header.vdevId, 7u);
    CHECK_EQ(header.tid, 3u);
    CHECK(!header.fragment);

    frame[9] = 0x40;
    CHECK(Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    CHECK(header.fragment);

    frame[14] = 0;
    frame[15] = 0;
    CHECK(!Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    frame[14] = 65;
    CHECK(!Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));

    // PADDR entry: LE32 address, LE16 MSDU length, firmware descriptor, reserved.
    frame[14] = 1;
    frame[15] = 0;
    frame[16] = 0x78; frame[17] = 0x56; frame[18] = 0x34; frame[19] = 0x12;
    frame[20] = 0x34; frame[21] = 0x02; frame[22] = 0x01; frame[23] = 0xa5;
    Ath10k::RXPaddrEntry entry{};
    CHECK(Ath10k::parseRXPaddrEntry(frame, sizeof(frame), 0, entry));
    CHECK_EQ(entry.address, 0x12345678u);
    CHECK_EQ(entry.msduLength, 0x0234u);
    CHECK_EQ(entry.firmwareDescriptor, 1u);
    CHECK_EQ(entry.reserved, 0xa5u);
    CHECK(!Ath10k::parseRXPaddrEntry(frame, sizeof(frame), 1, entry));
}

void testRxPaddrHeaderFlags() {
    uint8_t frame[24]{};
    frame[14] = 1;
    frame[9] = 0x20;
    Ath10k::RXPaddrHeader header{};
    CHECK(Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    CHECK(header.offload);
    CHECK(!header.fragment);

    frame[9] = 0x40;
    CHECK(Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    CHECK(!header.offload);
    CHECK(header.fragment);

    frame[9] = 0x60;
    CHECK(Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    CHECK(header.offload);
    CHECK(header.fragment);

    frame[9] = 0;
    CHECK(Ath10k::parseRXPaddrHeader(frame, sizeof(frame), header));
    CHECK(!header.offload);
    CHECK(!header.fragment);
}

void testRxPaddrDiscardDecision() {
    CHECK(!Ath10k::rxPaddrEntryDiscarded(false, 0x00));
    CHECK(Ath10k::rxPaddrEntryDiscarded(false, 0x01));
    CHECK(!Ath10k::rxPaddrEntryDiscarded(false, 0x02));
    CHECK(Ath10k::rxPaddrEntryDiscarded(true, 0x00));
    CHECK(Ath10k::rxPaddrEntryDiscarded(true, 0x01));

    CHECK(!Ath10k::rxPaddrEntryUnsupported(false, false, 0x00));
    CHECK(Ath10k::rxPaddrEntryUnsupported(false, true, 0x00));
    CHECK(Ath10k::rxPaddrEntryUnsupported(true, false, 0x00));
    CHECK(Ath10k::rxPaddrEntryUnsupported(false, false, 0x01));
}

void testRxDecapFormat() {
    using Format = Ath10k::RXDecapFormat;
    using Mode = Ath10k::RXDecapMode;
    CHECK_EQ(static_cast<uint32_t>(Ath10k::kRXDefaultDecapMode), 1u);
    CHECK(Ath10k::rxDecapModeAllowsFormat(Mode::NativeWifi, Format::Raw));
    CHECK(Ath10k::rxDecapModeAllowsFormat(Mode::NativeWifi, Format::NativeWifi));
    CHECK(!Ath10k::rxDecapModeAllowsFormat(Mode::NativeWifi, Format::Ethernet2));
    CHECK(!Ath10k::rxDecapModeAllowsFormat(Mode::NativeWifi, Format::Ieee8023SnapLlc));
    CHECK(Ath10k::rxDecapModeAllowsFormat(Mode::Ethernet, Format::Raw));
    CHECK(Ath10k::rxDecapModeAllowsFormat(Mode::Ethernet, Format::NativeWifi));
    CHECK(Ath10k::rxDecapModeAllowsFormat(Mode::Ethernet, Format::Ethernet2));
    CHECK(!Ath10k::rxDecapModeAllowsFormat(Mode::Ethernet, Format::Ieee8023SnapLlc));
    CHECK(Ath10k::rxDecapModeAllowsFormat(Mode::Raw, Format::Raw));
    CHECK(!Ath10k::rxDecapModeAllowsFormat(Mode::Raw, Format::NativeWifi));

    CHECK(Ath10k::rxDecapFormatFromInfo(0u) == Ath10k::RXDecapFormat::Raw);
    CHECK(Ath10k::rxDecapFormatFromInfo(1u << 8) == Ath10k::RXDecapFormat::NativeWifi);
    CHECK(Ath10k::rxDecapFormatFromInfo(2u << 8) == Ath10k::RXDecapFormat::Ethernet2);
    CHECK(Ath10k::rxDecapFormatFromInfo(3u << 8) == Ath10k::RXDecapFormat::Ieee8023SnapLlc);
    // Neighboring descriptor bits must not affect the two-bit decap selector.
    CHECK(Ath10k::rxDecapFormatFromInfo((2u << 8) | 0xfffffcffu) ==
          Ath10k::RXDecapFormat::Ethernet2);
}

void testRxMsduBoundary() {
    const uint32_t firstOnly = 1u << 14;
    const uint32_t lastOnly = 1u << 15;
    const uint32_t both = firstOnly | lastOnly;

    Ath10k::RXMsduBoundary boundary = Ath10k::parseRXMsduBoundary(0);
    CHECK(!boundary.first);
    CHECK(!boundary.last);
    CHECK(!Ath10k::rxMsduIsStandalone(0));

    boundary = Ath10k::parseRXMsduBoundary(firstOnly);
    CHECK(boundary.first);
    CHECK(!boundary.last);
    CHECK(!Ath10k::rxMsduIsStandalone(firstOnly));

    boundary = Ath10k::parseRXMsduBoundary(lastOnly);
    CHECK(!boundary.first);
    CHECK(boundary.last);
    CHECK(!Ath10k::rxMsduIsStandalone(lastOnly));

    boundary = Ath10k::parseRXMsduBoundary(both);
    CHECK(boundary.first);
    CHECK(boundary.last);
    CHECK(Ath10k::rxMsduIsStandalone(both));

    // Other info0 fields (reported MPDU length, error bits) do not alter
    // FIRST/LAST interpretation.
    CHECK(Ath10k::rxMsduIsStandalone(both | 0x40003fffu));
}


void testRxAMSDUGroup() {
    using Result = Ath10k::RXAMSDUAppendResult;
    Ath10k::RXAMSDUGroup<4> group;

    // A standalone MSDU completes immediately and retains its metadata.
    CHECK(group.append(7, 120, 1, true, true) == Result::Complete);
    CHECK_EQ(group.count(), 1u);
    CHECK(group.member(0) != nullptr);
    CHECK_EQ(group.member(0)->id, 7u);
    CHECK_EQ(group.member(0)->length, 120u);
    CHECK_EQ(group.member(0)->decapFormat, 1u);
    group.clear();

    // FIRST, middle and LAST are appended in-order; the production worker
    // additionally enforces the final-entry marker on each PADDR indication.
    CHECK(group.append(1, 100, 1, true, false) == Result::Pending);
    CHECK(group.append(2, 80, 1, false, false) == Result::Pending);
    CHECK(group.append(3, 60, 1, false, true) == Result::Complete);
    CHECK_EQ(group.count(), 3u);
    CHECK_EQ(group.member(1)->id, 2u);
    CHECK_EQ(group.member(2)->length, 60u);
    group.clear();

    // A completed group can be followed by another group in one indication.
    CHECK(group.append(4, 64, 2, true, false) == Result::Pending);
    CHECK(group.append(5, 64, 2, false, true) == Result::Complete);
    group.clear();
    CHECK(group.append(6, 72, 2, true, true) == Result::Complete);
    CHECK_EQ(group.count(), 1u);
    group.clear();

    // Continuation without FIRST, duplicate IDs, nested FIRST, and overflow
    // fail closed and leave no partial group available for delivery.
    CHECK(group.append(8, 80, 1, false, true) == Result::Dropped);
    CHECK(group.empty());
    CHECK(group.append(9, 80, 1, true, false) == Result::Pending);
    CHECK(group.append(9, 70, 1, false, true) == Result::Dropped);
    CHECK(group.empty());
    CHECK(group.append(10, 80, 1, true, false) == Result::Pending);
    CHECK(group.append(11, 80, 1, true, false) == Result::Dropped);
    CHECK(group.empty());

    CHECK(group.append(12, 80, 1, true, false) == Result::Pending);
    CHECK(group.append(13, 80, 1, false, false) == Result::Pending);
    CHECK(group.append(14, 80, 1, false, false) == Result::Pending);
    CHECK(group.append(15, 80, 1, false, false) == Result::Pending);
    CHECK(group.append(16, 80, 1, false, true) == Result::Dropped);
    CHECK(group.empty());

    // Explicit reset discards an incomplete cross-indication group.
    CHECK(group.append(17, 80, 1, true, false) == Result::Pending);
    group.clear();
    CHECK(group.empty());
    CHECK(group.append(18, 80, 1, false, true) == Result::Dropped);

    // Members from one MPDU must retain one decapsulation contract.
    CHECK(group.append(19, 80, 1, true, false) == Result::Pending);
    CHECK(group.append(20, 80, 2, false, true) == Result::Dropped);
    CHECK(group.empty());
    CHECK(group.append(21, 0, 1, true, true) == Result::Dropped);
    CHECK(group.empty());
}

void testPeerMapTracker() {
    // Third predicate is CE1 backlog saturation, not any RX/TX activity.
    CHECK(Ath10k::peerDeleteCanComplete(false, false, false));
    CHECK(!Ath10k::peerDeleteCanComplete(true, false, false));
    CHECK(!Ath10k::peerDeleteCanComplete(false, true, false));
    CHECK(!Ath10k::peerDeleteCanComplete(false, false, true));
    CHECK(!Ath10k::peerDeleteCanComplete(true, true, true));

    using Insert = Ath10k::PeerMapInsertResult;
    using Remove = Ath10k::PeerMapRemoveResult;
    Ath10k::PeerMapTracker<8> peers;
    const uint8_t apA[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t apB[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    CHECK(peers.map(3, 1, apA) == Insert::Added);
    CHECK(peers.map(5, 1, apA) == Insert::Added);
    CHECK(peers.map(7, 1, apB) == Insert::Added);
    CHECK_EQ(peers.mappedCount(), 3u);
    CHECK(peers.hasMac(apA, 1));
    CHECK(peers.hasMac(apB, 1));
    CHECK(!peers.hasMac(apA, 2));
    CHECK_EQ(peers.countForMac(apA, 1), 2u);
    CHECK(peers.map(3, 1, apA) == Insert::Duplicate);
    CHECK_EQ(peers.mappedCount(), 3u);
    Ath10k::PeerMapRecord removed{};
    CHECK(peers.unmap(3, &removed) == Remove::Removed);
    CHECK_EQ(removed.vdevId, 1u);
    CHECK(removed.mac[0] == apA[0]);
    CHECK(peers.hasMac(apA, 1));
    CHECK_EQ(peers.countForMac(apA, 1), 1u);
    CHECK(peers.unmap(5, nullptr) == Remove::Removed);
    CHECK(!peers.hasMac(apA, 1));
    CHECK(peers.hasMac(apB, 1));
    CHECK(peers.unmap(5, nullptr) == Remove::Unknown);
    uint16_t foundId = 0;
    uint8_t foundVdev = 0xff;
    CHECK(peers.findByMac(apB, 1, foundId, foundVdev));
    CHECK_EQ(foundId, 7u);
    CHECK_EQ(foundVdev, 1u);
    CHECK(peers.map(8, 1, apA) == Insert::InvalidId);
    CHECK(peers.poisoned());
    CHECK(peers.hasMac(apB, 1));
    peers.clear();
    CHECK(!peers.poisoned());
    CHECK_EQ(peers.mappedCount(), 0u);
    CHECK(peers.map(2, 1, apA) == Insert::Added);
    CHECK(peers.map(2, 1, apB) == Insert::Conflict);
    CHECK(peers.poisoned());
    peers.clear();
    CHECK(peers.map(2, 1, apB) == Insert::Added);
    CHECK(peers.unmap(8, nullptr) == Remove::InvalidId);
    CHECK(peers.poisoned());
}

void testRxPayloadWindow() {
    constexpr uint32_t bufferBytes = 2048;
    constexpr uint32_t payloadOffset = 300;
    CHECK(!Ath10k::rxPayloadWindowValid(23, payloadOffset, bufferBytes, 24));
    CHECK(Ath10k::rxPayloadWindowValid(24, payloadOffset, bufferBytes, 24));
    CHECK(Ath10k::rxPayloadWindowValid(
        bufferBytes - payloadOffset, payloadOffset, bufferBytes, 24));
    CHECK(!Ath10k::rxPayloadWindowValid(
        bufferBytes - payloadOffset + 1, payloadOffset, bufferBytes, 24));
    CHECK(!Ath10k::rxPayloadWindowValid(24, bufferBytes + 1, bufferBytes, 24));
    CHECK(!Ath10k::rxPayloadWindowValid(24, payloadOffset, 299, 24));
}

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
    CHECK(pending.push(1, 1, 100));
    CHECK(pending.push(2, 8, 200));
    CHECK(pending.push(0, 1, 300));
    CHECK_EQ(pending.count(), 3u);
    CHECK(!pending.push(1, 1, 100));
    CHECK(!pending.push(3, 1, 500));
    Ath10k::RXPendingBuffer item{};
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 1u);
    CHECK_EQ(item.status, 1u);
    CHECK_EQ(item.msduLength, 100u);
    CHECK(!pending.contains(1));
    CHECK(pending.push(1, 8, 400)); // wrapped tail
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 2u);
    CHECK_EQ(item.status, 8u);
    CHECK_EQ(item.msduLength, 200u);
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 0u);
    CHECK(pending.pop(item));
    CHECK_EQ(item.id, 1u);
    CHECK_EQ(item.status, 8u);
    CHECK_EQ(item.msduLength, 400u);
    CHECK(!pending.pop(item));
    CHECK(pending.empty());
    CHECK(!pending.push(3, 1, 500));

    CHECK(pending.push(2, 1, 123));
    pending.clear();
    CHECK(pending.empty());

    CHECK(!pending.contains(2));

    // Ordered PADDR work queue: an unready head remains in place and
    // prevents later entries from being committed out of indication order.
    Ath10k::RXOrderedQueue<3> ordered;
    const Ath10k::RXPendingBuffer orderedBatch[] = {
        {1, 1, 101}, {2, 1, 202}, {0, 8, 303}
    };
    CHECK(ordered.canPushBatch(orderedBatch, 3));
    CHECK(!ordered.canPushBatch(orderedBatch, 4));
    CHECK(ordered.pushBatch(orderedBatch, 3));
    CHECK_EQ(ordered.count(), 3u);
    // Reject an ID already present in the live queue, without mutation.
    const Ath10k::RXPendingBuffer alreadyQueued[] = {{1, 8, 999}};
    CHECK(!ordered.canPushBatch(alreadyQueued, 1));
    CHECK_EQ(ordered.count(), 3u);
    CHECK(!ordered.pushBatch(orderedBatch, 1)); // capacity, no partial insert
    Ath10k::RXPendingBuffer head{};
    CHECK(ordered.peek(head));
    CHECK_EQ(head.id, 1u);
    CHECK(!ordered.commitHead(orderedBatch[1])); // cannot skip the head
    Ath10k::RXPendingBuffer wrongContext = orderedBatch[0];
    wrongContext.peerId = 9;
    CHECK(!ordered.commitHead(wrongContext));
    Ath10k::RXPendingBuffer wrongBoundary = orderedBatch[0];
    wrongBoundary.lastInIndication = true;
    CHECK(!ordered.commitHead(wrongBoundary));
    CHECK_EQ(ordered.count(), 3u);
    CHECK(ordered.peek(head)); // a pending head remains observable
    CHECK_EQ(head.id, 1u);
    CHECK(ordered.commitHead(orderedBatch[0]));
    CHECK(!ordered.contains(1));
    CHECK(ordered.peek(head));
    CHECK_EQ(head.id, 2u);
    CHECK(ordered.commitHead(orderedBatch[1]));
    CHECK(ordered.commitHead(orderedBatch[2]));
    CHECK(ordered.empty());
    CHECK(!ordered.commitHead(orderedBatch[2]));

    // Wraparound preserves order; duplicate validation is batch-atomic.
    const Ath10k::RXPendingBuffer wrapA[] = {{0, 1, 10}, {1, 1, 11}};
    CHECK(ordered.pushBatch(wrapA, 2));
    CHECK(ordered.commitHead(wrapA[0]));
    const Ath10k::RXPendingBuffer wrapB[] = {{2, 1, 12}, {0, 8, 13}};
    CHECK(ordered.pushBatch(wrapB, 2));
    CHECK(ordered.peek(head));
    CHECK_EQ(head.id, 1u);
    CHECK(ordered.commitHead(wrapA[1]));
    CHECK(ordered.peek(head));
    CHECK_EQ(head.id, 2u);
    CHECK(ordered.commitHead(wrapB[0]));
    CHECK(ordered.peek(head));
    CHECK_EQ(head.id, 0u);
    CHECK(ordered.commitHead(wrapB[1]));
    const Ath10k::RXPendingBuffer duplicateBatch[] = {
        {1, 1, 1}, {1, 1, 2}
    };
    CHECK(!ordered.pushBatch(duplicateBatch, 2));
    CHECK(ordered.empty());
    CHECK(!ordered.contains(1));
    CHECK(ordered.pushBatch(wrapA, 2));
    ordered.clear();
    CHECK(ordered.empty());
    CHECK(!ordered.contains(0));
    CHECK(!ordered.peek(head));

    // Processed buffers wait in a separate FIFO; peeking is non-destructive.
    Ath10k::RXBufferOwnership<8> refillOwners;
    refillOwners.resetFirmwarePosted();
    const uint16_t returned[] = {6, 7, 0, 1, 2};
    CHECK(refillOwners.takeFirmwareBatch(returned, 5));
    Ath10k::RXRefillQueue<8> refill;
    CHECK(refill.push(6));
    CHECK(refill.push(7));
    CHECK(refill.push(0));
    CHECK(refill.push(1));
    CHECK(refill.push(2));
    CHECK(!refill.push(6));
    CHECK(!refill.push(8));
    uint16_t peeked[3]{};
    CHECK_EQ(refill.peekBatch(peeked, 3), 3u);
    CHECK_EQ(peeked[0], 6u);
    CHECK_EQ(peeked[1], 7u);
    CHECK_EQ(peeked[2], 0u);
    CHECK_EQ(refill.count(), 5u);
    CHECK(refill.contains(6));

    // Ring-sync failure must not commit queue, ownership, or producer index.
    FakeRXRefillPublisher ringFail;
    ringFail.failRingSync = true;
    uint32_t producer = 7;
    CHECK((!Ath10k::publishRXRefillBatch<8, 3>(
        refill, refillOwners, ringFail, producer, 8)));
    CHECK_EQ(ringFail.ringSyncCount, 1u);
    CHECK_EQ(ringFail.indexWriteCount, 0u);
    CHECK_EQ(refill.count(), 5u);
    CHECK(refillOwners.isHostOwned(6));
    CHECK_EQ(refillOwners.hostOwnedCount(), 5u);
    CHECK_EQ(producer, 7u);

    // Index-sync failure is retryable only under the explicit fake DMA contract.
    FakeRXRefillPublisher indexFail;
    indexFail.failIndexSync = true;
    CHECK((!Ath10k::publishRXRefillBatch<8, 2>(
        refill, refillOwners, indexFail, producer, 8)));
    CHECK_EQ(indexFail.ringSyncCount, 1u);
    CHECK_EQ(indexFail.indexSyncCount, 1u);
    CHECK_EQ(indexFail.visibleIndex, 0u);
    CHECK_EQ(refill.count(), 5u);
    CHECK(refillOwners.isHostOwned(6));
    CHECK_EQ(producer, 7u);

    // If the index sync result is ambiguous, quarantine the FIFO: never retry
    // buffers that firmware may already have observed. Only a ring reset clears it.
    struct UncertainPublisher : FakeRXRefillPublisher {
        Ath10k::RXIndexSyncResult syncIndex() {
            ++indexSyncCount;
            return Ath10k::RXIndexSyncResult::Uncertain;
        }
    } uncertain;
    Ath10k::RXBufferOwnership<2> uncertainOwners;
    uncertainOwners.resetFirmwarePosted();
    const uint16_t uncertainIds[] = {0, 1};
    CHECK(uncertainOwners.takeFirmwareBatch(uncertainIds, 2));
    Ath10k::RXRefillQueue<2> uncertainQueue;
    CHECK(uncertainQueue.push(0));
    CHECK(uncertainQueue.push(1));
    uint32_t uncertainProducer = 0;
    CHECK((!Ath10k::publishRXRefillBatch<2, 2>(
        uncertainQueue, uncertainOwners, uncertain, uncertainProducer, 8)));
    CHECK(uncertainQueue.poisoned());
    CHECK_EQ(uncertainQueue.count(), 2u);
    CHECK_EQ(uncertainQueue.peekBatch(peeked, 2), 0u);
    CHECK(!uncertainQueue.push(0));
    CHECK(uncertainOwners.isHostOwned(0));
    CHECK(uncertainOwners.isHostOwned(1));
    uncertainQueue.clear(); // only a completed ring reset may re-arm this queue
    CHECK(!uncertainQueue.poisoned());
    CHECK(uncertainQueue.empty());

    // Successful retry publishes in FIFO order, one sync per DMA object.
    indexFail.failIndexSync = false;
    CHECK((Ath10k::publishRXRefillBatch<8, 2>(
        refill, refillOwners, indexFail, producer, 8)));
    CHECK_EQ(indexFail.ringSyncCount, 2u);
    CHECK_EQ(indexFail.indexSyncCount, 2u);
    CHECK_EQ(indexFail.ring[7], 6u);
    CHECK_EQ(indexFail.ring[0], 7u);
    CHECK_EQ(indexFail.visibleIndex, 1u);
    CHECK_EQ(producer, 1u);
    CHECK_EQ(refill.count(), 3u);
    CHECK(refillOwners.isFirmwareOwned(6));
    CHECK(refillOwners.isFirmwareOwned(7));
    CHECK(refillOwners.isHostOwned(0));

    // A second bounded batch wraps the queue and producer ring correctly.
    CHECK((Ath10k::publishRXRefillBatch<8, 3>(
        refill, refillOwners, indexFail, producer, 8)));
    CHECK_EQ(indexFail.ring[1], 0u);
    CHECK_EQ(indexFail.ring[2], 1u);
    CHECK_EQ(indexFail.ring[3], 2u);
    CHECK_EQ(indexFail.ringSyncCount, 3u);
    CHECK_EQ(indexFail.indexSyncCount, 3u);
    CHECK_EQ(producer, 4u);
    CHECK(refill.empty());
    CHECK_EQ(refillOwners.hostOwnedCount(), 0u);
    CHECK_EQ(refillOwners.firmwareOwnedCount(), 8u);

    // Queue reset clears membership and supports reuse.
    CHECK(refill.push(3));
    refill.clear();
    CHECK(refill.empty());
    CHECK(!refill.contains(3));
}


