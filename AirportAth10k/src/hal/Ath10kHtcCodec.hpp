// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// HTC 信封/服务连接/READY 编解码。纯函数，可在宿主机测试。
// 布局来自 Linux ath10k htc.h 与 Ath10kMac/src/kext/Ath10kHTC.hpp。

#pragma once

#include "Ath10kEndian.hpp"
#include "Ath10kTypes.hpp"

namespace Ath10kCore {
namespace Htc {

static constexpr uint32_t kHeaderBytes = 8;
static constexpr uint32_t kReadyBufferBytes = 2048;
static constexpr uint32_t kControlMaxBytes = 256;
static constexpr uint32_t kSetupCompleteExFrameBytes = 20;
static constexpr uint32_t kConnectServiceFrameBytes = 16;

static constexpr uint8_t kTrailerPresent = 0x02;
static constexpr uint8_t kMoreBlock = 0x01;

static constexpr uint16_t kMessageReady = 1;
static constexpr uint16_t kMessageConnectService = 2;
static constexpr uint16_t kMessageConnectServiceResponse = 3;
static constexpr uint16_t kMessageSetupComplete = 4;
static constexpr uint16_t kMessageSetupCompleteEx = 5;

static constexpr uint16_t kConnectFlagDisableCreditFlow = 0x0008;
static constexpr uint8_t kServiceStatusSuccess = 0;

static constexpr uint8_t kControlEndpoint = 0;

struct Header {
    uint8_t endpoint = 0;
    uint8_t flags = 0;
    uint16_t payloadLength = 0;
    uint8_t trailerLength = 0;
    bool valid = false;
};

inline bool parseHeader(const uint8_t *frame, uint32_t bytes, Header &out) {
    out = Header{};
    if (!frame || bytes < kHeaderBytes) return false;
    out.endpoint = frame[0];
    out.flags = frame[1];
    out.payloadLength = readLe16(frame + 2);
    out.trailerLength = (frame[1] & kTrailerPresent) ? frame[4] : 0;
    const uint32_t declared = kHeaderBytes + out.payloadLength;
    if (declared > bytes) return false;
    if (bytes != declared && bytes != ((declared + 3u) & ~3u)) return false;
    if (out.trailerLength > out.payloadLength) return false;
    if ((frame[1] & kTrailerPresent) && out.trailerLength < 4) return false;
    out.valid = true;
    return true;
}

inline uint32_t buildSetupCompleteEx(uint8_t *frame, uint32_t capacity,
                                     uint8_t maxBundleMessages = 0) {
    if (!frame || capacity < kSetupCompleteExFrameBytes) return 0;
    zeroBytes(frame, kSetupCompleteExFrameBytes);
    frame[0] = kControlEndpoint;
    frame[1] = 0;
    writeLe16(frame + 2, 12);
    writeLe16(frame + kHeaderBytes, kMessageSetupCompleteEx);
    frame[16] = maxBundleMessages;
    return kSetupCompleteExFrameBytes;
}

inline uint32_t buildConnectService(uint8_t *frame, uint32_t capacity,
                                    uint16_t serviceId, uint16_t flags) {
    if (!frame || capacity < kConnectServiceFrameBytes) return 0;
    zeroBytes(frame, kConnectServiceFrameBytes);
    frame[0] = kControlEndpoint;
    frame[1] = 0;
    writeLe16(frame + 2, 8);
    writeLe16(frame + kHeaderBytes, kMessageConnectService);
    writeLe16(frame + kHeaderBytes + 2, serviceId);
    writeLe16(frame + kHeaderBytes + 4, flags);
    return kConnectServiceFrameBytes;
}

struct ServiceInfo {
    uint16_t serviceId = 0;
    uint8_t status = 0xff;
    uint8_t endpoint = 0xff;
    uint16_t maxMessageSize = 0;
    bool connected = false;
};

// CONNECT_SERVICE_RESPONSE：8 字节最小 body；允许固件在声明 payload 内追加字段。
inline const char *parseConnectServiceResponse(const uint8_t *frame, uint32_t bytes,
                                                uint16_t expectedServiceId,
                                                uint8_t maxEndpoints,
                                                ServiceInfo &out) {
    out = ServiceInfo{};
    Header header{};
    if (!parseHeader(frame, bytes, header)) return "invalid-frame";
    if (header.endpoint != kControlEndpoint) return "unexpected-endpoint";
    if (header.flags & ~(kMoreBlock | kTrailerPresent)) return "unsupported-flags";
    if (header.trailerLength > header.payloadLength) return "invalid-trailer";
    const uint32_t body = header.payloadLength - header.trailerLength;
    if (body < 8) return "short-body";
    const uint8_t *msg = frame + kHeaderBytes;
    if (readLe16(msg) != kMessageConnectServiceResponse) return "unexpected-message";
    const uint16_t serviceId = readLe16(msg + 2);
    out.serviceId = serviceId;
    out.status = msg[4];
    out.endpoint = msg[5];
    out.maxMessageSize = readLe16(msg + 6);
    if (serviceId != expectedServiceId) return "unexpected-service";
    if (out.status != kServiceStatusSuccess) return "service-rejected";
    if (out.endpoint == 0 || out.endpoint >= maxEndpoints) return "invalid-endpoint";
    if (out.maxMessageSize == 0) return "invalid-message-size";
    out.connected = true;
    return nullptr;
}

// HTC credit 记账。参考实现运行时：credits=2, credit_size=1792,
// WMI max message=1784（=1792-8）。
struct CreditState {
    uint16_t total = 0;
    uint16_t available = 0;
    uint16_t outstanding = 0;
    uint16_t creditSize = 0;
    uint8_t endpoint = 0xff;

    bool init(uint16_t count, uint16_t size, uint8_t ep) {
        if (!count || !size || ep == 0 || ep == 0xff) return false;
        total = available = count;
        outstanding = 0;
        creditSize = size;
        endpoint = ep;
        return true;
    }

    bool reserve(uint32_t frameBytes) {
        if (!creditSize || !frameBytes) return false;
        const uint32_t cost = frameBytes / creditSize +
                              ((frameBytes % creditSize) != 0 ? 1u : 0u);
        if (cost > available) return false;
        available = static_cast<uint16_t>(available - cost);
        outstanding = static_cast<uint16_t>(outstanding + cost);
        return true;
    }

    bool giveBack(uint8_t ep, uint16_t count) {
        if (ep != endpoint || count > outstanding) return false;
        available = static_cast<uint16_t>(available + count);
        outstanding = static_cast<uint16_t>(outstanding - count);
        return true;
    }

    void reset() {
        total = available = outstanding = creditSize = 0;
        endpoint = 0xff;
    }
};

struct ReadyInfo {
    uint16_t credits = 0;
    uint16_t creditSize = 0;
    uint8_t maxEndpoints = 0;
    bool extended = false;
    uint8_t version = 0;
    uint8_t maxBundleMessages = 0;
    uint16_t altDataCreditSize = 0;
    uint16_t payloadBytes = 0;
    uint8_t trailerBytes = 0;
};

// HTC READY：body 8..256 字节；扩展版本允许 12 字节。
inline const char *parseReady(const uint8_t *frame, uint32_t bytes, ReadyInfo &out) {
    out = ReadyInfo{};
    Header header{};
    if (!parseHeader(frame, bytes, header)) return "invalid-frame";
    if (header.endpoint != kControlEndpoint) return "unexpected-endpoint";
    if (header.flags & ~(kMoreBlock | kTrailerPresent)) return "unsupported-flags";
    if (header.trailerLength > header.payloadLength) return "invalid-trailer";
    const uint32_t body = header.payloadLength - header.trailerLength;
    if (body < 8 || body > kControlMaxBytes || (body > 8 && body < 12)) {
        return "invalid-ready-size";
    }
    const uint8_t *msg = frame + kHeaderBytes;
    if (readLe16(msg) != kMessageReady) return "unexpected-message";
    out.credits = readLe16(msg + 2);
    out.creditSize = readLe16(msg + 4);
    out.maxEndpoints = msg[6];
    if (!out.credits || !out.creditSize || !out.maxEndpoints) {
        return "invalid-ready-resources";
    }
    out.payloadBytes = static_cast<uint16_t>(body);
    out.trailerBytes = header.trailerLength;
    if (body >= 12) {
        out.extended = true;
        out.version = msg[8];
        if (out.version > 1) return "unsupported-htc-version";
        out.maxBundleMessages = msg[9];
        out.altDataCreditSize = readLe16(msg + 10) & 0x0fff;
    }
    return nullptr;
}

} // namespace Htc
} // namespace Ath10kCore
