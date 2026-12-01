// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// WMI TLV 帧编码器。所有函数只写调用方提供的缓冲区，不分配内存；
// 返回写入的字节数，0 表示参数/容量错误。布局对齐 Linux ath10k v6.12
// 与 Ath10kMac 已在 QCA9377 上验证的实现。

#pragma once

#include "Ath10kTypes.hpp"
#include "Ath10kEndian.hpp"

namespace Ath10kCore {
namespace Wmi {

// ---- 命令 ID --------------------------------------------------------------
static constexpr uint32_t kCmdInit          = 0x0001;
static constexpr uint32_t kCmdEcho          = 0x1d001;
static constexpr uint32_t kCmdPdevSetParam  = 0x4003;
static constexpr uint32_t kCmdPdevSetWmm    = 0x4006;
static constexpr uint32_t kCmdStartScan     = 0x3001;
static constexpr uint32_t kCmdStopScan      = 0x3002;
static constexpr uint32_t kCmdScanChanList  = 0x3003;
static constexpr uint32_t kCmdVdevCreate    = 0x5001;
static constexpr uint32_t kCmdVdevDelete    = 0x5002;
static constexpr uint32_t kCmdVdevStart     = 0x5003;
static constexpr uint32_t kCmdVdevRestart   = 0x5004;
static constexpr uint32_t kCmdVdevUp        = 0x5005;
static constexpr uint32_t kCmdVdevStop      = 0x5006;
static constexpr uint32_t kCmdVdevDown      = 0x5007;
static constexpr uint32_t kCmdVdevSetParam  = 0x5008;
static constexpr uint32_t kCmdInstallKey    = 0x5009;
static constexpr uint32_t kCmdPeerCreate    = 0x6001;
static constexpr uint32_t kCmdPeerDelete    = 0x6002;
static constexpr uint32_t kCmdPeerSetParam  = 0x6004;
static constexpr uint32_t kCmdPeerAssoc     = 0x6005;
static constexpr uint32_t kCmdRequestStats  = 0x16001;

// ---- TLV tag --------------------------------------------------------------
static constexpr uint16_t kTagEcho           = 149;
static constexpr uint16_t kTagVdevCreate     = 86;
static constexpr uint16_t kTagVdevDelete     = 87;
static constexpr uint16_t kTagScanChanList   = 79;
static constexpr uint16_t kTagScanChannel    = 80;
static constexpr uint16_t kTagStartScan      = 77;
static constexpr uint16_t kTagStopScan       = 78;
static constexpr uint16_t kTagVdevStart      = 88;
static constexpr uint16_t kTagChannel        = 80;
static constexpr uint16_t kTagInstallKey     = 96;
static constexpr uint16_t kTagKeyData        = 17;
static constexpr uint16_t kTagPeerCreate     = 97;
static constexpr uint16_t kTagPeerAssoc      = 101;
static constexpr uint16_t kTagPeerSetParam   = 100;
static constexpr uint16_t kTagVdevUp         = 92;
static constexpr uint16_t kTagEmpty          = 18;

// ---- 常量 -----------------------------------------------------------------
static constexpr uint8_t  kHtcFlagNeedCreditUpdate = 0x01;
static constexpr uint32_t kScanRequestor = 0xa001;
static constexpr uint32_t kScanIdBase    = 0xa036;
static constexpr uint32_t kScanEventMask = 0x1ff;
static constexpr uint32_t kScanFilter    = 0x31;
static constexpr uint32_t kScanDwellMs   = 500;
static constexpr uint32_t kScanFastDwellMs = 200;
static constexpr uint32_t kScanFirmwareMs = 30000;
static constexpr uint8_t  kCipherTkip = 2;
static constexpr uint8_t  kCipherCcmp = 4;

// ---- 小端读写 -------------------------------------------------------------
inline void write16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
}
inline void write32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}
inline uint16_t read16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}
inline uint32_t read32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void writeTlv(uint8_t *p, uint16_t length, uint16_t tag) {
    write16(p, length);
    write16(p + 2, tag);
}

// 初始化 8 字节 HTC 头 + WMI 命令头。payloadLength 不含 8 字节 HTC 头。
inline void beginFrame(uint8_t *f, uint8_t endpoint, uint8_t sequence,
                       uint32_t cmdId, uint32_t payloadLength) {
    f[0] = endpoint;
    f[1] = kHtcFlagNeedCreditUpdate;
    f[2] = static_cast<uint8_t>(payloadLength & 0xff);
    f[3] = static_cast<uint8_t>((payloadLength >> 8) & 0xff);
    f[4] = 0;
    f[5] = sequence;
    f[6] = 0;
    f[7] = 0;
    write32(f + 8, cmdId);
}

// ---- WMI INIT -------------------------------------------------------------

static constexpr uint32_t kInitFrameBytes = 228;
static constexpr uint32_t kInitMaxHostMemory = 16;
static constexpr uint32_t kInitHostAbi[6] = {0x01000000u, 53u, 0x5f414351u, 0x4c4du, 0u, 0u};
static constexpr uint16_t kTagInitAbi = 74;
static constexpr uint16_t kTagInitParams = 75;
static constexpr uint16_t kTagHostMemory = 76;
static constexpr uint16_t kTagHostMemoryArray = 18;

struct HostMemoryChunk {
    uint32_t id;
    uint32_t address;
    uint32_t bytes;
};

// WMI_TLV_INIT：228 B 固定 + 每块 host memory 20 B。
// serviceBitmap 可为空；bit 65 表示固件支持 4-address/服务 65。
uint32_t buildInit(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                   uint8_t sequence, uint32_t rfChains,
                   const uint32_t *serviceBitmap,
                   const HostMemoryChunk *chunks, uint32_t chunkCount);

// ---- WMI SCAN 事件 --------------------------------------------------------
// WMI_TLV_SCAN_EVENTID=0x3001，TLV tag 36，24/28 字节。
struct ScanEvent {
    bool valid = false;
    const char *error = "not-parsed";
    uint32_t type = 0;
    uint32_t reason = 0;
    uint32_t frequency = 0;
    uint32_t requestId = 0;
    uint32_t scanId = 0;
    bool started = false;
    bool terminal = false;
    bool failed = false;
};

ScanEvent parseScanEvent(const uint8_t *wmi, uint32_t length,
                         uint32_t expectedRequestId, uint32_t expectedScanId);

// ---- WMI READY 事件 --------------------------------------------------------
// 输入指向 WMI 头（HTC 头之后），event id 在 +0，TLV 从 +4 开始。
struct ReadyEvent {
    bool valid = false;
    const char *error = "not-parsed";
    uint32_t status = 0xffffffffu;
    MacAddress mac{};
};

ReadyEvent parseReadyEvent(const uint8_t *wmi, uint32_t length,
                           const uint32_t *expectedAbi = kInitHostAbi);

// ---- 帧构造 ---------------------------------------------------------------

// ECHO：20 字节。TLV 149 / 4 字节 cookie。
uint32_t buildEcho(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                   uint8_t sequence, uint32_t cookie);

// VDEV_CREATE：36 字节。TLV 86 / 20 字节；STA vdev id=0。
uint32_t buildVdevCreate(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, const MacAddress &mac);

// VDEV_DELETE：20 字节，TLV 87 携带 vdev id。
uint32_t buildVdevDelete(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, uint32_t vdevId);

// SCAN_CHAN_LIST：24 + 28*count 字节。每信道 28 字节，含频率/标志/功率。
uint32_t buildScanChanList(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                           uint8_t sequence, const uint16_t *channels,
                           uint32_t count);

// START_SCAN：140 + 4*count 字节。
uint32_t buildStartScan(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                        uint8_t sequence, const uint16_t *channels,
                        uint32_t count, bool fast);

// STOP_SCAN：32 字节。
uint32_t buildStopScan(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                       uint8_t sequence, uint32_t scanId);

// VDEV_START：120 字节（SSID/信道/DTIM/phy mode/功率）。
uint32_t buildVdevStart(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                        uint8_t sequence, const uint8_t *ssid,
                        uint8_t ssidLength, uint16_t channel,
                        uint16_t centerChannel, uint16_t beaconInterval,
                        uint16_t dtimPeriod, uint32_t phyMode,
                        uint8_t txPowerHalfDbm);

// PEER_CREATE：32 字节。
uint32_t buildPeerCreate(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, const MacAddress &bssid);

// PEER_SET_PARAM(authorize)：36 字节，param=3。
uint32_t buildPeerAuthorize(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                            uint8_t sequence, const MacAddress &bssid);

// VDEV_UP：32 字节。
uint32_t buildVdevUp(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                     uint8_t sequence, uint16_t aid, const MacAddress &bssid);

// INSTALL_KEY：112 + keyLength 字节。group TKIP 时按固件顺序交换 MIC key。
uint32_t buildInstallKey(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, const MacAddress &bssid,
                         KeyType type, uint8_t cipher, uint8_t keyIndex,
                         const uint8_t *key, uint32_t keyLength,
                         const uint8_t *rsc, uint32_t rscLength);

// 从 WMI 事件帧读取 event id（低 24 位）。
inline uint32_t eventId(const uint8_t *f, uint32_t length) {
    if (!f || length < 12) return 0xffffffffu;
    return read32(f + 8) & 0x00ffffffu;
}

// 校验 HTC 信封的声明长度是否与缓冲区一致。
inline bool validFrameLength(const uint8_t *f, uint32_t length) {
    if (!f || length < 12) return false;
    const uint32_t payload = read16(f + 2);
    const uint32_t declared = 8 + payload;
    return declared <= length && (length == declared || length == ((declared + 3u) & ~3u));
}

} // namespace Wmi
} // namespace Ath10kCore