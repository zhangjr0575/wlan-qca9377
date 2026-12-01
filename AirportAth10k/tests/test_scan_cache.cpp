// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kScanCache.hpp"

using namespace Ath10kCore;

namespace {

MacAddress mac(uint8_t last) {
    MacAddress m{};
    m.bytes[0] = 0x00;
    m.bytes[1] = 0x11;
    m.bytes[2] = 0x22;
    m.bytes[3] = 0x33;
    m.bytes[4] = 0x44;
    m.bytes[5] = last;
    return m;
}

BssEntry bss(uint8_t last, uint8_t ssidLast, int16_t rssi, uint16_t channel) {
    BssEntry e{};
    e.bssid = mac(last);
    e.ssid[0] = 'A';
    e.ssid[1] = 'P';
    e.ssid[2] = ssidLast;
    e.ssidLength = 3;
    e.rssiDbm = rssi;
    e.channel = channel;
    e.rxChannel = channel;
    e.fiveGhz = channel > 14;
    return e;
}

} // namespace

void testScanCache() {
    ScanCache cache;
    CHECK_EQ(cache.size(), 0u);
    CHECK_EQ(cache.generation(), 0u);

    cache.beginScan(1);
    CHECK(cache.isScanning());
    CHECK(cache.addOrUpdate(bss(1, 'A', -60, 6), 1000));
    CHECK(cache.addOrUpdate(bss(2, 'B', -40, 149), 1000));
    cache.finishScan(Status::Ok);
    CHECK(!cache.isScanning());
    CHECK_EQ(cache.size(), 2u);
    CHECK_EQ(cache.lastStatus(), Status::Ok);

    // 排序：RSSI 降序，5GHz 优先。
    CHECK(cache.at(0) != nullptr);
    CHECK_EQ(cache.at(0)->bssid.bytes[5], 2);
    CHECK_EQ(cache.at(1)->bssid.bytes[5], 1);
    CHECK(cache.at(2) == nullptr);

    // 同 BSSID 合并：更新 RSSI/信道，保留 SSID。
    cache.beginScan(1);
    BssEntry updated = bss(1, 'C', -30, 11);
    CHECK(cache.addOrUpdate(updated, 2000));
    cache.finishScan(Status::Ok);
    CHECK_EQ(cache.size(), 2u);
    const BssEntry *merged = cache.findByBssid(mac(1));
    CHECK(merged != nullptr);
    CHECK_EQ(merged->rssiDbm, -30);
    CHECK_EQ(merged->channel, 11);
    CHECK_EQ(merged->ssid[2], 'C');

    // 隐藏 SSID：空 SSID 不覆盖已存在的 SSID。
    BssEntry hidden = bss(1, 0, -50, 11);
    hidden.ssidLength = 0;
    hidden.hidden = true;
    cache.beginScan(1);
    CHECK(cache.addOrUpdate(hidden, 3000));
    cache.finishScan(Status::Ok);
    merged = cache.findByBssid(mac(1));
    CHECK(merged != nullptr);
    CHECK_EQ(merged->ssidLength, 3);
    CHECK(!merged->hidden);

    // 隐藏 SSID 先出现，后由 probe response 补全。
    cache.beginScan(2);
    BssEntry hiddenOnly = bss(3, 0, -70, 1);
    hiddenOnly.ssidLength = 0;
    hiddenOnly.hidden = true;
    CHECK(cache.addOrUpdate(hiddenOnly, 4000));
    BssEntry revealed = bss(3, 'D', -65, 1);
    CHECK(cache.addOrUpdate(revealed, 4100));
    cache.finishScan(Status::Ok);
    const BssEntry *revealedEntry = cache.findByBssid(mac(3));
    CHECK(revealedEntry != nullptr);
    CHECK_EQ(revealedEntry->ssidLength, 3);
    CHECK_EQ(revealedEntry->ssid[2], 'D');
    CHECK(!revealedEntry->hidden);

    // 老化：连续两代未出现则淘汰。
    cache.beginScan(3);
    cache.finishScan(Status::Ok);
    cache.beginScan(4);
    cache.finishScan(Status::Ok);
    CHECK(cache.findByBssid(mac(2)) == nullptr);
    CHECK(cache.findByBssid(mac(3)) != nullptr);

    // 非法 BSSID 拒绝。
    BssEntry bad{};
    CHECK(!cache.addOrUpdate(bad, 5000));
    bad.bssid = mac(4);
    bad.bssid.bytes[0] = 0x01; // multicast
    CHECK(!cache.addOrUpdate(bad, 5000));

    // clear
    cache.clear();
    CHECK_EQ(cache.size(), 0u);
    CHECK(cache.at(0) == nullptr);

    // 容量淘汰：填满 256 个，再插一个新 BSSID，应淘汰最久未见的。
    ScanCache full;
    full.beginScan(1);
    for (uint32_t i = 0; i < kScanCacheCapacity; ++i) {
        BssEntry e = bss(static_cast<uint8_t>(i & 0xff), 'X', -50, 6);
        // 让 BSSID 唯一：用前 5 字节编码 i。
        e.bssid.bytes[0] = static_cast<uint8_t>((i >> 8) & 0xff);
        e.bssid.bytes[1] = static_cast<uint8_t>(i & 0xff);
        e.bssid.bytes[2] = 0xaa;
        e.bssid.bytes[3] = 0xbb;
        e.bssid.bytes[4] = 0xcc;
        e.bssid.bytes[5] = static_cast<uint8_t>(i & 0xff);
        if (i == 0) e.lastSeenMs = 1; // 最旧
        CHECK(full.addOrUpdate(e, 1000 + i));
    }
    full.finishScan(Status::Ok);
    CHECK_EQ(full.size(), kScanCacheCapacity);
    BssEntry extra = bss(0xfe, 'Y', -20, 149);
    extra.bssid.bytes[0] = 0xde;
    extra.bssid.bytes[1] = 0xad;
    extra.bssid.bytes[2] = 0xbe;
    extra.bssid.bytes[3] = 0xef;
    extra.bssid.bytes[4] = 0x00;
    extra.bssid.bytes[5] = 0x01;
    full.beginScan(2);
    CHECK(full.addOrUpdate(extra, 9000));
    full.finishScan(Status::Ok);
    CHECK_EQ(full.size(), kScanCacheCapacity);
    CHECK(full.findByBssid(extra.bssid) != nullptr);
}