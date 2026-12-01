// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kFirmware.hpp"

using namespace Ath10kCore;

void testFirmwareProfile() {
    uint8_t board[kBoardSize];
    uint8_t firmware[1024];
    uint8_t otp[24];
    for (unsigned i = 0; i < sizeof(board); ++i) board[i] = static_cast<uint8_t>(i);
    for (unsigned i = 0; i < sizeof(firmware); ++i) firmware[i] = static_cast<uint8_t>(i * 3);
    for (unsigned i = 0; i < sizeof(otp); ++i) otp[i] = static_cast<uint8_t>(0xa0 + i);

    const FirmwareSegment segments[] = {
        {0x00980000u, 0x0000u, 0x0100u},
        {0x00414000u, 0x0100u, 0x0200u},
        {0x000a0000u, 0x0300u, 0x0040u},
    };

    FirmwareProfile profile{};
    profile.device = 0x0042;
    profile.subvendor = 0x144d;
    profile.subdevice = 0x4133;
    profile.chipRevision = 1;
    profile.targetVersion = kQca9377TargetVersion;
    profile.targetType = kQca9377TargetType;
    profile.targetInfoLength = 12;
    profile.board = board;
    profile.boardSize = sizeof(board);
    profile.firmware = firmware;
    profile.firmwareSize = sizeof(firmware);
    profile.otp = otp;
    profile.otpSize = sizeof(otp);
    profile.otpIgnoreResult = true;
    profile.segments = segments;
    profile.segmentCount = sizeof(segments) / sizeof(segments[0]);
    profile.segmentDataBytes = 0x340;
    profile.entryAddress = 0x00980010u;

    CHECK(profileAvailable(profile));
    CHECK(profileMatchesIdentity(profile, 0x0042, 0x144d, 0x4133, 1));
    CHECK(!profileMatchesIdentity(profile, 0x0042, 0x144d, 0x4133, 0));
    CHECK(!profileMatchesIdentity(profile, 0x003e, 0x1028, 0x0310, 10));
    CHECK(profileMatchesTarget(profile, 0x05020001u, 8, 12));
    CHECK(!profileMatchesTarget(profile, 0x05020002u, 8, 12));

    uint32_t bad = 0xffffffffu;
    CHECK(validateSegments(segments, 3, bad));
    CHECK(profileConsistent(profile, bad));
    CHECK_EQ(bad, 0xffffffffu);

    CHECK(boardAddressValid(profile, 0x00401000u));
    CHECK(boardAddressValid(profile, 0x00401f00u));
    CHECK(!boardAddressValid(profile, 0x00400000u));
    CHECK(!boardAddressValid(profile, 0x00403f00u));
    CHECK(!boardAddressValid(profile, 0x00401002u));

    CHECK(entryAddressValid(profile));
    profile.entryAddress = 0x00980110u; // 超出第一段
    CHECK(!entryAddressValid(profile));
    profile.entryAddress = 0x00980010u;

    // 重叠段
    const FirmwareSegment overlap[] = {
        {0x00980000u, 0x0000u, 0x0100u},
        {0x00980080u, 0x0100u, 0x0100u},
    };
    CHECK(!validateSegments(overlap, 2, bad));
    CHECK_EQ(bad, 1u);

    // Host Interest 冲突
    const FirmwareSegment hostInterest[] = {
        {0x00400700u, 0x0000u, 0x0200u},
    };
    CHECK(!validateSegments(hostInterest, 1, bad));
    CHECK_EQ(bad, 0u);

    // 非对齐 / 零长度
    const FirmwareSegment unaligned[] = {{0x00980001u, 0x0000u, 0x0100u}};
    CHECK(!validateSegments(unaligned, 1, bad));
    const FirmwareSegment zero[] = {{0x00980000u, 0x0000u, 0x0000u}};
    CHECK(!validateSegments(zero, 1, bad));

    // 不可用 profile
    FirmwareProfile empty{};
    CHECK(!profileAvailable(empty));
    CHECK(!profileConsistent(empty, bad));
    CHECK(!profileMatchesTarget(empty, 0x05020001u, 8, 12));
}
