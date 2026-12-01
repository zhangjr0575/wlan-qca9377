// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// BMI 命令编码/响应解析。纯函数，可在宿主机测试。
// 布局来自 Linux ath10k bmi.h 与 Ath10kMac/src/kext/Ath10kBMI.hpp。

#pragma once

#include "Ath10kEndian.hpp"
#include "Ath10kTypes.hpp"

namespace Ath10kCore {
namespace Bmi {

static constexpr uint32_t kCeToTarget = 0;
static constexpr uint32_t kCeToHost   = 1;

static constexpr uint32_t kDone        = 1;
static constexpr uint32_t kReadMemory  = 2;
static constexpr uint32_t kWriteMemory = 3;
static constexpr uint32_t kExecute     = 4;
static constexpr uint32_t kReadSoc     = 6;
static constexpr uint32_t kWriteSoc    = 7;
static constexpr uint32_t kGetTargetInfo = 8;
static constexpr uint32_t kLzStreamStart = 13;
static constexpr uint32_t kLzData        = 14;

static constexpr uint32_t kMaxCommandBytes = 256;
static constexpr uint32_t kWriteHeaderBytes = 12;
static constexpr uint32_t kWritePayloadBytes = kMaxCommandBytes - kWriteHeaderBytes;
static constexpr uint32_t kLzHeaderBytes = 8;
static constexpr uint32_t kLzPayloadBytes = kMaxCommandBytes - kLzHeaderBytes;

static constexpr uint32_t kOtpLoadAddress      = 0x1234;
static constexpr uint32_t kFirmwareLoadAddress = 0x1234;
static constexpr uint32_t kOtpExecuteParam     = 0;

static constexpr uint32_t kTimeoutUs = 3000000;
static constexpr uint32_t kPollIntervalUs = 1000;

struct TargetInfo {
    uint32_t length = 0;
    uint32_t version = 0;
    uint32_t type = 0;
};

struct GetTargetInfoResponse {
    TargetInfo info;
    bool valid = false;
    const char *error = "not-parsed";
};

inline uint32_t buildGetTargetInfo(uint8_t *out, uint32_t capacity) {
    if (!out || capacity < 4) return 0;
    writeLe32(out, kGetTargetInfo);
    return 4;
}

inline uint32_t buildDone(uint8_t *out, uint32_t capacity) {
    if (!out || capacity < 4) return 0;
    writeLe32(out, kDone);
    return 4;
}

inline uint32_t buildExecute(uint8_t *out, uint32_t capacity,
                             uint32_t address, uint32_t parameter) {
    if (!out || capacity < 12) return 0;
    writeLe32(out, kExecute);
    writeLe32(out + 4, address);
    writeLe32(out + 8, parameter);
    return 12;
}

inline uint32_t buildLzStreamStart(uint8_t *out, uint32_t capacity, uint32_t address) {
    if (!out || capacity < 8) return 0;
    writeLe32(out, kLzStreamStart);
    writeLe32(out + 4, address);
    return 8;
}

inline uint32_t buildReadMemory(uint8_t *out, uint32_t capacity,
                                uint32_t address, uint32_t length) {
    if (!out || capacity < 12 || !length) return 0;
    if (static_cast<uint64_t>(address) + length > 0x100000000ull) return 0;
    writeLe32(out, kReadMemory);
    writeLe32(out + 4, address);
    writeLe32(out + 8, length);
    return 12;
}

inline uint32_t buildWriteMemory(uint8_t *out, uint32_t capacity,
                                 uint32_t address, const uint8_t *data,
                                 uint32_t remaining, uint32_t &consumed) {
    consumed = 0;
    if (!out || !data || capacity < kMaxCommandBytes || (address & 3u) ||
        !remaining) {
        return 0;
    }
    if (static_cast<uint64_t>(address) + remaining > 0x100000000ull) return 0;
    const uint32_t size = remaining < kWritePayloadBytes ? remaining : kWritePayloadBytes;
    const uint32_t padded = (size + 3u) & ~3u;
    if (static_cast<uint64_t>(address) + padded > 0x100000000ull) return 0;
    zeroBytes(out, kMaxCommandBytes);
    writeLe32(out, kWriteMemory);
    writeLe32(out + 4, address);
    writeLe32(out + 8, padded);
    copyBytes(out + kWriteHeaderBytes, data, size);
    consumed = size;
    return kWriteHeaderBytes + padded;
}

inline uint32_t buildLzData(uint8_t *out, uint32_t capacity,
                            const uint8_t *data, uint32_t remaining,
                            uint32_t &consumed) {
    consumed = 0;
    if (!out || !data || capacity < kMaxCommandBytes || !remaining ||
        (remaining & 3u)) {
        return 0;
    }
    const uint32_t size = remaining < kLzPayloadBytes ? remaining : kLzPayloadBytes;
    zeroBytes(out, kMaxCommandBytes);
    writeLe32(out, kLzData);
    writeLe32(out + 4, size);
    copyBytes(out + kLzHeaderBytes, data, size);
    consumed = size;
    return kLzHeaderBytes + size;
}

inline bool otpResultAccepted(uint32_t result, bool ignoreResultFeature) {
    return result == 0 || ignoreResultFeature;
}

inline bool targetInfoValid(const TargetInfo &info,
                            uint32_t expectedVersion = 0x05020001u,
                            uint32_t expectedType = 8u) {
    return info.length == 12u && info.type == expectedType &&
           info.version != 0 && info.version != 0xffffffffu &&
           (expectedVersion == 0 || info.version == expectedVersion);
}

inline GetTargetInfoResponse parseGetTargetInfo(const uint8_t *data, uint32_t length,
                                                uint32_t expectedVersion = 0x05020001u) {
    GetTargetInfoResponse out{};
    if (!data || length < 12) {
        out.error = "short-response";
        return out;
    }
    out.info.length = readLe32(data);
    out.info.version = readLe32(data + 4);
    out.info.type = readLe32(data + 8);
    if (out.info.length != 12) {
        out.error = "bad-length";
        return out;
    }
    if (out.info.type != 8) {
        out.error = "bad-type";
        return out;
    }
    if (out.info.version == 0 || out.info.version == 0xffffffffu) {
        out.error = "bad-version";
        return out;
    }
    if (expectedVersion && out.info.version != expectedVersion) {
        out.error = "unexpected-version";
        return out;
    }
    out.valid = true;
    out.error = "ok";
    return out;
}

} // namespace Bmi
} // namespace Ath10kCore
