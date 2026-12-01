// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 平台无关的基础类型。此文件不得包含 IOKit 头文件，以便在宿主机上单元测试。

#pragma once

#include <stdint.h>
#include <stddef.h>

namespace Ath10kCore {

// ---------------------------------------------------------------------------
// 目标硬件
// ---------------------------------------------------------------------------

static constexpr uint16_t kVendorAtheros   = 0x168c;
static constexpr uint16_t kDeviceQca6174   = 0x003e;
static constexpr uint16_t kDeviceQca9377   = 0x0042;
static constexpr uint16_t kSubsystemVendorSamsung = 0x144d;
static constexpr uint16_t kSubsystemDeviceSamsung = 0x4133;
static constexpr uint8_t  kQca9377Hw11Rev  = 1;

// Samsung 板卡黄金配置（来自 Ath10kMac/firmware/prepared/QCA9377-144d-4133）
static constexpr char kFirmwareVersion[] = "WLAN.TF.2.1-00021-QCARMSWP-1";
static constexpr uint32_t kTargetVersion = 0x05020001u;
static constexpr uint32_t kTargetType    = 8u;
static constexpr uint32_t kTargetInfoLen = 12u;

// ---------------------------------------------------------------------------
// 状态与错误
// ---------------------------------------------------------------------------

enum class Status : int32_t {
    Ok = 0,
    NotReady,
    Busy,
    Timeout,
    Rejected,
    Unsupported,
    InvalidArgument,
    NoMemory,
    HardwareError,
    FirmwareError,
    DmaQuarantined,
};

inline const char *statusName(Status s) {
    switch (s) {
        case Status::Ok:             return "ok";
        case Status::NotReady:       return "not-ready";
        case Status::Busy:           return "busy";
        case Status::Timeout:        return "timeout";
        case Status::Rejected:       return "rejected";
        case Status::Unsupported:    return "unsupported";
        case Status::InvalidArgument:return "invalid-argument";
        case Status::NoMemory:       return "no-memory";
        case Status::HardwareError:  return "hardware-error";
        case Status::FirmwareError:  return "firmware-error";
        case Status::DmaQuarantined: return "dma-quarantined";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// 地址与信道
// ---------------------------------------------------------------------------

struct MacAddress {
    uint8_t bytes[6];

    bool isZero() const {
        uint8_t any = 0;
        for (unsigned i = 0; i < 6; ++i) any |= bytes[i];
        return any == 0;
    }
    bool isMulticast() const { return (bytes[0] & 0x01u) != 0; }
    bool isBroadcast() const {
        uint8_t all = 0xff;
        for (unsigned i = 0; i < 6; ++i) all &= bytes[i];
        return all == 0xff;
    }
    bool equals(const MacAddress &other) const {
        for (unsigned i = 0; i < 6; ++i)
            if (bytes[i] != other.bytes[i]) return false;
        return true;
    }
    bool lessThan(const MacAddress &other) const {
        for (unsigned i = 0; i < 6; ++i) {
            if (bytes[i] != other.bytes[i]) return bytes[i] < other.bytes[i];
        }
        return false;
    }
};

static inline MacAddress macFrom(const uint8_t *p) {
    MacAddress m{};
    if (p) for (unsigned i = 0; i < 6; ++i) m.bytes[i] = p[i];
    return m;
}

static inline bool sameMac(const uint8_t *a, const uint8_t *b) {
    if (!a || !b) return false;
    for (unsigned i = 0; i < 6; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

struct ChannelSpec {
    uint16_t primary;       // 主信道
    uint16_t center;        // 中心信道（20MHz 时等于 primary）
    uint8_t  width;         // 20 / 40 / 80
    bool     fiveGhz;
    bool     dfs;
};

// ---------------------------------------------------------------------------
// 扫描
// ---------------------------------------------------------------------------

static constexpr size_t kMaxSsidLength = 32;
static constexpr size_t kMaxRsnIeLength = 257;
static constexpr size_t kMaxScanChannels = 64;
static constexpr uint32_t kScanCacheCapacity = 256;

struct BssEntry {
    MacAddress bssid{};
    uint8_t  ssid[kMaxSsidLength]{};
    uint8_t  ssidLength = 0;
    bool     hidden = false;

    uint16_t channel = 0;          // advertised channel
    uint16_t rxChannel = 0;        // 实际接收信道
    uint16_t centerChannel = 0;
    uint8_t  width = 20;
    bool     fiveGhz = false;
    bool     dfs = false;

    int16_t  rssiDbm = -127;
    int16_t  snr = 0;
    uint16_t beaconInterval = 0;
    uint16_t capability = 0;

    uint8_t  rsnIe[kMaxRsnIeLength]{};
    uint16_t rsnLength = 0;
    uint8_t  rates[32]{};
    uint8_t  rateCount = 0;
    uint8_t  htCap[26]{};
    uint8_t  vhtCap[12]{};
    uint8_t  htOp[22]{};
    uint8_t  vhtOp[5]{};

    bool supportsWPA2 = false;
    bool supportsCCMP = false;
    bool supportsTkipGroup = false;

    uint64_t firstSeenMs = 0;
    uint64_t lastSeenMs = 0;
    uint32_t seenCount = 0;
    uint32_t lastGeneration = 0;
};

struct ScanRequest {
    uint32_t generation = 0;
    bool     fast = true;
    bool     includeDfs = false;
    uint8_t  ssid[kMaxSsidLength]{};
    uint8_t  ssidLength = 0;
    uint8_t  channelCount = 0;
    uint8_t  channels[kMaxScanChannels]{};
};

// ---------------------------------------------------------------------------
// 关联与安全
// ---------------------------------------------------------------------------

struct JoinRequest {
    uint8_t  ssid[kMaxSsidLength]{};
    uint8_t  ssidLength = 0;
    MacAddress bssid{};
    uint16_t channel = 0;
    uint16_t centerChannel = 0;
    uint8_t  width = 20;
    uint32_t authLower = 0;
    uint32_t authUpper = 0;
    uint16_t rsnIeLength = 0;
    uint8_t  rsnIe[kMaxRsnIeLength]{};
    bool     hasPmk = false;
    uint8_t  pmk[32]{};
};

enum class KeyType : uint8_t {
    Pairwise,
    Group,
    ClearPairwise,
    ClearGroup,
};

struct KeyRequest {
    KeyType  type = KeyType::Pairwise;
    uint8_t  cipher = 4;       // 2=TKIP, 4=CCMP
    uint8_t  index = 0;
    uint8_t  key[32]{};
    uint8_t  keyLength = 0;
    uint8_t  rsc[6]{};
    uint8_t  rscLength = 0;
};

// ---------------------------------------------------------------------------
// 链路状态与信息
// ---------------------------------------------------------------------------

enum class LinkState : uint32_t {
    Disconnected = 0,
    Scanning,
    VdevStarting,
    PeerCreating,
    Authenticating,
    Associating,
    PeerAssociating,
    Authorizing,
    Handshaking,
    Connected,
    Disconnecting,
    Failed,
};

inline const char *linkStateName(LinkState s) {
    switch (s) {
        case LinkState::Disconnected:   return "disconnected";
        case LinkState::Scanning:       return "scanning";
        case LinkState::VdevStarting:   return "vdev-starting";
        case LinkState::PeerCreating:   return "peer-creating";
        case LinkState::Authenticating: return "authenticating";
        case LinkState::Associating:    return "associating";
        case LinkState::PeerAssociating:return "peer-associating";
        case LinkState::Authorizing:    return "authorizing";
        case LinkState::Handshaking:    return "handshaking";
        case LinkState::Connected:      return "connected";
        case LinkState::Disconnecting:  return "disconnecting";
        case LinkState::Failed:         return "failed";
    }
    return "unknown";
}

struct LinkInfo {
    LinkState state = LinkState::Disconnected;
    MacAddress bssid{};
    uint8_t  ssid[kMaxSsidLength]{};
    uint8_t  ssidLength = 0;
    uint16_t channel = 0;
    uint8_t  centerChannel = 0;
    uint8_t  width = 20;
    bool     fiveGhz = false;
    int16_t  rssiDbm = -127;
    int16_t  noiseDbm = -95;
    uint16_t aid = 0;
    uint32_t txRateKbps = 0;
    uint32_t rxRateKbps = 0;
    uint8_t  nss = 1;
    bool     portAuthorized = false;
    uint16_t deauthReason = 0;
};

// ---------------------------------------------------------------------------
// 驱动门面
// ---------------------------------------------------------------------------

class EventSink {
public:
    virtual ~EventSink() = default;
    virtual void onScanStarted(uint32_t generation) = 0;
    virtual void onScanResult(uint32_t generation, const BssEntry &bss) = 0;
    virtual void onScanDone(uint32_t generation, Status status) = 0;
    virtual void onLinkStateChanged(LinkState state, const BssEntry *bss) = 0;
    virtual void onLinkInfoChanged(const LinkInfo &info) = 0;
    virtual void onRssiChanged(int16_t rssiDbm) = 0;
    virtual void onDeauth(uint16_t reason) = 0;
    virtual void onEapol(const uint8_t *frame, uint32_t length) = 0;
    virtual void onFatalError(Status status, const char *stage) = 0;
};

class Driver {
public:
    virtual ~Driver() = default;

    virtual Status start() = 0;
    virtual void   stop() = 0;

    virtual Status scan(const ScanRequest &request) = 0;
    virtual Status cancelScan() = 0;

    virtual Status join(const JoinRequest &request) = 0;
    virtual Status disconnect() = 0;

    virtual Status setKey(const KeyRequest &key) = 0;
    virtual Status authorize() = 0;

    virtual Status txEthernet(const uint8_t *frame, uint32_t length) = 0;

    virtual const LinkInfo &linkInfo() const = 0;

    virtual void setEventSink(EventSink *sink) = 0;
};

// ---------------------------------------------------------------------------
// 工具
// ---------------------------------------------------------------------------

static inline void zeroBytes(void *p, size_t n) {
    if (!p) return;
    volatile uint8_t *b = static_cast<volatile uint8_t *>(p);
    for (size_t i = 0; i < n; ++i) b[i] = 0;
}

static inline void copyBytes(void *dst, const void *src, size_t n) {
    if (!dst || !src) return;
    uint8_t *d = static_cast<uint8_t *>(dst);
    const uint8_t *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static inline int compareBytes(const void *a, const void *b, size_t n) {
    const uint8_t *x = static_cast<const uint8_t *>(a);
    const uint8_t *y = static_cast<const uint8_t *>(b);
    for (size_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

// 信道计划（与 Ath10kMac/Ath10kScanPlan.hpp 对齐）
struct ScanChannel {
    uint16_t channel;
    uint16_t frequency;
};

static constexpr ScanChannel kScanPlan[] = {
    {1, 2412}, {2, 2417}, {3, 2422}, {4, 2427}, {5, 2432}, {6, 2437},
    {7, 2442}, {8, 2447}, {9, 2452}, {10, 2457}, {11, 2462}, {12, 2467},
    {13, 2472}, {36, 5180}, {40, 5200}, {44, 5220}, {48, 5240},
    {52, 5260}, {56, 5280}, {60, 5300}, {64, 5320}, {100, 5500},
    {104, 5520}, {108, 5540}, {112, 5560}, {116, 5580}, {120, 5600},
    {124, 5620}, {128, 5640}, {132, 5660}, {136, 5680}, {140, 5700},
    {144, 5720}, {149, 5745}, {153, 5765}, {157, 5785}, {161, 5805},
    {165, 5825},
};
static constexpr uint32_t kScanPlanCount = sizeof(kScanPlan) / sizeof(kScanPlan[0]);

static inline bool channelNeedsDfs(uint32_t channel) {
    return channel >= 52 && channel <= 144;
}

static inline bool channelCanConnect(uint32_t channel) {
    for (uint32_t i = 0; i < kScanPlanCount; ++i)
        if (kScanPlan[i].channel == channel) return !channelNeedsDfs(channel);
    return false;
}

static inline uint32_t frequencyForChannel(uint32_t channel) {
    for (uint32_t i = 0; i < kScanPlanCount; ++i)
        if (kScanPlan[i].channel == channel) return kScanPlan[i].frequency;
    return 0;
}

static inline uint32_t channelForFrequency(uint32_t frequency) {
    for (uint32_t i = 0; i < kScanPlanCount; ++i)
        if (kScanPlan[i].frequency == frequency) return kScanPlan[i].channel;
    return 0;
}

} // namespace Ath10kCore