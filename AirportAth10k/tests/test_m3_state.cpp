// SPDX-License-Identifier: GPL-3.0-or-later
// M3 连接状态机构建器回归测试：确认 VDEV_START/PEER_CREATE 帧和
// ConnectionState 默认域初始化不会被清零破坏。
#include "TestHarness.hpp"
#include "Ath10kConnection.hpp"
#include "Ath10kHttT2h.hpp"
#include "Ath10kTypes.hpp"

#include <string.h>

namespace {

void fillBss(Ath10k::ConnectionState &s) {
    s.operatingChannel = 149;
    s.centerChannel = 149;
    s.width = 20;
    s.txPowerHalfDbm = 20;
    s.stage = Ath10k::LinkStage::Start;
    s.ssidLength = 5;
    Ath10kCore::copyBytes(s.ssid, "ace13", 5);
    s.bssid[0] = 0xaa; s.bssid[1] = 0x28; s.bssid[2] = 0x39;
    s.bssid[3] = 0x7c; s.bssid[4] = 0xbf; s.bssid[5] = 0x34;
    s.ap.beaconInterval = 100;
    s.ap.dtimPeriod = 2;
    s.ap.timPresent = true;
    s.ap.rateCount = 4;
    const uint8_t rates[4] = {0x82, 0x84, 0x8b, 0x96};
    Ath10kCore::copyBytes(s.ap.rates, rates, sizeof(rates));
}

} // namespace

void testM3State() {
    // 默认构造必须保留 RegulatoryPolicy 的 "00" 世界域；清零会让
    // regulatoryPower() 返回 0，VDEV_START 构建器拒绝生成帧。
    Ath10k::ConnectionState fresh{};
    CHECK(Ath10k::regulatoryPower(fresh.regulatory, 149, 149, 20) != 0);

    Ath10k::ConnectionState zeroed{};
    memset(&zeroed, 0, sizeof(zeroed));
    CHECK_EQ(Ath10k::regulatoryPower(zeroed.regulatory, 149, 149, 20), 0u);

    Ath10k::ConnectionState start{};
    fillBss(start);
    uint8_t frame[256];
    const uint32_t startBytes = Ath10k::buildConnectionWMI(frame, sizeof(frame), 2, start);
    CHECK_EQ(startBytes, 120u);
    CHECK_EQ(frame[0], 2u);
    CHECK_EQ(frame[5], static_cast<uint8_t>(start.wmiSequence));
    CHECK_EQ(Ath10k::connLE32(frame + 8), 0x5003u);
    CHECK_EQ(Ath10k::htcReadLE16(frame + 12), 72u);
    CHECK_EQ(Ath10k::htcReadLE16(frame + 14), 88u);

    Ath10k::ConnectionState peer{};
    fillBss(peer);
    peer.stage = Ath10k::LinkStage::Peer;
    const uint32_t peerBytes = Ath10k::buildConnectionWMI(frame, sizeof(frame), 2, peer);
    CHECK_EQ(peerBytes, 32u);
    CHECK_EQ(Ath10k::connLE32(frame + 8), 0x6001u);
    CHECK_EQ(Ath10k::htcReadLE16(frame + 12), 16u);
    CHECK_EQ(Ath10k::htcReadLE16(frame + 14), 97u);
    CHECK(memcmp(frame + 20, peer.bssid, 6) == 0);

    // HTT T2H peer-map：payload type 3，peer id 与 MAC 必须按参考布局解析。
    const uint8_t map[20] = {
        1, 0, 12, 0, 0, 0, 0, 0, 3, 0, 7, 0, 0xaa, 0x28,
        0x39, 0x7c, 0xbf, 0x34, 0, 0,
    };
    const auto parsed = Ath10kCore::parseHttPeerMap(map, sizeof(map), 1);
    CHECK(parsed.valid);
    CHECK_EQ(parsed.peerId, 7u);
    CHECK_EQ(parsed.vdevId, 0u);
}