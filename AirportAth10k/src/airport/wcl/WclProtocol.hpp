// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// WCL 协议常量与结构体（macOS 15.2+）。
// 结构体布局来自 itlwm/AirportItlwm/WCL/WCL.hpp（GPL-2.0-or-later），
// 这里只保留与 QCA9377 原生路径相关的部分，并用 static_assert 锁定 ABI。

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace AirportWCL {

enum class MacUpdate : uint8_t {
    Invalid,
    Unchanged,
    Busy,
    Change,
};

inline MacUpdate planMacUpdate(const uint8_t *current, const uint8_t *requested,
                               size_t length, bool initializing) {
    if (!current || !requested || length != 6 || (requested[0] & 1))
        return MacUpdate::Invalid;
    uint8_t bits = 0;
    for (unsigned i = 0; i < 6; ++i) bits |= requested[i];
    if (!bits) return MacUpdate::Invalid;
    if (memcmp(current, requested, 6) == 0) return MacUpdate::Unchanged;
    return initializing ? MacUpdate::Busy : MacUpdate::Change;
}

struct HardwareAddress {
    uint32_t version;
    uint8_t address[6];
    uint8_t padding[2];
};
static_assert(sizeof(HardwareAddress) == 12, "HW_ADDR native wire size");
static_assert(offsetof(HardwareAddress, address) == 4, "HW_ADDR address offset");

inline bool copyHardwareAddress(const uint8_t *address, HardwareAddress &out) {
    out = {};
    if (planMacUpdate(address, address, 6, false) == MacUpdate::Invalid) return false;
    out.version = 1;
    memcpy(out.address, address, 6);
    return true;
}

// WCL 消息号。15.2 与 26 可能有差异；新值必须在此集中登记并加 static_assert。
enum Message : uint32_t {
    ResetInterface   = 49,
    DriverAvailable  = 55,
    LqmUpdate        = 39,
    ScanResult       = 201,
    Deauth           = 203,
    AssocComplete    = 211,
    FirstBeacon      = 212,
    ConnectComplete  = 213,
    JoinAbortComplete= 214,
    LinkStatus       = 216,
    ScanDone         = 237,
};

struct DriverAvailability {
    uint32_t version;
    uint32_t reserved0;
    uint32_t available;
    uint32_t reserved1;
    uint32_t reason;
    uint32_t subReason;
    uint8_t reserved2[0xf8 - 24];
};
static_assert(sizeof(DriverAvailability) == 0xf8, "DriverAvailability size");

// Sequoia 15.2 的 LQM 快照。只在 beacon 计数有效时上报。
struct SequoiaLqmUpdate {
    uint8_t rssiValid;
    uint8_t reserved0[3];
    int32_t rssi;
    uint8_t reserved1[0x150 - 8];
};
static_assert(sizeof(SequoiaLqmUpdate) == 0x150, "Sequoia LQM size");
static_assert(offsetof(SequoiaLqmUpdate, rssi) == 4, "Sequoia LQM RSSI offset");

struct LqmBeaconUpdate {
    uint8_t prefix[0x28];
    uint32_t receivedDelta;
    uint32_t scheduledDelta;
    uint8_t beaconValid;
    uint8_t reserved[0x1d8 - 0x31];
    uint8_t snapshotValid;
    uint8_t countersValid;
    uint8_t tail[2];
};
static_assert(sizeof(LqmBeaconUpdate) == 0x1dc, "WCL LQM update size");
static_assert(offsetof(LqmBeaconUpdate, receivedDelta) == 0x28, "beacon delta offset");
static_assert(offsetof(LqmBeaconUpdate, beaconValid) == 0x30, "beacon valid offset");
static_assert(offsetof(LqmBeaconUpdate, snapshotValid) == 0x1d8, "snapshot valid offset");

inline bool makeBeaconUpdate(uint32_t receivedDelta, LqmBeaconUpdate &out) {
    out = {};
    if (!receivedDelta) return false;
    out.receivedDelta = receivedDelta;
    out.beaconValid = out.snapshotValid = out.countersValid = 1;
    return true;
}

struct ConnectionPeer {
    uint8_t bssid[6];
    uint16_t reserved;
    int32_t driverStatus;
    int32_t driverReason;
};
static_assert(sizeof(ConnectionPeer) == 16, "ConnectionPeer size");

struct ConnectionEvent {
    uint16_t status;
    uint16_t reason;
    ConnectionPeer peers[10];
};
static_assert(sizeof(ConnectionEvent) == 0xa4, "ConnectionEvent size");

struct LinkStatusEvent {
    uint8_t bssid[6];
    uint8_t up;
    uint8_t inSleep;
    uint32_t reason;
    uint32_t reserved;
};
static_assert(sizeof(LinkStatusEvent) == 16, "LinkStatusEvent size");
static_assert(offsetof(LinkStatusEvent, up) == 6, "LinkStatusEvent up offset");

inline ConnectionEvent makeConnectionEvent(uint16_t status, uint16_t reason,
                                           const uint8_t bssid[6]) {
    ConnectionEvent out = {};
    out.status = status;
    out.reason = reason;
    if (bssid) memcpy(out.peers[0].bssid, bssid, 6);
    return out;
}

inline LinkStatusEvent makeLinkStatus(const uint8_t bssid[6], bool up,
                                      uint32_t reason) {
    LinkStatusEvent out = {};
    if (bssid) memcpy(out.bssid, bssid, 6);
    out.up = up ? 1 : 0;
    out.reason = reason;
    return out;
}

// WCL join：32 B PSK/PMK（cipher 6/7/9），不是口令。
struct JoinRequest {
    uint32_t lowerAuth;
    uint32_t upperAuth;
    uint32_t ssidLength;
    uint8_t ssid[32];
    uint32_t keyLength;
    uint32_t keyCipher;
    uint16_t keyIndex;
    uint8_t key[32];
    uint8_t bssid[6];
    uint16_t channelSpec;
    uint16_t rsnLength;
    uint8_t rsn[257];
};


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

// WCL join 请求（apple80211AssocCandidates）固定偏移解码。
// 只做长度/范围校验，不解释 SSID/密钥语义。
inline bool decodeJoin(const void *buffer, size_t length, JoinRequest &out) {
    if (!buffer || length < 0x218) return false;
    const uint8_t *p = static_cast<const uint8_t *>(buffer);
    const uint32_t count = read32(p + 0x214);
    const uint32_t ssidLength = read32(p + 0x1c);
    const uint32_t keyLength = read32(p + 0x44);
    const uint16_t rsnLength = read16(p + 0xd4);
    if (count == 0 || count > 10 || ssidLength == 0 || ssidLength > 32 ||
        keyLength > 32 || rsnLength > 257 ||
        length < 0x218 + static_cast<size_t>(count) * 18) {
        return false;
    }
    if (p[0x21c] & 1) return false;
    uint8_t addressBits = 0;
    for (unsigned i = 0; i < 6; ++i) addressBits |= p[0x21c + i];
    if (!addressBits) return false;

    out = {};
    out.lowerAuth = read32(p + 0x10);
    out.upperAuth = read32(p + 0x14);
    out.ssidLength = ssidLength;
    memcpy(out.ssid, p + 0x20, ssidLength);
    out.keyLength = keyLength;
    out.keyCipher = read32(p + 0x48);
    out.keyIndex = read16(p + 0x4e);
    memcpy(out.key, p + 0x50, keyLength);
    memcpy(out.bssid, p + 0x21c, 6);
    out.channelSpec = read16(p + 0x228);
    out.rsnLength = rsnLength;
    memcpy(out.rsn, p + 0xd6, rsnLength);
    return true;
}

inline bool validCipherKey(uint32_t cipher, uint32_t length, uint32_t rscLength) {
    return (cipher == 6 || cipher == 7 || cipher == 9) && length == 32 && rscLength <= 8;
}

enum class LegacyAuth : uint8_t {
    Invalid,
    Open,
    Wep,
    Personal,
    Enterprise,
};

inline LegacyAuth classifyLegacyAuth(const JoinRequest &j) {
    if (j.lowerAuth != 1) return LegacyAuth::Invalid;
    if (!j.upperAuth) {
        if (!j.keyLength) return LegacyAuth::Open;
        if (j.keyIndex < 4 && ((j.keyLength == 5 && j.keyCipher == 1) ||
                              (j.keyLength == 13 && j.keyCipher == 2)))
            return LegacyAuth::Wep;
        return LegacyAuth::Invalid;
    }
    const uint32_t personal = (1u << 1) | (1u << 3) | (1u << 10);
    const uint32_t enterprise = (1u << 0) | (1u << 2) | (1u << 11);
    if (j.upperAuth & ~(personal | enterprise)) return LegacyAuth::Invalid;
    if ((j.upperAuth & personal) && (j.upperAuth & enterprise)) return LegacyAuth::Invalid;
    if (j.upperAuth & personal)
        return j.keyLength == 32 && (j.keyCipher == 6 || j.keyCipher == 7)
                   ? LegacyAuth::Personal
                   : LegacyAuth::Invalid;
    if (j.upperAuth & enterprise)
        return (!j.keyLength || (j.keyLength == 32 && (j.keyCipher == 6 || j.keyCipher == 7)))
                   ? LegacyAuth::Enterprise
                   : LegacyAuth::Invalid;
    return LegacyAuth::Invalid;
}

} // namespace AirportWCL