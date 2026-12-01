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

    uint32_t firmwareOwnedCount() const { return firmwareOwnedCount_; }
    uint32_t hostOwnedCount() const { return hostOwnedCount_; }
    uint32_t bufferCount() const { return BufferCount; }

private:
    bool firmwareOwned_[BufferCount]{};
    uint32_t firmwareOwnedCount_ = 0;
    uint32_t hostOwnedCount_ = 0;
};

} // namespace Ath10k
