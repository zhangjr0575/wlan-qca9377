// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 固件/board/OTP 的运行时视图与校验。生成的 Ath10kPayload.hpp 负责提供
// 数组与段表；本文件只做身份匹配、地址范围与段表校验，不解析容器。
// 容器解析在构建期由 scripts/prepare-firmware.py 完成。

#pragma once

#include "Ath10kTypes.hpp"

namespace Ath10kCore {

struct FirmwareSegment {
    uint32_t address;
    uint32_t offset;
    uint32_t length;
};

struct FirmwareProfile {
    // PCI 身份
    uint16_t device = 0;
    uint16_t subvendor = 0;
    uint16_t subdevice = 0;
    uint8_t  chipRevision = 0xff;
    // ROM 身份
    uint32_t targetVersion = 0;
    uint32_t targetType = 8;
    uint32_t targetInfoLength = 12;
    // board
    const uint8_t *board = nullptr;
    uint32_t boardSize = 0;
    const char *boardSha256 = "unavailable";
    // firmware
    const uint8_t *firmware = nullptr;
    uint32_t firmwareSize = 0;
    const char *firmwareVersion = "unavailable";
    const char *firmwareSha256 = "unavailable";
    // OTP
    const uint8_t *otp = nullptr;
    uint32_t otpSize = 0;
    const char *otpSha256 = "unavailable";
    bool otpIgnoreResult = false;
    // 段表
    const FirmwareSegment *segments = nullptr;
    uint32_t segmentCount = 0;
    uint32_t segmentDataBytes = 0;
    uint32_t entryAddress = 0;
};

static constexpr uint32_t kQca9377TargetVersion = 0x05020001u;
static constexpr uint32_t kQca9377TargetType = 8u;
static constexpr uint32_t kBoardSize = 8124;
static constexpr uint32_t kHostInterestBase = 0x00400800u;
static constexpr uint32_t kHostInterestBoardDataAddress = kHostInterestBase + 0x54u;
static constexpr uint32_t kHostInterestBoardInitAddress = kHostInterestBase + 0x58u;
static constexpr uint32_t kHostInterestBoardExtDataAddress = kHostInterestBase + 0xacu;
static constexpr uint32_t kHostInterestBoardExtConfigAddress = kHostInterestBase + 0xb0u;
static constexpr uint32_t kHostInterestCalDataAddress = kHostInterestBase + 0xe4u;
static constexpr uint32_t kBootHIAppAddress = kHostInterestBase + 0x00u;
static constexpr uint32_t kBootHIOptionAddress = kHostInterestBase + 0x10u;
static constexpr uint32_t kBootHISerialAddress = kHostInterestBase + 0x14u;
static constexpr uint32_t kBootHIHostBEAddress = kHostInterestBase + 0x44u;
static constexpr uint32_t kBootHIPCIIdAddress = kHostInterestBase + 0xbcu;
static constexpr uint32_t kBootHIFWSwapAddress = kHostInterestBase + 0x104u;
static constexpr uint32_t kBootHTCProtocolVersion = 2u;
static constexpr uint32_t kBootHIOptionBits = (1u << 9) | (2u << 12) | (1u << 3);
static constexpr uint32_t kBootHIOptionBMICreditLimit = 0x00000002u;
static constexpr uint32_t kBoardRamStart = 0x00401000u;
static constexpr uint32_t kBoardRamEnd = 0x00404000u;

inline bool profileAvailable(const FirmwareProfile &profile) {
    if (!(profile.board && profile.boardSize == kBoardSize &&
          profile.firmware && profile.firmwareSize &&
          profile.segments && profile.segmentCount &&
          profile.targetVersion && profile.targetType == kQca9377TargetType))
        return false;
    // 段表必须完全落在 firmware 缓冲区内；否则 LZ 下载会越界读取。
    for (uint32_t i = 0; i < profile.segmentCount; ++i) {
        const FirmwareSegment &segment = profile.segments[i];
        if (!segment.length || segment.offset > profile.firmwareSize ||
            segment.length > profile.firmwareSize - segment.offset)
            return false;
    }
    return true;
}

inline bool profileMatchesIdentity(const FirmwareProfile &profile,
                                   uint16_t device, uint16_t subvendor,
                                   uint16_t subdevice, uint8_t chipRevision) {
    return profileAvailable(profile) && profile.device == device &&
           profile.subvendor == subvendor && profile.subdevice == subdevice &&
           profile.chipRevision == chipRevision;
}

inline bool profileMatchesTarget(const FirmwareProfile &profile,
                                 uint32_t version, uint32_t type, uint32_t length) {
    return profileAvailable(profile) && version == profile.targetVersion &&
           type == profile.targetType && length == profile.targetInfoLength;
}

// 段表必须：非空、地址对齐、长度非零、不重叠、不越 32 位、不覆盖 Host Interest。
inline bool validateSegments(const FirmwareSegment *segments, uint32_t count,
                             uint32_t &badIndex) {
    badIndex = 0xffffffffu;
    if (!segments || !count || count > 64) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const FirmwareSegment &s = segments[i];
        if (!s.length || (s.address & 3u) || (s.offset & 3u)) {
            badIndex = i;
            return false;
        }
        const uint64_t end = static_cast<uint64_t>(s.address) + s.length;
        if (end > 0x100000000ull) {
            badIndex = i;
            return false;
        }
        if (s.address < 0x00404000u && end > 0x00400800u) {
            badIndex = i;
            return false;
        }
        for (uint32_t j = 0; j < i; ++j) {
            const FirmwareSegment &o = segments[j];
            if (s.address < static_cast<uint64_t>(o.address) + o.length &&
                o.address < end) {
                badIndex = i;
                return false;
            }
        }
    }
    return true;
}

// 板卡数据在 QCA9377 上使用 ROM 指定的 board RAM 指针；只允许落在
// [0x401000, 0x404000)，且不与 Host Interest/代码重叠。
inline bool boardAddressValid(const FirmwareProfile &profile, uint32_t address) {
    if (!profileAvailable(profile) || (address & 3u)) return false;
    return address >= kBoardRamStart &&
           static_cast<uint64_t>(address) + profile.boardSize <= kBoardRamEnd;
}

// 固件入口必须落在某个数据段内。
inline bool entryAddressValid(const FirmwareProfile &profile) {
    if (!profileAvailable(profile)) return false;
    for (uint32_t i = 0; i < profile.segmentCount; ++i) {
        const FirmwareSegment &s = profile.segments[i];
        if (profile.entryAddress >= s.address &&
            profile.entryAddress < static_cast<uint64_t>(s.address) + s.length) {
            return true;
        }
    }
    return false;
}

inline bool profileConsistent(const FirmwareProfile &profile, uint32_t &badIndex) {
    if (!profileAvailable(profile)) {
        badIndex = 0xffffffffu;
        return false;
    }
    if (profile.entryAddress & 3u) {
        badIndex = 0xffffffffu;
        return false;
    }
    if (!validateSegments(profile.segments, profile.segmentCount, badIndex)) return false;
    return entryAddressValid(profile);
}

} // namespace Ath10kCore