// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 把构建期生成的 Ath10kPayload.hpp 转成运行时 FirmwareProfile。
// 只由 bootprobe-upload 目标编译；安全/BMI 诊断目标不包含 4.5 MB payload。

#include "Ath10kFirmware.hpp"
#include "Ath10kPayload.hpp"

static_assert(sizeof(Ath10kFirmware::kBoard) == 8124, "board size");
static_assert(Ath10kFirmware::kFirmwareSegmentCount == 6, "segment count");
static_assert(Ath10kFirmware::kFirmwareEntryAddress == 0x000a0400u, "entry");

bool ath10kBuildPayloadProfile(Ath10kCore::FirmwareProfile &out) {
    using namespace Ath10kCore;
    out = FirmwareProfile{};
    out.device = 0x0042;
    out.subvendor = 0x144d;
    out.subdevice = 0x4133;
    out.chipRevision = 1;
    out.targetVersion = kQca9377TargetVersion;
    out.targetType = kQca9377TargetType;
    out.targetInfoLength = 12;

    out.board = Ath10kFirmware::kBoard;
    out.boardSize = sizeof(Ath10kFirmware::kBoard);
    out.boardSha256 = Ath10kFirmware::kBoardSha256;
    out.firmware = Ath10kFirmware::kFirmware;
    out.firmwareSize = sizeof(Ath10kFirmware::kFirmware);
    out.firmwareVersion = Ath10kFirmware::kFirmwareVersion;
    out.firmwareSha256 = Ath10kFirmware::kFirmwareSha256;
    out.otp = Ath10kFirmware::kOtp;
    out.otpSize = sizeof(Ath10kFirmware::kOtp);
    out.otpIgnoreResult = true;

    static FirmwareSegment segments[Ath10kFirmware::kFirmwareSegmentCount];
    for (uint32_t i = 0; i < Ath10kFirmware::kFirmwareSegmentCount; ++i) {
        segments[i].address = Ath10kFirmware::kFirmwareSegments[i].address;
        segments[i].offset = Ath10kFirmware::kFirmwareSegments[i].offset;
        segments[i].length = Ath10kFirmware::kFirmwareSegments[i].length;
    }
    out.segments = segments;
    out.segmentCount = Ath10kFirmware::kFirmwareSegmentCount;
    out.segmentDataBytes = Ath10kFirmware::kFirmwareSegmentDataBytes;
    out.entryAddress = Ath10kFirmware::kFirmwareEntryAddress;

    uint32_t badIndex = 0xffffffffu;
    return profileConsistent(out, badIndex);
}
