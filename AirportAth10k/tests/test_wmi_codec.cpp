// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kWmiCodec.hpp"

using namespace Ath10kCore;

namespace {

MacAddress testMac() {
    MacAddress m{};
    const uint8_t bytes[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    copyBytes(m.bytes, bytes, 6);
    return m;
}

} // namespace

void testWmiCodec() {
    uint8_t frame[512];
    zeroBytes(frame, sizeof(frame));

    // ECHO
    CHECK_EQ(Wmi::buildEcho(frame, sizeof(frame), 1, 7, 0xa7100033u), 20u);
    CHECK_EQ(frame[0], 1);
    CHECK_EQ(frame[1], Wmi::kHtcFlagNeedCreditUpdate);
    CHECK_EQ(Wmi::read16(frame + 2), 12u);
    CHECK_EQ(frame[5], 7);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdEcho);
    CHECK_EQ(Wmi::read16(frame + 12), 4u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagEcho);
    CHECK_EQ(Wmi::read32(frame + 16), 0xa7100033u);
    CHECK(Wmi::validFrameLength(frame, 20));

    // VDEV_CREATE
    CHECK_EQ(Wmi::buildVdevCreate(frame, sizeof(frame), 1, 1, testMac()), 36u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdVdevCreate);
    CHECK_EQ(Wmi::read16(frame + 12), 20u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagVdevCreate);
    CHECK_EQ(Wmi::read32(frame + 20), 2u); // STA
    CHECK_EQ(frame[28], 0x00);
    CHECK_EQ(frame[33], 0x55);
    CHECK_EQ(Wmi::read16(frame + 2), 28u);

    MacAddress multicast = testMac();
    multicast.bytes[0] = 0x01;
    CHECK_EQ(Wmi::buildVdevCreate(frame, sizeof(frame), 1, 1, multicast), 0u);
    CHECK_EQ(Wmi::buildVdevCreate(frame, 8, 1, 1, testMac()), 0u);

    // VDEV_DELETE
    CHECK_EQ(Wmi::buildVdevDelete(frame, sizeof(frame), 1, 3, 0), 20u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdVdevDelete);
    CHECK_EQ(Wmi::read16(frame + 12), 4u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagVdevDelete);
    CHECK_EQ(Wmi::read32(frame + 16), 0u);
    CHECK_EQ(Wmi::read16(frame + 2), 12u);

    // SCAN_CHAN_LIST
    const uint16_t channels[2] = {1, 36};
    CHECK_EQ(Wmi::buildScanChanList(frame, sizeof(frame), 1, 2, channels, 2), 80u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdScanChanList);
    CHECK_EQ(Wmi::read16(frame + 12), 4u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagScanChanList);
    CHECK_EQ(Wmi::read32(frame + 16), 2u);
    CHECK_EQ(Wmi::read16(frame + 20), 56u);
    CHECK_EQ(Wmi::read16(frame + 22), Wmi::kTagEmpty);
    CHECK_EQ(Wmi::read16(frame + 24), 24u);
    CHECK_EQ(Wmi::read16(frame + 26), Wmi::kTagScanChannel);
    CHECK_EQ(Wmi::read32(frame + 28), 2412u);
    CHECK_EQ(Wmi::read32(frame + 40), 0x81u);  // 2.4G passive+11g
    CHECK_EQ(Wmi::read32(frame + 52 + 4), 5180u);
    CHECK_EQ(Wmi::read32(frame + 52 + 16), 0x80u); // 5G passive

    // START_SCAN
    CHECK_EQ(Wmi::buildStartScan(frame, sizeof(frame), 1, 3, channels, 2, true), 148u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdStartScan);
    CHECK_EQ(Wmi::read16(frame + 12), 100u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagStartScan);
    CHECK_EQ(Wmi::read32(frame + 16), Wmi::kScanIdBase);
    CHECK_EQ(Wmi::read32(frame + 20), Wmi::kScanRequestor);
    CHECK_EQ(Wmi::read32(frame + 36), Wmi::kScanFastDwellMs);
    CHECK_EQ(Wmi::read32(frame + 80), 2u);
    CHECK_EQ(Wmi::read32(frame + 84), 1u);
    CHECK_EQ(Wmi::read16(frame + 116), 8u);
    CHECK_EQ(Wmi::read16(frame + 118), 16u);
    CHECK_EQ(Wmi::read32(frame + 120), 2412u);
    CHECK_EQ(Wmi::read32(frame + 124), 5180u);
    CHECK_EQ(Wmi::read16(frame + 128 + 2), 19u);
    CHECK_EQ(frame[128 + 8], 0xff);
    CHECK_EQ(Wmi::read16(frame + 128 + 18), 17u);

    CHECK_EQ(Wmi::buildStartScan(frame, sizeof(frame), 1, 3, channels, 2, false), 148u);
    CHECK_EQ(Wmi::read32(frame + 36), Wmi::kScanDwellMs);

    // STOP_SCAN
    CHECK_EQ(Wmi::buildStopScan(frame, sizeof(frame), 1, 4, 0xa036), 32u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdStopScan);
    CHECK_EQ(Wmi::read16(frame + 12), 16u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagStopScan);
    CHECK_EQ(Wmi::read32(frame + 16), Wmi::kScanRequestor);
    CHECK_EQ(Wmi::read32(frame + 20), 0xa036u);

    // VDEV_START
    const uint8_t ssid[3] = {'T', 'E', 'S'};
    CHECK_EQ(Wmi::buildVdevStart(frame, sizeof(frame), 1, 5, ssid, 3, 149, 155,
                                 100, 2, 0x04200000u, 20), 120u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdVdevStart);
    CHECK_EQ(Wmi::read16(frame + 12), 72u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagVdevStart);
    CHECK_EQ(Wmi::read32(frame + 24), 100u); // beacon interval
    CHECK_EQ(Wmi::read32(frame + 28), 2u);   // DTIM
    CHECK_EQ(Wmi::read32(frame + 36), 3u);   // SSID length
    CHECK_EQ(frame[40], 'T');
    CHECK_EQ(Wmi::read16(frame + 88), 24u);
    CHECK_EQ(Wmi::read16(frame + 90), Wmi::kTagChannel);
    CHECK_EQ(Wmi::read32(frame + 92), 5745u);
    CHECK_EQ(Wmi::read32(frame + 96), 5775u);
    CHECK_EQ(Wmi::read32(frame + 104), 0x04200000u);
    CHECK_EQ(Wmi::read16(frame + 116), 0u);
    CHECK_EQ(Wmi::read16(frame + 118), Wmi::kTagEmpty);

    // PEER_CREATE / AUTHORIZE / VDEV_UP
    CHECK_EQ(Wmi::buildPeerCreate(frame, sizeof(frame), 1, 6, testMac()), 32u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdPeerCreate);
    CHECK_EQ(frame[20], 0x00);
    CHECK_EQ(frame[25], 0x55);
    CHECK_EQ(Wmi::buildPeerAuthorize(frame, sizeof(frame), 1, 7, testMac()), 36u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdPeerSetParam);
    CHECK_EQ(Wmi::read32(frame + 28), 3u);
    CHECK_EQ(Wmi::buildVdevUp(frame, sizeof(frame), 1, 8, 0x1234, testMac()), 32u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdVdevUp);
    CHECK_EQ(Wmi::read32(frame + 20), 0x1234u);
    CHECK_EQ(frame[24], 0x00);

    // INSTALL_KEY: pairwise CCMP 16
    uint8_t key[32];
    for (unsigned i = 0; i < sizeof(key); ++i) key[i] = static_cast<uint8_t>(i);
    CHECK_EQ(Wmi::buildInstallKey(frame, sizeof(frame), 1, 9, testMac(),
                                  KeyType::Pairwise, Wmi::kCipherCcmp, 0,
                                  key, 16, nullptr, 0), 128u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdInstallKey);
    CHECK_EQ(Wmi::read16(frame + 12), 92u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagInstallKey);
    CHECK_EQ(frame[20], 0x00);
    CHECK_EQ(frame[25], 0x55);
    CHECK_EQ(Wmi::read32(frame + 28), 0u);
    CHECK_EQ(Wmi::read32(frame + 32), 0u);
    CHECK_EQ(Wmi::read32(frame + 36), 4u);
    CHECK_EQ(Wmi::read32(frame + 96), 16u);
    CHECK_EQ(Wmi::read16(frame + 108), 16u);
    CHECK_EQ(Wmi::read16(frame + 110), Wmi::kTagKeyData);
    CHECK_EQ(frame[112], 0);
    CHECK_EQ(frame[127], 15);

    // INSTALL_KEY: group CCMP with RSC
    const uint8_t rsc[6] = {1, 2, 3, 4, 5, 6};
    CHECK_EQ(Wmi::buildInstallKey(frame, sizeof(frame), 1, 10, testMac(),
                                  KeyType::Group, Wmi::kCipherCcmp, 2,
                                  key, 16, rsc, 6), 128u);
    CHECK_EQ(Wmi::read32(frame + 28), 2u);
    CHECK_EQ(Wmi::read32(frame + 32), 1u);
    CHECK_EQ(frame[40], 1);
    CHECK_EQ(frame[45], 6);

    // INSTALL_KEY: group TKIP 32, MIC key swap
    CHECK_EQ(Wmi::buildInstallKey(frame, sizeof(frame), 1, 11, testMac(),
                                  KeyType::Group, Wmi::kCipherTkip, 1,
                                  key, 32, rsc, 6), 144u);
    CHECK_EQ(Wmi::read32(frame + 96), 32u);
    CHECK_EQ(Wmi::read32(frame + 100), 8u);
    CHECK_EQ(Wmi::read32(frame + 104), 8u);
    // 原 key[16..23] = 0x10..0x17, key[24..31] = 0x18..0x1f
    CHECK_EQ(frame[112 + 16], 0x18);
    CHECK_EQ(frame[112 + 23], 0x1f);
    CHECK_EQ(frame[112 + 24], 0x10);
    CHECK_EQ(frame[112 + 31], 0x17);

    // 非法参数
    CHECK_EQ(Wmi::buildInstallKey(frame, sizeof(frame), 1, 12, testMac(),
                                  KeyType::Pairwise, Wmi::kCipherTkip, 0,
                                  key, 16, nullptr, 0), 0u); // TKIP pairwise 不支持
    CHECK_EQ(Wmi::buildInstallKey(frame, sizeof(frame), 1, 12, testMac(),
                                  KeyType::Group, Wmi::kCipherCcmp, 0,
                                  key, 32, nullptr, 0), 0u); // CCMP group 必须 16
    CHECK_EQ(Wmi::buildEcho(frame, 8, 1, 0, 0), 0u);
    CHECK_EQ(Wmi::buildScanChanList(frame, sizeof(frame), 1, 0, channels, 0), 0u);

    // WMI INIT
    uint32_t serviceBitmap[32] = {0};
    serviceBitmap[65 / 4] = 1u << (65 % 4);
    const Wmi::HostMemoryChunk chunk = {1, 0x00100000u, 0x1000u};
    CHECK_EQ(Wmi::buildInit(frame, sizeof(frame), 1, 0, 1, serviceBitmap,
                            &chunk, 1), 248u);
    CHECK_EQ(Wmi::read32(frame + 8), Wmi::kCmdInit);
    CHECK_EQ(Wmi::read16(frame + 2), 240u);
    CHECK_EQ(Wmi::read16(frame + 12), 28u);
    CHECK_EQ(Wmi::read16(frame + 14), Wmi::kTagInitAbi);
    CHECK_EQ(Wmi::read32(frame + 16), Wmi::kInitHostAbi[0]);
    CHECK_EQ(Wmi::read32(frame + 20), Wmi::kInitHostAbi[1]);
    CHECK_EQ(Wmi::read32(frame + 40), 1u);
    CHECK_EQ(Wmi::read16(frame + 44), 176u);
    CHECK_EQ(Wmi::read16(frame + 46), Wmi::kTagInitParams);
    CHECK_EQ(Wmi::read32(frame + 48 + 2 * 4), 4u);  // service 65
    CHECK_EQ(Wmi::read32(frame + 48 + 7 * 4), 1u);  // TX chain mask
    CHECK_EQ(Wmi::read32(frame + 48 + 8 * 4), 1u);  // RX chain mask
    CHECK_EQ(Wmi::read16(frame + 224), 20u);
    CHECK_EQ(Wmi::read16(frame + 226), Wmi::kTagHostMemoryArray);
    CHECK_EQ(Wmi::read16(frame + 228), 16u);
    CHECK_EQ(Wmi::read16(frame + 230), Wmi::kTagHostMemory);
    CHECK_EQ(Wmi::read32(frame + 232), 1u);
    CHECK_EQ(Wmi::read32(frame + 236), 0x00100000u);
    CHECK_EQ(Wmi::read32(frame + 240), 0x1000u);

    CHECK_EQ(Wmi::buildInit(frame, sizeof(frame), 1, 0, 0, nullptr, nullptr, 0), 0u);
    CHECK_EQ(Wmi::buildInit(frame, sizeof(frame), 1, 0, 4, nullptr, nullptr, 0), 0u);
    const Wmi::HostMemoryChunk overlap[2] = {
        {1, 0x00100000u, 0x2000u},
        {2, 0x00101000u, 0x1000u},
    };
    CHECK_EQ(Wmi::buildInit(frame, sizeof(frame), 1, 0, 2, nullptr, overlap, 2), 0u);
    CHECK_EQ(Wmi::buildInit(frame, 247, 1, 0, 1, nullptr, &chunk, 1), 0u);
}
void testWmiReadyEvent() {
    uint8_t event[64];
    zeroBytes(event, sizeof(event));
    writeLe32(event, 2); // WMI_READY_EVENTID
    writeLe16(event + 4, 36);
    writeLe16(event + 6, 35);
    for (unsigned i = 0; i < 6; ++i) writeLe32(event + 8 + 4 * i, Wmi::kInitHostAbi[i]);
    const uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    copyBytes(event + 32, mac, 6);
    writeLe32(event + 40, 0);

    auto ready = Wmi::parseReadyEvent(event, 44);
    CHECK(ready.valid);
    CHECK_EQ(ready.status, 0u);
    CHECK_EQ(ready.mac.bytes[0], 0x02);
    CHECK_EQ(ready.mac.bytes[5], 0x55);

    writeLe32(event + 40, 1);
    ready = Wmi::parseReadyEvent(event, 44);
    CHECK(!ready.valid);
    CHECK(ready.error[0] == 'f');
    writeLe32(event + 40, 0);

    writeLe32(event + 8, 0xdeadbeef);
    ready = Wmi::parseReadyEvent(event, 44);
    CHECK(!ready.valid);
    writeLe32(event + 8, Wmi::kInitHostAbi[0]);

    ready = Wmi::parseReadyEvent(event, 20);
    CHECK(!ready.valid);
    writeLe32(event, 3);
    ready = Wmi::parseReadyEvent(event, 44);
    CHECK(!ready.valid);
}

void testWmiScanEvent() {
    uint8_t event[64];
    zeroBytes(event, sizeof(event));
    writeLe32(event, 0x3001);
    writeLe16(event + 4, 24);
    writeLe16(event + 6, 36);
    writeLe32(event + 8, 1);      // started
    writeLe32(event + 12, 7);     // reason
    writeLe32(event + 16, 2412);  // freq
    writeLe32(event + 20, 0x11);  // request id
    writeLe32(event + 24, 0x22);  // scan id
    writeLe32(event + 28, 0);

    auto scan = Wmi::parseScanEvent(event, 32, 0x11, 0x22);
    CHECK(scan.valid);
    CHECK(scan.started);
    CHECK(!scan.terminal);
    CHECK_EQ(scan.frequency, 2412u);

    writeLe32(event + 8, 2); // completed
    writeLe32(event + 12, 0);
    scan = Wmi::parseScanEvent(event, 32, 0x11, 0x22);
    CHECK(scan.valid);
    CHECK(scan.terminal);
    CHECK(!scan.failed);

    writeLe32(event + 12, 1);
    scan = Wmi::parseScanEvent(event, 32, 0x11, 0x22);
    CHECK(scan.valid);
    CHECK(scan.failed);

    scan = Wmi::parseScanEvent(event, 32, 0x12, 0x22);
    CHECK(!scan.valid);
    CHECK(scan.error[0] == 's');

    // 28 字节扩展（TSF）可接受
    writeLe16(event + 4, 28);
    writeLe32(event + 32, 0);
    writeLe32(event + 36, 0);
    scan = Wmi::parseScanEvent(event, 40, 0x11, 0x22);
    CHECK(scan.valid);

    // 非 24/28 拒绝
    writeLe16(event + 4, 20);
    scan = Wmi::parseScanEvent(event, 32, 0x11, 0x22);
    CHECK(!scan.valid);
}
