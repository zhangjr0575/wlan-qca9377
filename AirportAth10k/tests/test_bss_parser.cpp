// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kBssParser.hpp"
#include "Ath10kSecurity.hpp"

using namespace Ath10kCore;

namespace {

void put16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }

uint32_t addIe(uint8_t *p, uint8_t id, const uint8_t *data, uint8_t len) {
    p[0] = id; p[1] = len;
    if (len) copyBytes(p + 2, data, len);
    return 2u + len;
}

void putMac(uint8_t *p, uint8_t last) {
    const uint8_t mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, last};
    copyBytes(p, mac, 6);
}

} // namespace

void testBssParser() {
    uint8_t frame[512];
    zeroBytes(frame, sizeof(frame));
    put16(frame, 0x0080); // beacon
    for (unsigned i = 0; i < 6; ++i) frame[4 + i] = 0xff;
    putMac(frame + 10, 0x55);
    putMac(frame + 16, 0x55);
    put16(frame + 24, 0);      // timestamp low
    put16(frame + 32, 100);    // beacon interval
    put16(frame + 34, 0x0411); // capability

    uint32_t pos = 36;
    const uint8_t ssid[4] = {'T', 'E', 'S', 'T'};
    pos += addIe(frame + pos, 0, ssid, 4);
    const uint8_t rates[4] = {0x82, 0x84, 0x8b, 0x96};
    pos += addIe(frame + pos, 1, rates, 4);
    const uint8_t ds = 6;
    pos += addIe(frame + pos, 3, &ds, 1);
    pos += addIe(frame + pos, 48, AthSecurity::stationRSN + 2, sizeof(AthSecurity::stationRSN) - 2);
    const uint8_t htCap[26] = {0};
    pos += addIe(frame + pos, 45, htCap, sizeof(htCap));
    uint8_t htOp[22] = {0};
    htOp[0] = 6; // primary
    htOp[1] = 0; // 20MHz
    pos += addIe(frame + pos, 61, htOp, sizeof(htOp));

    BssEntry bss{};
    const char *err = parseBeaconOrProbe(frame, pos, 6, 40, bss);
    CHECK(err == nullptr);
    CHECK_EQ(bss.channel, 6u);
    CHECK_EQ(bss.rxChannel, 6u);
    CHECK_EQ(bss.ssidLength, 4u);
    CHECK_EQ(bss.ssid[0], 'T');
    CHECK_EQ(bss.beaconInterval, 100u);
    CHECK_EQ(bss.capability, 0x0411u);
    CHECK_EQ(bss.rssiDbm, -55);
    CHECK_EQ(bss.rateCount, 4u);
    CHECK_EQ(bss.rates[0], 0x02);
    CHECK_EQ(bss.width, 20u);
    CHECK(bss.supportsWPA2);
    CHECK(bss.supportsCCMP);
    CHECK(!bss.supportsTkipGroup);

    // 5GHz + HT40 + VHT80
    zeroBytes(frame, sizeof(frame));
    put16(frame, 0x0080);
    for (unsigned i = 0; i < 6; ++i) frame[4 + i] = 0xff;
    putMac(frame + 10, 0x66);
    putMac(frame + 16, 0x66);
    put16(frame + 32, 100);
    put16(frame + 34, 0x0411);
    pos = 36;
    const uint8_t ssid5[3] = {'F', 'I', 'V'};
    pos += addIe(frame + pos, 0, ssid5, 3);
    const uint8_t ds149 = 149;
    pos += addIe(frame + pos, 3, &ds149, 1);
    pos += addIe(frame + pos, 48, AthSecurity::stationRSNTKIP + 2, sizeof(AthSecurity::stationRSNTKIP) - 2);
    htOp[0] = 149;
    htOp[1] = 1; // 40MHz above
    pos += addIe(frame + pos, 61, htOp, sizeof(htOp));
    const uint8_t vhtOp[5] = {1, 155, 0, 0, 0}; // 80MHz, center 155
    pos += addIe(frame + pos, 192, vhtOp, sizeof(vhtOp));

    BssEntry bss5{};
    err = parseBeaconOrProbe(frame, pos, 149, 35, bss5);
    CHECK(err == nullptr);
    CHECK_EQ(bss5.channel, 149u);
    CHECK(bss5.fiveGhz);
    CHECK_EQ(bss5.width, 80u);
    CHECK_EQ(bss5.centerChannel, 155u);
    CHECK(bss5.supportsWPA2);
    CHECK(bss5.supportsTkipGroup);

    // 隐藏 SSID
    zeroBytes(frame, sizeof(frame));
    put16(frame, 0x0080);
    for (unsigned i = 0; i < 6; ++i) frame[4 + i] = 0xff;
    putMac(frame + 10, 0x77);
    putMac(frame + 16, 0x77);
    put16(frame + 32, 100);
    put16(frame + 34, 0x0011);
    pos = 36;
    pos += addIe(frame + pos, 0, nullptr, 0);
    const uint8_t ds1 = 1;
    pos += addIe(frame + pos, 3, &ds1, 1);
    BssEntry hidden{};
    err = parseBeaconOrProbe(frame, pos, 1, 20, hidden);
    CHECK(err == nullptr);
    CHECK(hidden.hidden);
    CHECK_EQ(hidden.ssidLength, 0u);

    // DS 与 HT 主信道冲突
    zeroBytes(frame, sizeof(frame));
    put16(frame, 0x0080);
    for (unsigned i = 0; i < 6; ++i) frame[4 + i] = 0xff;
    putMac(frame + 10, 0x88);
    putMac(frame + 16, 0x88);
    put16(frame + 32, 100);
    put16(frame + 34, 0x0011);
    pos = 36;
    pos += addIe(frame + pos, 0, ssid5, 3);
    const uint8_t ds36 = 36;
    pos += addIe(frame + pos, 3, &ds36, 1);
    htOp[0] = 149;
    htOp[1] = 0;
    pos += addIe(frame + pos, 61, htOp, sizeof(htOp));
    BssEntry conflict{};
    err = parseBeaconOrProbe(frame, pos, 149, 20, conflict);
    CHECK(err != nullptr);

    // 截断 IE
    zeroBytes(frame, sizeof(frame));
    put16(frame, 0x0080);
    for (unsigned i = 0; i < 6; ++i) frame[4 + i] = 0xff;
    putMac(frame + 10, 0x99);
    putMac(frame + 16, 0x99);
    put16(frame + 32, 100);
    frame[36] = 0; frame[37] = 32; // SSID len 32 但无数据
    BssEntry truncated{};
    err = parseBeaconOrProbe(frame, 38, 6, 20, truncated);
    CHECK(err != nullptr);

    // 非 beacon/probe
    put16(frame, 0x00d0); // auth
    err = parseBeaconOrProbe(frame, 38, 6, 20, truncated);
    CHECK(err != nullptr);
}
