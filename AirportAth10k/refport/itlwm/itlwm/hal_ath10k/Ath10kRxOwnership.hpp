// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace Ath10k {

// Tracks the ownership contract for the fixed QCA6174/QCA9377 HTT RX pool.
// A PADDR indication transfers an ID from Firmware to Host. The ID may only
// be posted again after the host has finished reading the DMA buffer.
template <uint32_t BufferCount>
class RXBufferOwnership {
    static_assert(BufferCount > 0, "RX ownership pool must not be empty");

public:
    RXBufferOwnership() { resetHostOwned(); }

    // Before the HTT ring is configured, the host owns the entire pool.
    void resetHostOwned() {
        for (uint32_t i = 0; i < BufferCount; ++i)
            firmwareOwned_[i] = false;
        firmwareOwnedCount_ = 0;
        hostOwnedCount_ = BufferCount;
    }

    // Call only after the firmware has accepted the RX ring configuration.
    void resetFirmwarePosted() {
        for (uint32_t i = 0; i < BufferCount; ++i)
            firmwareOwned_[i] = true;
        firmwareOwnedCount_ = BufferCount;
        hostOwnedCount_ = 0;
    }

    bool isFirmwareOwned(uint32_t id) const {
        return id < BufferCount && firmwareOwned_[id];
    }

    bool isHostOwned(uint32_t id) const {
        return id < BufferCount && !firmwareOwned_[id];
    }

    // Validate the complete address list before changing any state. This
    // mirrors ath10k's paddr lookup: stale, repeated, and duplicate addresses
    // must not be treated as newly returned DMA buffers.
    bool takeFirmwareBatch(const uint16_t *ids, uint32_t count) {
        if (!ids || count == 0 || count > BufferCount)
            return false;

        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = ids[i];
            if (id >= BufferCount || !firmwareOwned_[id])
                return false;
            for (uint32_t j = 0; j < i; ++j) {
                if (ids[j] == ids[i])
                    return false;
            }
        }

        for (uint32_t i = 0; i < count; ++i) {
            firmwareOwned_[ids[i]] = false;
            --firmwareOwnedCount_;
            ++hostOwnedCount_;
        }
        return true;
    }

    // Repost is intentionally one-way and only valid for a buffer previously
    // returned by firmware. Call this after ring and index DMA sync succeed.
    bool repostToFirmware(uint32_t id) {
        if (id >= BufferCount || firmwareOwned_[id])
            return false;
        firmwareOwned_[id] = true;
        ++firmwareOwnedCount_;
        --hostOwnedCount_;
        return true;
    }

    // Validate the complete batch before changing any ownership bit.
    bool repostBatch(const uint16_t *ids, uint32_t count) {
        if (!ids || count == 0 || count > BufferCount)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = ids[i];
            if (id >= BufferCount || firmwareOwned_[id])
                return false;
            for (uint32_t j = 0; j < i; ++j)
                if (ids[j] == ids[i])
                    return false;
        }
        for (uint32_t i = 0; i < count; ++i)
            firmwareOwned_[ids[i]] = true;
        firmwareOwnedCount_ += count;
        hostOwnedCount_ -= count;
        return true;
    }

    uint32_t firmwareOwnedCount() const { return firmwareOwnedCount_; }
    uint32_t hostOwnedCount() const { return hostOwnedCount_; }
    uint32_t bufferCount() const { return BufferCount; }

private:
    bool firmwareOwned_[BufferCount]{};
    uint32_t firmwareOwnedCount_ = 0;
    uint32_t hostOwnedCount_ = 0;
};


// RX_MSDU_START decap_format (rx_desc.h): the two-bit value describes
// the payload after firmware decapsulation. Only Native Wi-Fi and Ethernet-II
// are currently wired to the macOS delivery paths.
enum class RXDecapFormat : uint8_t {
    Raw = 0,
    NativeWifi = 1,
    Ethernet2 = 2,
    Ieee8023SnapLlc = 3
};

// WMI INIT resource_config.rx_decap_mode. QCA9377 currently runs Native Wi-Fi
// so ordinary data retains the 802.11 header required by net80211. ath10k may
// still report RAW descriptors in Native-Wi-Fi/Ethernet modes for control
// traffic; Ethernet-II is only expected when Ethernet mode is configured.
enum class RXDecapMode : uint32_t {
    Raw = 0,
    NativeWifi = 1,
    Ethernet = 2
};
static constexpr RXDecapMode kRXDefaultDecapMode = RXDecapMode::NativeWifi;

inline bool rxDecapModeAllowsFormat(RXDecapMode mode, RXDecapFormat format)
{
    if (format == RXDecapFormat::Raw)
        return true;
    switch (mode) {
    case RXDecapMode::Raw:
        return false;
    case RXDecapMode::NativeWifi:
        return format == RXDecapFormat::NativeWifi;
    case RXDecapMode::Ethernet:
        return format == RXDecapFormat::NativeWifi ||
               format == RXDecapFormat::Ethernet2;
    }
    return false;
}

inline RXDecapFormat rxDecapFormatFromInfo(uint32_t msduStartInfo)
{
    return static_cast<RXDecapFormat>((msduStartInfo >> 8) & 0x3u);
}

struct RXMsduBoundary {
    bool first = false;
    bool last = false;
};

// rx_msdu_end_common.info0: FIRST_MSDU=bit 14, LAST_MSDU=bit 15.
// A descriptor is a complete non-aggregated MSDU only when both are set.
inline RXMsduBoundary parseRXMsduBoundary(uint32_t info0)
{
    RXMsduBoundary boundary{};
    boundary.first = (info0 & (1u << 14)) != 0;
    boundary.last = (info0 & (1u << 15)) != 0;
    return boundary;
}

inline bool rxMsduIsStandalone(uint32_t info0)
{
    const RXMsduBoundary boundary = parseRXMsduBoundary(info0);
    return boundary.first && boundary.last;
}

struct RXAMSDUMember {
    uint16_t id = 0;
    uint16_t length = 0;
    uint8_t decapFormat = 0;
};

enum class RXAMSDUAppendResult : uint8_t {
    Pending,  // A group is open and awaits more MSDUs.
    Complete, // A standalone MSDU or a complete A-MSDU is ready.
    Dropped   // Malformed sequence, duplicate ID, format mismatch, or overflow.
};

// Bounded metadata accumulator for ordinary PADDR A-MSDU groups.
// Only append descriptors after their DMA sync and DONE checks have succeeded.
// A completed group remains readable until clear() is called by its consumer.
template <uint32_t MaxMembers>
class RXAMSDUGroup {
    static_assert(MaxMembers > 0, "A-MSDU group capacity must not be empty");
public:
    RXAMSDUAppendResult append(uint16_t id, uint16_t length,
                               uint8_t decapFormat, bool first, bool last) {
        if (length == 0)
            return drop();

        if (first && last) {
            if (count_ != 0)
                return drop();
            members_[0] = RXAMSDUMember{id, length, decapFormat};
            count_ = 1;
            decapFormat_ = decapFormat;
            return RXAMSDUAppendResult::Complete;
        }

        if (first) {
            if (count_ != 0)
                return drop();
            if (!appendMember(id, length, decapFormat))
                return drop();
            decapFormat_ = decapFormat;
            return RXAMSDUAppendResult::Pending;
        }

        // A continuation without an open FIRST_MSDU is never a new frame.
        if (count_ == 0)
            return RXAMSDUAppendResult::Dropped;

        if (decapFormat != decapFormat_ ||
            !appendMember(id, length, decapFormat))
            return drop();

        return last ? RXAMSDUAppendResult::Complete
                    : RXAMSDUAppendResult::Pending;
    }

    uint32_t count() const { return count_; }
    bool empty() const { return count_ == 0; }
    const RXAMSDUMember *member(uint32_t index) const {
        return index < count_ ? &members_[index] : nullptr;
    }
    void clear() {
        count_ = 0;
        decapFormat_ = 0;
    }

private:
    RXAMSDUAppendResult drop() {
        clear();
        return RXAMSDUAppendResult::Dropped;
    }

    bool appendMember(uint16_t id, uint16_t length, uint8_t decapFormat) {
        if (count_ == MaxMembers)
            return false;
        for (uint32_t i = 0; i < count_; ++i)
            if (members_[i].id == id)
                return false;
        members_[count_++] = RXAMSDUMember{id, length, decapFormat};
        return true;
    }

    RXAMSDUMember members_[MaxMembers]{};
    uint32_t count_ = 0;
    uint8_t decapFormat_ = 0;
};

struct RXPaddrHeader {
    uint16_t count = 0;
    uint16_t peerId = 0xffff;
    uint8_t vdevId = 0xff;
    uint8_t tid = 0xff;
    bool offload = false;
    bool fragment = false;
};

struct RXPaddrEntry {
    uint32_t address = 0;
    uint16_t msduLength = 0;
    uint8_t firmwareDescriptor = 0;
    uint8_t reserved = 0;
};

// Validate a descriptor-stripped payload length against its fixed DMA buffer
// window without allowing offset subtraction to underflow.
inline bool rxPayloadWindowValid(uint32_t payloadLength,
                                 uint32_t payloadOffset,
                                 uint32_t bufferBytes,
                                 uint32_t minimumLength) {
    if (payloadOffset > bufferBytes)
        return false;
    return payloadLength >= minimumLength &&
           payloadLength <= bufferBytes - payloadOffset;
}

inline bool rxPaddrEntryDiscarded(bool indicationOffload,
                                  uint8_t firmwareDescriptor) {
    return indicationOffload || (firmwareDescriptor & 0x01u) != 0;
}

// Fragment-marked PADDR indications require PN continuity and multicast
// destination validation before decrypted MPDUs can reach net80211. Until
// the HAL implements those checks, fail closed for the entire indication.
inline bool rxPaddrEntryUnsupported(bool indicationOffload,
                                    bool indicationFragment,
                                    uint8_t firmwareDescriptor) {
    return indicationOffload || indicationFragment ||
           (firmwareDescriptor & 0x01u) != 0;
}

// Explicit PADDR indication header parser. The fragment bit belongs to the
// indication header (byte 9), while discard is carried per address entry.
inline bool parseRXPaddrHeader(const uint8_t *frame, uint32_t bytes,
                               RXPaddrHeader &out) {
    out = RXPaddrHeader{};
    if (!frame || bytes < 16)
        return false;
    const uint32_t count = static_cast<uint32_t>(frame[14]) |
                           (static_cast<uint32_t>(frame[15]) << 8);
    if (!count || count > 64 || 16u + 8u * count > bytes)
        return false;
    out.count = static_cast<uint16_t>(count);
    out.peerId = static_cast<uint16_t>(frame[10]) |
                 (static_cast<uint16_t>(frame[11]) << 8);
    out.vdevId = frame[12];
    out.tid = frame[9] & 0x1fu;
    // HTT_RX_IN_ORD_IND_INFO_OFFLOAD_MASK / FRAG_MASK.
    out.offload = (frame[9] & 0x20u) != 0;
    out.fragment = (frame[9] & 0x40u) != 0;
    return true;
}

inline bool parseRXPaddrEntry(const uint8_t *frame, uint32_t bytes,
                              uint32_t index, RXPaddrEntry &out) {
    out = RXPaddrEntry{};
    if (!frame || bytes < 16 || index >= 64)
        return false;
    const uint32_t count = static_cast<uint32_t>(frame[14]) |
                           (static_cast<uint32_t>(frame[15]) << 8);
    if (!count || count > 64 || index >= count || 16u + 8u * count > bytes)
        return false;
    const uint32_t offset = 16u + 8u * index;
    if (offset > bytes || bytes - offset < 8u)
        return false;
    out.address = static_cast<uint32_t>(frame[offset]) |
                   (static_cast<uint32_t>(frame[offset + 1]) << 8) |
                   (static_cast<uint32_t>(frame[offset + 2]) << 16) |
                   (static_cast<uint32_t>(frame[offset + 3]) << 24);
    out.msduLength = static_cast<uint16_t>(frame[offset + 4]) |
                     (static_cast<uint16_t>(frame[offset + 5]) << 8);
    out.firmwareDescriptor = frame[offset + 6];
    out.reserved = frame[offset + 7];
    return true;
}

struct RXPendingBuffer {
    uint16_t id = 0;
    uint8_t status = 0;
    uint16_t msduLength = 0;
    uint16_t peerId = 0xffff;
    uint8_t vdevId = 0xff;
    uint8_t tid = 0xff;
    bool lastInIndication = false;
};

// Fixed-size, allocation-free retry queue for buffers returned by PADDR before
// the host can observe DONE. Each ID may be queued at most once.
template <uint32_t BufferCount>
class RXPendingQueue {
    static_assert(BufferCount > 0, "RX pending queue must not be empty");

public:
    bool push(uint32_t id, uint8_t status, uint16_t msduLength) {
        if (id >= BufferCount || count_ == BufferCount || pending_[id])
            return false;
        items_[tail_].id = static_cast<uint16_t>(id);
        items_[tail_].status = status;
        items_[tail_].msduLength = msduLength;
        items_[tail_].peerId = 0xffff;
        items_[tail_].vdevId = 0xff;
        items_[tail_].tid = 0xff;
        items_[tail_].lastInIndication = false;
        pending_[id] = true;
        tail_ = (tail_ + 1u) % BufferCount;
        ++count_;
        return true;
    }

    bool pop(RXPendingBuffer &item) {
        if (!count_)
            return false;
        item = items_[head_];
        head_ = (head_ + 1u) % BufferCount;
        --count_;
        if (item.id < BufferCount)
            pending_[item.id] = false;
        return true;
    }

    bool contains(uint32_t id) const {
        return id < BufferCount && pending_[id];
    }

    uint32_t count() const { return count_; }
    bool empty() const { return count_ == 0; }

    void clear() {
        for (uint32_t i = 0; i < BufferCount; ++i)
            pending_[i] = false;
        head_ = tail_ = count_ = 0;
    }

private:
    RXPendingBuffer items_[BufferCount]{};
    bool pending_[BufferCount]{};
    uint32_t head_ = 0;
    uint32_t tail_ = 0;
    uint32_t count_ = 0;
};

 

// Ordered work queue for explicit-PADDR entries. Unlike RXPendingQueue, an
// entry remains at the head while it is not ready: callers may peek repeatedly
// and commit only after the head has completed all DMA/DONE/validation work.
// Batch insertion is atomic so a capacity/duplicate failure cannot enqueue a
// prefix while silently losing the rest of an already-returned PADDR list.
template <uint32_t BufferCount>
class RXOrderedQueue {
    static_assert(BufferCount > 0, "RX ordered queue must not be empty");
public:
    bool canPushBatch(const RXPendingBuffer *items, uint32_t count) const {
        if (!items || count == 0 || count > BufferCount - count_)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = items[i].id;
            if (id >= BufferCount || pending_[id])
                return false;
            for (uint32_t j = 0; j < i; ++j)
                if (items[j].id == id)
                    return false;
        }
        return true;
    }

    bool pushBatch(const RXPendingBuffer *items, uint32_t count) {
        if (!canPushBatch(items, count))
            return false;

        for (uint32_t i = 0; i < count; ++i) {
            items_[tail_] = items[i];
            pending_[items[i].id] = true;
            tail_ = (tail_ + 1u) % BufferCount;
            ++count_;
        }
        return true;
    }

    bool peek(RXPendingBuffer &item) const {
        if (!count_)
            return false;
        item = items_[head_];
        return true;
    }

    // Commit is deliberately head-only. A caller cannot remove a later item
    // while an earlier descriptor is pending or while a group is incomplete.
    bool commitHead(const RXPendingBuffer &expected) {
        if (!count_)
            return false;
        const RXPendingBuffer &head = items_[head_];
        if (head.id != expected.id || head.status != expected.status ||
            head.msduLength != expected.msduLength ||
            head.peerId != expected.peerId || head.vdevId != expected.vdevId ||
            head.tid != expected.tid ||
            head.lastInIndication != expected.lastInIndication)
            return false;
        pending_[head.id] = false;
        head_ = (head_ + 1u) % BufferCount;
        --count_;
        return true;
    }

    bool contains(uint32_t id) const {
        return id < BufferCount && pending_[id];
    }
    uint32_t count() const { return count_; }
    bool empty() const { return count_ == 0; }

    void clear() {
        for (uint32_t i = 0; i < BufferCount; ++i)
            pending_[i] = false;
        head_ = tail_ = count_ = 0;
    }

private:
    RXPendingBuffer items_[BufferCount]{};
    bool pending_[BufferCount]{};
    uint32_t head_ = 0;
    uint32_t tail_ = 0;
    uint32_t count_ = 0;
};

enum class RXIndexSyncResult : uint8_t {
    Published,  // Device visibility is confirmed.
    NotVisible, // Failure is confirmed not to have reached the device; retry is safe.
    Uncertain   // Visibility cannot be determined; quarantine the queued buffers.
};

// Buffers enter this FIFO only after descriptor processing and all CPU reads
// are complete. Queueing alone never changes DMA ownership.
template <uint32_t BufferCount>
class RXRefillQueue {
    static_assert(BufferCount > 0, "RX refill queue must not be empty");
public:
    bool push(uint32_t id) {
        if (poisoned_ || id >= BufferCount || count_ == BufferCount || pending_[id])
            return false;
        items_[tail_] = static_cast<uint16_t>(id);
        pending_[id] = true;
        tail_ = (tail_ + 1u) % BufferCount;
        ++count_;
        return true;
    }
    uint32_t peekBatch(uint16_t *ids, uint32_t maxCount) const {
        if (poisoned_ || !ids || !maxCount)
            return 0;
        const uint32_t n = count_ < maxCount ? count_ : maxCount;
        for (uint32_t i = 0; i < n; ++i)
            ids[i] = items_[(head_ + i) % BufferCount];
        return n;
    }
    // Commit only the exact prefix previously peeked by the serialized worker.
    bool commitBatch(const uint16_t *ids, uint32_t count) {
        if (poisoned_ || !ids || count == 0 || count > count_)
            return false;
        for (uint32_t i = 0; i < count; ++i)
            if (items_[(head_ + i) % BufferCount] != ids[i])
                return false;
        for (uint32_t i = 0; i < count; ++i) {
            pending_[ids[i]] = false;
            head_ = (head_ + 1u) % BufferCount;
            --count_;
        }
        return true;
    }
    bool contains(uint32_t id) const {
        return id < BufferCount && pending_[id];
    }
    uint32_t count() const { return count_; }
    bool empty() const { return count_ == 0; }
    bool poisoned() const { return poisoned_; }
    void poison() { poisoned_ = true; }
    void clear() {
        for (uint32_t i = 0; i < BufferCount; ++i)
            pending_[i] = false;
        head_ = tail_ = count_ = 0;
        poisoned_ = false;
    }
private:
    uint16_t items_[BufferCount]{};
    bool pending_[BufferCount]{};
    uint32_t head_ = 0;
    uint32_t tail_ = 0;
    uint32_t count_ = 0;
    bool poisoned_ = false;
};

// Publisher contract: distinguish a confirmed non-visible failure from an
// uncertain publication. Uncertain batches are quarantined until ring reset.
template <uint32_t BufferCount, uint32_t MaxBatch, typename Publisher>
bool publishRXRefillBatch(RXRefillQueue<BufferCount> &queue,
                          RXBufferOwnership<BufferCount> &ownership,
                          Publisher &publisher,
                          uint32_t &writeIndex,
                          uint32_t ringEntries) {
    static_assert(MaxBatch > 0, "RX refill batch must not be empty");
    if (!ringEntries || (ringEntries & (ringEntries - 1u)))
        return false;
    uint16_t ids[MaxBatch]{};
    const uint32_t count = queue.peekBatch(ids, MaxBatch);
    if (!count)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        if (!ownership.isHostOwned(ids[i]))
            return false;
        for (uint32_t j = 0; j < i; ++j)
            if (ids[j] == ids[i])
                return false;
    }
    const uint32_t nextIndex = (writeIndex + count) & (ringEntries - 1u);
    if (!publisher.canPublish(ids, count, writeIndex, ringEntries))
        return false;
    if (!publisher.writeRing(ids, count, writeIndex, ringEntries))
        return false;
    if (!publisher.syncRing())
        return false;
    if (!publisher.writeIndex(nextIndex))
        return false;
    const RXIndexSyncResult indexResult = publisher.syncIndex();
    if (indexResult == RXIndexSyncResult::Uncertain) {
        queue.poison();
        return false;
    }
    if (indexResult != RXIndexSyncResult::Published)
        return false;
    // Serialized worker: the queue prefix and host ownership were prevalidated.
    if (!queue.commitBatch(ids, count))
        return false;
    if (!ownership.repostBatch(ids, count))
        return false;
    writeIndex = nextIndex;
    return true;
}

} // namespace Ath10k
