// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "WclProtocol.hpp"

void testWclProtocol() {
    using namespace AirportWCL;

    // 静态结构体大小由头文件 static_assert 保证；这里验证运行时辅助函数。
    uint8_t current[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t same[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t changed[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x66};
    uint8_t multicast[6] = {0x01, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t zero[6] = {0, 0, 0, 0, 0, 0};

    CHECK(planMacUpdate(current, same, 6, false) == MacUpdate::Unchanged);
    CHECK(planMacUpdate(current, changed, 6, false) == MacUpdate::Change);
    CHECK(planMacUpdate(current, changed, 6, true) == MacUpdate::Busy);
    CHECK(planMacUpdate(current, multicast, 6, false) == MacUpdate::Invalid);
    CHECK(planMacUpdate(current, zero, 6, false) == MacUpdate::Invalid);
    CHECK(planMacUpdate(current, changed, 5, false) == MacUpdate::Invalid);

    HardwareAddress hw{};
    CHECK(copyHardwareAddress(current, hw));
    CHECK_EQ(hw.version, 1u);
    CHECK_EQ(hw.address[5], 0x55);

    LqmBeaconUpdate beacon{};
    CHECK(!makeBeaconUpdate(0, beacon));
    CHECK(makeBeaconUpdate(3, beacon));
    CHECK_EQ(beacon.receivedDelta, 3u);
    CHECK_EQ(beacon.beaconValid, 1);

    JoinRequest join{};
    join.lowerAuth = 1;
    join.upperAuth = (1u << 1); // WPA2_PSK
    join.keyLength = 32;
    join.keyCipher = 6;          // PMK
    CHECK(classifyLegacyAuth(join) == LegacyAuth::Personal);
    join.keyLength = 8;
    CHECK(classifyLegacyAuth(join) == LegacyAuth::Invalid);
    join.keyLength = 0;
    join.upperAuth = 0;
    CHECK(classifyLegacyAuth(join) == LegacyAuth::Open);

    // decodeJoin：按 WCL 固定偏移构造一个 0x2cc 缓冲。
    uint8_t raw[0x2cc] = {0};
    auto put16 = [](uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; };
    auto put32 = [](uint8_t *p, uint32_t v) {
        p[0] = v & 0xff; p[1] = (v >> 8) & 0xff;
        p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
    };
    put32(raw + 0x10, 1);          // lowerAuth = open
    put32(raw + 0x14, 1u << 1);    // upperAuth = WPA2_PSK
    put32(raw + 0x1c, 3);          // ssid length
    raw[0x20] = 'T'; raw[0x21] = 'S'; raw[0x22] = 'T';
    put32(raw + 0x44, 32);         // key length
    put32(raw + 0x48, 6);          // PMK
    put16(raw + 0x4e, 0);          // key index
    for (unsigned i = 0; i < 32; ++i) raw[0x50 + i] = static_cast<uint8_t>(i);
    put16(raw + 0xd4, 2);          // RSN IE length
    raw[0xd6] = 48; raw[0xd7] = 0;
    put32(raw + 0x214, 1);         // candidate count
    const uint8_t bssid[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    memcpy(raw + 0x21c, bssid, 6);
    put16(raw + 0x228, 0x0064);    // channel spec

    JoinRequest decoded{};
    CHECK(decodeJoin(raw, sizeof(raw), decoded));
    CHECK_EQ(decoded.ssidLength, 3u);
    CHECK_EQ(decoded.ssid[2], 'T');
    CHECK_EQ(decoded.keyLength, 32u);
    CHECK_EQ(decoded.keyCipher, 6u);
    CHECK_EQ(decoded.bssid[5], 0x55);
    CHECK_EQ(decoded.rsnLength, 2u);
    CHECK(classifyLegacyAuth(decoded) == LegacyAuth::Personal);

    raw[0x21c] = 0x01; // multicast
    CHECK(!decodeJoin(raw, sizeof(raw), decoded));
    raw[0x21c] = 0x00;
    put32(raw + 0x214, 0);
    CHECK(!decodeJoin(raw, sizeof(raw), decoded));
    CHECK(!decodeJoin(raw, 0x100, decoded));

    ConnectionEvent conn = makeConnectionEvent(0, 0, bssid);
    CHECK_EQ(conn.status, 0u);
    CHECK_EQ(conn.peers[0].bssid[5], 0x55u);
    LinkStatusEvent link = makeLinkStatus(bssid, true, 7);
    CHECK_EQ(link.up, 1u);
    CHECK_EQ(link.reason, 7u);
    CHECK_EQ(link.bssid[0], 0x00u);

    CHECK(validCipherKey(6, 32, 0));
    CHECK(validCipherKey(7, 32, 8));
    CHECK(!validCipherKey(6, 16, 0));
    CHECK(!validCipherKey(4, 32, 0));
}