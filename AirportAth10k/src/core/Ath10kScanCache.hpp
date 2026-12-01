// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// BSS 扫描缓存：去重、合并、老化、排序。纯 C++，可在宿主机测试。

#pragma once

#include "Ath10kTypes.hpp"

namespace Ath10kCore {

class ScanCache {
public:
    ScanCache() = default;

    // 开始一代新的扫描。旧条目保留，直到 finishScan() 后按代淘汰。
    void beginScan(uint32_t generation);

    // 插入或合并一条 BSS。返回 false 表示参数非法或缓存已满且无法淘汰。
    bool addOrUpdate(const BssEntry &entry, uint64_t nowMs);

    // 结束扫描。status 仅用于记录；缓存会淘汰连续两代未出现的条目。
    void finishScan(Status status);

    void clear();

    uint32_t generation() const { return generation_; }
    Status lastStatus() const { return lastStatus_; }
    uint32_t size() const { return count_; }
    bool isScanning() const { return scanning_; }

    // 按 RSSI 降序、5GHz 优先、BSSID 字典序排序后的第 index 条。
    const BssEntry *at(uint32_t index) const;

    const BssEntry *findByBssid(const MacAddress &bssid) const;
    const BssEntry *findBySsid(const uint8_t *ssid, uint32_t length) const;
    const BssEntry *findBySsidAndBssid(const uint8_t *ssid, uint32_t length,
                                       const MacAddress &bssid) const;

    // 最近一次扫描中看到的条目数（用于 UI/诊断）。
    uint32_t seenThisGeneration() const;

    // 诊断计数：入库阶段拒绝的 BSS 数量。
    uint32_t rejectedZero() const { return rejectedZero_; }
    uint32_t rejectedMulticast() const { return rejectedMulticast_; }
    uint32_t rejectedFull() const { return rejectedFull_; }

private:
    static constexpr uint32_t kCapacity = kScanCacheCapacity;

    int findIndex(const MacAddress &bssid) const;
    void rebuildOrder();
    void pruneOldGenerations();

    BssEntry entries_[kCapacity]{};
    uint32_t order_[kCapacity]{};
    uint32_t count_ = 0;
    uint32_t generation_ = 0;
    Status lastStatus_ = Status::NotReady;
    bool scanning_ = false;
    bool orderDirty_ = true;
    uint32_t rejectedZero_ = 0;
    uint32_t rejectedMulticast_ = 0;
    uint32_t rejectedFull_ = 0;
};

} // namespace Ath10kCore