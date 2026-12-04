// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
namespace Ath10k {
static constexpr uint32_t kPeerMapMaxIds = 1u << 11;
struct PeerMapRecord { uint8_t vdevId = 0xff; uint8_t mac[6] = {}; };
enum class PeerMapInsertResult : uint8_t { Added, Duplicate, InvalidId, Conflict, Poisoned };
enum class PeerMapRemoveResult : uint8_t { Removed, Unknown, InvalidId, Poisoned };

// A peer delete may complete only after the current thread owned the pump,
// the CE1 two-packet budget did not truncate its current backlog, and the
// peer tracker is empty. Ordinary RX/TX activity is allowed in the same pass.
inline bool peerDeleteCanComplete(bool peerStillMapped, bool pumpBusy,
                                  bool ce1BudgetExhausted)
{
    return !peerStillMapped && !pumpBusy && !ce1BudgetExhausted;
}

// Fixed-size mirror of the firmware peer-id map. The caller serializes every
// operation with its RX/TX state lock; this helper performs no allocation.
template <uint32_t MaxPeerIds>
class PeerMapTracker {
    static_assert(MaxPeerIds > 0 && MaxPeerIds <= 0xffffu,
                  "peer-id tracker capacity must fit the HTT peer-id field");
public:
    PeerMapInsertResult map(uint16_t id, uint8_t vdevId, const uint8_t *mac) {
        if (poisoned_) return PeerMapInsertResult::Poisoned;
        if (!mac || id >= MaxPeerIds) { poisoned_ = true; return PeerMapInsertResult::InvalidId; }
        Entry &entry = entries_[id];
        if (entry.mapped) {
            if (entry.vdevId == vdevId && macEqual(entry.mac, mac))
                return PeerMapInsertResult::Duplicate;
            poisoned_ = true;
            return PeerMapInsertResult::Conflict;
        }
        entry.mapped = true;
        entry.vdevId = vdevId;
        copyMac(entry.mac, mac);
        ++mappedCount_;
        return PeerMapInsertResult::Added;
    }

    PeerMapRemoveResult unmap(uint16_t id, PeerMapRecord *removed = nullptr) {
        if (poisoned_) return PeerMapRemoveResult::Poisoned;
        if (id >= MaxPeerIds) { poisoned_ = true; return PeerMapRemoveResult::InvalidId; }
        Entry &entry = entries_[id];
        if (!entry.mapped) return PeerMapRemoveResult::Unknown;
        if (removed) { removed->vdevId = entry.vdevId; copyMac(removed->mac, entry.mac); }
        entry = Entry{};
        --mappedCount_;
        return PeerMapRemoveResult::Removed;
    }

    bool hasMac(const uint8_t *mac, uint8_t vdevId = 0xff) const {
        // A poisoned map cannot prove that the peer has been deleted.
        if (poisoned_ || !mac) return poisoned_;
        for (uint32_t i = 0; i < MaxPeerIds; ++i) {
            const Entry &entry = entries_[i];
            if (entry.mapped && (vdevId == 0xff || entry.vdevId == vdevId) &&
                macEqual(entry.mac, mac)) return true;
        }
        return false;
    }

    uint32_t countForMac(const uint8_t *mac, uint8_t vdevId = 0xff) const {
        if (poisoned_ || !mac) return 0;
        uint32_t count = 0;
        for (uint32_t i = 0; i < MaxPeerIds; ++i) {
            const Entry &entry = entries_[i];
            if (entry.mapped && (vdevId == 0xff || entry.vdevId == vdevId) &&
                macEqual(entry.mac, mac)) ++count;
        }
        return count;
    }

    bool findByMac(const uint8_t *mac, uint8_t vdevId,
                   uint16_t &id, uint8_t &matchedVdev) const {
        if (poisoned_ || !mac) return false;
        for (uint32_t i = 0; i < MaxPeerIds; ++i) {
            const Entry &entry = entries_[i];
            if (entry.mapped && (vdevId == 0xff || entry.vdevId == vdevId) &&
                macEqual(entry.mac, mac)) {
                id = static_cast<uint16_t>(i);
                matchedVdev = entry.vdevId;
                return true;
            }
        }
        return false;
    }

    uint32_t mappedCount() const { return mappedCount_; }
    bool poisoned() const { return poisoned_; }
    void clear() {
        for (uint32_t i = 0; i < MaxPeerIds; ++i) entries_[i] = Entry{};
        mappedCount_ = 0;
        poisoned_ = false;
    }

private:
    struct Entry { uint8_t vdevId = 0xff; uint8_t mac[6] = {}; bool mapped = false; };
    static bool macEqual(const uint8_t *a, const uint8_t *b) {
        if (!a || !b) return false;
        for (uint32_t i = 0; i < 6; ++i) if (a[i] != b[i]) return false;
        return true;
    }
    static void copyMac(uint8_t *dst, const uint8_t *src) {
        for (uint32_t i = 0; i < 6; ++i) dst[i] = src[i];
    }
    Entry entries_[MaxPeerIds]{};
    uint32_t mappedCount_ = 0;
    bool poisoned_ = false;
};
} // namespace Ath10k
