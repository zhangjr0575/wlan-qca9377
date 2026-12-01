// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kScanCache.hpp"

namespace Ath10kCore {

void ScanCache::beginScan(uint32_t generation) {
    generation_ = generation;
    scanning_ = true;
    lastStatus_ = Status::NotReady;
}

int ScanCache::findIndex(const MacAddress &bssid) const {
    for (uint32_t i = 0; i < count_; ++i) {
        if (entries_[i].bssid.equals(bssid)) return static_cast<int>(i);
    }
    return -1;
}

bool ScanCache::addOrUpdate(const BssEntry &entry, uint64_t nowMs) {
    if (entry.bssid.isZero()) { ++rejectedZero_; return false; }
    if (entry.bssid.isMulticast()) { ++rejectedMulticast_; return false; }

    int index = findIndex(entry.bssid);
    if (index < 0) {
        if (count_ >= kCapacity) {
            // 淘汰最久未见的条目；如果全部都在本代出现，则拒绝。
            uint32_t oldest = 0;
            uint64_t oldestMs = entries_[0].lastSeenMs;
            for (uint32_t i = 1; i < count_; ++i) {
                if (entries_[i].lastSeenMs < oldestMs) {
                    oldestMs = entries_[i].lastSeenMs;
                    oldest = i;
                }
            }
            if (entries_[oldest].lastGeneration == generation_) { ++rejectedFull_; return false; }
            entries_[oldest] = entry;
            entries_[oldest].firstSeenMs = nowMs;
            entries_[oldest].lastSeenMs = nowMs;
            entries_[oldest].seenCount = 1;
            entries_[oldest].lastGeneration = generation_;
            orderDirty_ = true;
            return true;
        }
        index = static_cast<int>(count_++);
        entries_[index] = entry;
        entries_[index].firstSeenMs = nowMs;
        entries_[index].lastSeenMs = nowMs;
        entries_[index].seenCount = 1;
        entries_[index].lastGeneration = generation_;
        orderDirty_ = true;
        return true;
    }

    BssEntry &dst = entries_[index];
    dst.lastSeenMs = nowMs;
    dst.lastGeneration = generation_;
    ++dst.seenCount;

    // SSID：新条目有 SSID 时覆盖；隐藏 SSID 不覆盖已知 SSID。
    if (entry.ssidLength > 0) {
        dst.ssidLength = entry.ssidLength > kMaxSsidLength
                             ? static_cast<uint8_t>(kMaxSsidLength)
                             : entry.ssidLength;
        copyBytes(dst.ssid, entry.ssid, dst.ssidLength);
        dst.hidden = false;
    } else if (dst.ssidLength == 0) {
        dst.hidden = true;
    }

    // 信道：优先使用 AP 宣告的信道；接收信道只做同频段校验。
    if (entry.channel != 0) {
        dst.channel = entry.channel;
        dst.centerChannel = entry.centerChannel;
        dst.width = entry.width;
        dst.fiveGhz = entry.fiveGhz;
        dst.dfs = entry.dfs;
    }
    if (entry.rxChannel != 0) dst.rxChannel = entry.rxChannel;
    if (entry.rssiDbm != 0 && entry.rssiDbm != -127) dst.rssiDbm = entry.rssiDbm;
    if (entry.snr != 0) dst.snr = entry.snr;
    if (entry.beaconInterval != 0) dst.beaconInterval = entry.beaconInterval;
    if (entry.capability != 0) dst.capability = entry.capability;
    if (entry.rateCount) {
        dst.rateCount = entry.rateCount > sizeof(dst.rates)
                            ? static_cast<uint8_t>(sizeof(dst.rates))
                            : entry.rateCount;
        copyBytes(dst.rates, entry.rates, dst.rateCount);
    }

    if (entry.rsnLength > 0) {
        dst.rsnLength = entry.rsnLength > kMaxRsnIeLength
                            ? static_cast<uint16_t>(kMaxRsnIeLength)
                            : entry.rsnLength;
        copyBytes(dst.rsnIe, entry.rsnIe, dst.rsnLength);
    }
    if (entry.htCap[0] || entry.htCap[1]) copyBytes(dst.htCap, entry.htCap, sizeof(dst.htCap));
    if (entry.vhtCap[0] || entry.vhtCap[1]) copyBytes(dst.vhtCap, entry.vhtCap, sizeof(dst.vhtCap));
    if (entry.htOp[0] || entry.htOp[1]) copyBytes(dst.htOp, entry.htOp, sizeof(dst.htOp));
    if (entry.vhtOp[0] || entry.vhtOp[1]) copyBytes(dst.vhtOp, entry.vhtOp, sizeof(dst.vhtOp));

    dst.supportsWPA2 = dst.supportsWPA2 || entry.supportsWPA2;
    dst.supportsCCMP = dst.supportsCCMP || entry.supportsCCMP;
    dst.supportsTkipGroup = dst.supportsTkipGroup || entry.supportsTkipGroup;

    orderDirty_ = true;
    return true;
}

void ScanCache::finishScan(Status status) {
    scanning_ = false;
    lastStatus_ = status;
    pruneOldGenerations();
    orderDirty_ = true;
}

void ScanCache::pruneOldGenerations() {
    uint32_t out = 0;
    for (uint32_t i = 0; i < count_; ++i) {
        const BssEntry &e = entries_[i];
        // 连续两代未出现则淘汰；当前代刚开始时保留上一代。
        if (e.lastGeneration + 2 < generation_) continue;
        if (out != i) entries_[out] = e;
        ++out;
    }
    count_ = out;
    orderDirty_ = true;
}

void ScanCache::clear() {
    count_ = 0;
    generation_ = 0;
    lastStatus_ = Status::NotReady;
    scanning_ = false;
    orderDirty_ = true;
}

const BssEntry *ScanCache::findByBssid(const MacAddress &bssid) const {
    int index = findIndex(bssid);
    return index < 0 ? nullptr : &entries_[index];
}

const BssEntry *ScanCache::findBySsid(const uint8_t *ssid, uint32_t length) const {
    if (!ssid || length == 0 || length > kMaxSsidLength) return nullptr;
    for (uint32_t i = 0; i < count_; ++i) {
        if (entries_[i].ssidLength == length &&
            compareBytes(entries_[i].ssid, ssid, length) == 0) {
            return &entries_[i];
        }
    }
    return nullptr;
}

const BssEntry *ScanCache::findBySsidAndBssid(const uint8_t *ssid, uint32_t length,
                                               const MacAddress &bssid) const {
    const BssEntry *entry = findByBssid(bssid);
    if (!entry) return nullptr;
    if (length == 0) return entry;
    if (entry->ssidLength != length) return nullptr;
    return compareBytes(entry->ssid, ssid, length) == 0 ? entry : nullptr;
}

void ScanCache::rebuildOrder() {
    for (uint32_t i = 0; i < count_; ++i) order_[i] = i;
    // 插入排序：容量 256，最坏 O(n^2)，但只在缓存变化后的第一次访问执行。
    for (uint32_t i = 1; i < count_; ++i) {
        uint32_t key = order_[i];
        const BssEntry &k = entries_[key];
        int j = static_cast<int>(i) - 1;
        while (j >= 0) {
            const BssEntry &e = entries_[order_[j]];
            bool kBeforeE;
            if (k.rssiDbm != e.rssiDbm) {
                kBeforeE = k.rssiDbm > e.rssiDbm;
            } else if (k.fiveGhz != e.fiveGhz) {
                kBeforeE = k.fiveGhz;
            } else {
                kBeforeE = k.bssid.lessThan(e.bssid);
            }
            if (!kBeforeE) break;
            order_[j + 1] = order_[j];
            --j;
        }
        order_[j + 1] = key;
    }
    orderDirty_ = false;
}

const BssEntry *ScanCache::at(uint32_t index) const {
    if (index >= count_) return nullptr;
    if (orderDirty_) {
        const_cast<ScanCache *>(this)->rebuildOrder();
    }
    return &entries_[order_[index]];
}

uint32_t ScanCache::seenThisGeneration() const {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count_; ++i)
        if (entries_[i].lastGeneration == generation_) ++n;
    return n;
}

} // namespace Ath10kCore